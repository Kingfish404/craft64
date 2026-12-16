#define _GNU_SOURCE
#include "bridge/graphics/internal.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* libv4l2 keys conversion state by the actual fd number. Give the guest
	a duplicate and retain the original until the last in-flight call exits. */
typedef struct video_file {
	uint64_t vm_id;
	int guest, host;
	unsigned users;
	struct video_file *next;
} video_file;

typedef struct video_mapping {
	uint64_t vm_id, guest;
	void *host;
	size_t length, mapped;
	video_file *owner;
	struct video_mapping *next;
} video_mapping;

static pthread_mutex_t video_lock = PTHREAD_MUTEX_INITIALIZER;
static video_file *files;
static video_mapping *mappings;
static pthread_once_t video_once = PTHREAD_ONCE_INIT;
static int (*host_close)(int);
static int (*host_munmap)(void *, size_t);
static const char *const names[] = {"libv4l2.so.0", "libv4l2.so", nullptr};

static void load_helpers(void) {
	void *lib = c64_dlopen(names[0]);
	if (!lib)
		lib = c64_dlopen(names[1]);
	if (!lib)
		return;
	void *sym = c64_dlsym(lib, "v4l2_close");
	memcpy(&host_close, &sym, sizeof(sym));
	sym = c64_dlsym(lib, "v4l2_munmap");
	memcpy(&host_munmap, &sym, sizeof(sym));
}

static uint64_t result(c64_native_frame *f, int64_t rc) {
	f->ctx->x[0] = (uint64_t)rc;
	return 1;
}

static void release_file(video_file *file) {
	pthread_mutex_lock(&video_lock);
	bool last = --file->users == 0;
	pthread_mutex_unlock(&video_lock);
	if (last) {
		int saved = errno;
		(void)host_close(file->host);
		free(file);
		errno = saved;
	}
}

static video_file **find_file(c64_vm *vm, int guest) {
	video_file **link = &files;
	while (*link && ((*link)->vm_id != vm->id || (*link)->guest != guest))
		link = &(*link)->next;
	return link;
}

static int track_file(c64_vm *vm, int guest, int host, bool cloexec) {
	if (host < 0)
		return -1;
	video_file *file = malloc(sizeof(*file));
	if (!file || fcntl(host, F_SETFD, FD_CLOEXEC) < 0)
		goto fail;
	if (guest < 0) {
		int copy = fcntl(host, F_DUPFD_CLOEXEC, 0);
		if (copy < 0)
			goto fail;
		guest = c64_thunk_install_host_fd_flags(copy, cloexec);
		if (guest < 0)
			goto fail;
	}
	pthread_mutex_lock(&video_lock);
	video_file **link = find_file(vm, guest);
	video_file *previous = *link;
	if (previous)
		*link = previous->next;
	*file = (video_file){vm->id, guest, host, 1, files};
	files = file;
	pthread_mutex_unlock(&video_lock);
	if (previous)
		release_file(previous);
	return guest;
fail:
	free(file);
	(void)host_close(host);
	return -1;
}

/* A guest may use plain close/dup2 on a libv4l2 descriptor. Check for
	reuse before dispatching to a retained conversion context. */
static bool same_file(int a, int b) {
#ifdef __linux__
	/* Linux F_DUPFD_QUERY, including builds with older UAPI headers. */
	int same = fcntl(a, 1027, b);
	if (same >= 0)
		return same != 0;
#endif
	struct stat first, second;
	return !fstat(a, &first) && !fstat(b, &second) && first.st_dev == second.st_dev &&
			first.st_ino == second.st_ino && first.st_rdev == second.st_rdev;
}

static video_file *acquire_file(c64_vm *vm, int guest, bool remove) {
	pthread_once(&video_once, load_helpers);
	if (!host_close)
		return nullptr;
	int copy = c64_thunk_dup_guest_fd(guest);
	if (copy < 0)
		return nullptr;
	pthread_mutex_lock(&video_lock);
	video_file **link = find_file(vm, guest);
	video_file *file = *link;
	bool stale = file && !same_file(copy, file->host);
	if (file) {
		if (stale || remove)
			*link = file->next;
		else
			++file->users;
	}
	pthread_mutex_unlock(&video_lock);
	if (stale) {
		release_file(file);
		file = nullptr;
	}
	if (file) {
		close(copy);
		return file;
	}
	/* Plain guest open() is supported too. libv4l2 delegates unregistered
		descriptors to the corresponding system calls. */
	file = malloc(sizeof(*file));
	if (file)
		*file = (video_file){vm->id, guest, copy, 1, nullptr};
	else
		close(copy);
	return file;
}

static uint64_t video_open(c64_native_frame *f, void *symbol) {
	pthread_once(&video_once, load_helpers);
	unsigned flags = (unsigned)f->ctx->x[1];
	if (!host_close)
		return result(f, -1);
	int (*fn)(const char *, int, ...);
	memcpy(&fn, &symbol, sizeof(fn));
	int host = c64_thunk_v4l2_open(f->ctx->x[0], flags, fn);
	return result(f, track_file(f->vm, -1, host, (flags & O_CLOEXEC) != 0));
}

static uint64_t video_fd_open(c64_native_frame *f, void *symbol) {
	pthread_once(&video_once, load_helpers);
	if (!host_close)
		return result(f, -1);
	int guest = (int)f->ctx->x[0];
	int fd = c64_thunk_dup_guest_fd(guest);
	if (fd < 0)
		return result(f, -1);
	int (*fn)(int, int);
	memcpy(&fn, &symbol, sizeof(fn));
	int host = fn(fd, (int)f->ctx->x[1]);
	if (host != fd)
		close(fd);
	return result(f, track_file(f->vm, guest, host, false));
}

static uint64_t video_close(c64_native_frame *f, void *symbol) {
	(void)symbol;
	int guest = (int)f->ctx->x[0];
	video_file *file = acquire_file(f->vm, guest, true);
	if (!file)
		return result(f, -1);
	int rc = c64_thunk_close_guest_fd(guest);
	release_file(file);
	return result(f, rc);
}

static uint64_t video_dup(c64_native_frame *f, void *symbol) {
	video_file *file = acquire_file(f->vm, (int)f->ctx->x[0], false);
	if (!file)
		return result(f, -1);
	int (*fn)(int);
	memcpy(&fn, &symbol, sizeof(fn));
	/* A registered device may return the same host number with an extra
		libv4l2 reference. Each guest slot still owns one close. */
	int guest = track_file(f->vm, -1, fn(file->host), false);
	release_file(file);
	return result(f, guest);
}

static uint64_t video_io(c64_native_frame *f, void *symbol, bool read_guest) {
	uint64_t addr = f->ctx->x[1];
	size_t n = f->ctx->x[2];
	c64_access access = read_guest ? C64_ACCESS_READ : C64_ACCESS_WRITE;
	if (n > C64_GFX_BOUNCE_MAX || (n && (!addr || c64_vm_probe(f->vm, addr, n, access, 1, nullptr) != C64_OK)))
		return result(f, -1);
	void *data = malloc(n ? n : 1);
	if (!data)
		return result(f, -1);
	video_file *file = acquire_file(f->vm, (int)f->ctx->x[0], false);
	ssize_t rc = -1;
	if (file && read_guest) {
		ssize_t (*fn)(int, const void *, size_t);
		memcpy(&fn, &symbol, sizeof(fn));
		if (!n || c64_vm_read(f->vm, addr, data, n, nullptr) == C64_OK)
			rc = fn(file->host, data, n);
	} else if (file) {
		ssize_t (*fn)(int, void *, size_t);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(file->host, data, n);
		if (rc > 0 && ((size_t)rc > n || c64_vm_write(f->vm, addr, data, (size_t)rc, nullptr) != C64_OK))
			rc = -1;
	}
	if (file)
		release_file(file);
	free(data);
	return result(f, rc);
}

static uint64_t video_read(c64_native_frame *f, void *symbol) {
	return video_io(f, symbol, false);
}

static uint64_t video_write(c64_native_frame *f, void *symbol) {
	return video_io(f, symbol, true);
}

static uint64_t video_ioctl(c64_native_frame *f, void *symbol) {
	video_file *file = acquire_file(f->vm, (int)f->ctx->x[0], false);
	if (!file)
		return result(f, -1);
	int (*fn)(int, unsigned long, ...);
	memcpy(&fn, &symbol, sizeof(fn));
	int64_t rc = c64_thunk_v4l2_ioctl(file->host, (uint32_t)f->ctx->x[1], f->ctx->x[2], fn);
	release_file(file);
	if (rc < 0)
		errno = (int)-rc;
	return result(f, rc < 0 ? -1 : rc);
}

static uint64_t video_set(c64_native_frame *f, void *symbol) {
	video_file *file = acquire_file(f->vm, (int)f->ctx->x[0], false);
	if (!file)
		return result(f, -1);
	int (*fn)(int, int, int);
	memcpy(&fn, &symbol, sizeof(fn));
	int rc = fn(file->host, (int)f->ctx->x[1], (int)f->ctx->x[2]);
	release_file(file);
	return result(f, rc);
}

static uint64_t video_get(c64_native_frame *f, void *symbol) {
	video_file *file = acquire_file(f->vm, (int)f->ctx->x[0], false);
	if (!file)
		return result(f, -1);
	int (*fn)(int, int);
	memcpy(&fn, &symbol, sizeof(fn));
	int rc = fn(file->host, (int)f->ctx->x[1]);
	release_file(file);
	return result(f, rc);
}

static uint64_t video_mmap(c64_native_frame *f, void *symbol) {
	size_t length = f->ctx->x[1];
	int prot = (int)f->ctx->x[2], flags = (int)f->ctx->x[3];
	if (!length || !(prot & PROT_READ) || (prot & ~(PROT_READ | PROT_WRITE)) ||
		(flags & ~(MAP_SHARED | MAP_PRIVATE | MAP_POPULATE | MAP_NORESERVE)))
		return result(f, -1);
	video_file *file = acquire_file(f->vm, (int)f->ctx->x[4], false);
	if (!file)
		return result(f, -1);
	video_mapping *map = host_munmap ? calloc(1, sizeof(*map)) : nullptr;
	if (!map) {
		release_file(file);
		return result(f, -1);
	}
	void *(*fn)(void *, size_t, int, int, int, int64_t);
	memcpy(&fn, &symbol, sizeof(fn));
	map->host = fn(nullptr, length, prot, flags, file->host, (int64_t)f->ctx->x[5]);
	/* Some libv4l2 mappings refer to conversion buffers owned by the
		device. Retain the host context even after a guest close. */
	map->owner = file;
	map->vm_id = f->vm->id;
	map->length = length;
	if (map->host == MAP_FAILED ||
		c64_thunk_vm_map_host(f->vm, map->host, length, (unsigned)prot, &map->guest, &map->mapped) != C64_OK) {
		if (map->host != MAP_FAILED)
			(void)host_munmap(map->host, length);
		release_file(file);
		free(map);
		return result(f, -1);
	}
	f->ctx->x[0] = map->guest;
	pthread_mutex_lock(&video_lock);
	map->next = mappings;
	mappings = map;
	pthread_mutex_unlock(&video_lock);
	return 1;
}

static int unmap(c64_vm *vm, video_mapping *map) {
	if (c64_thunk_vm_unmap_host(vm, map->guest, map->mapped) != C64_OK) {
		pthread_mutex_lock(&video_lock);
		map->next = mappings;
		mappings = map;
		pthread_mutex_unlock(&video_lock);
		return -1;
	}
	int rc = host_munmap(map->host, map->length);
	release_file(map->owner);
	free(map);
	return rc;
}

static uint64_t video_munmap(c64_native_frame *f, void *symbol) {
	(void)symbol;
	pthread_mutex_lock(&video_lock);
	video_mapping **link = &mappings;
	while (*link && ((*link)->vm_id != f->vm->id || (*link)->guest != f->ctx->x[0] ||
					(*link)->length != f->ctx->x[1]))
		link = &(*link)->next;
	video_mapping *map = *link;
	if (map)
		*link = map->next;
	pthread_mutex_unlock(&video_lock);
	return result(f, map ? unmap(f->vm, map) : -1);
}

void c64_v4l2_vm_cleanup(c64_vm *vm) {
	pthread_mutex_lock(&video_lock);
	video_mapping **link = &mappings;
	while (*link) {
		video_mapping *map = *link;
		if (map->vm_id != vm->id) {
			link = &map->next;
			continue;
		}
		*link = map->next;
		pthread_mutex_unlock(&video_lock);
		(void)c64_thunk_vm_unmap_host(vm, map->guest, map->mapped);
		(void)host_munmap(map->host, map->length);
		release_file(map->owner);
		free(map);
		pthread_mutex_lock(&video_lock);
		link = &mappings;
	}
	video_file **slot = &files;
	while (*slot) {
		video_file *file = *slot;
		if (file->vm_id != vm->id) {
			slot = &file->next;
			continue;
		}
		*slot = file->next;
		pthread_mutex_unlock(&video_lock);
		release_file(file);
		pthread_mutex_lock(&video_lock);
		slot = &files;
	}
	pthread_mutex_unlock(&video_lock);
}

const c64_host_lib_desc *c64_v4l2_lib_descs(size_t *count) {
	static const c64_host_sym_desc symbols[] = {
		{"v4l2_open", nullptr, video_open, false},
		{"v4l2_close", nullptr, video_close, false},
		{"v4l2_dup", nullptr, video_dup, false},
		{"v4l2_fd_open", nullptr, video_fd_open, false},
		{"v4l2_read", nullptr, video_read, false},
		{"v4l2_write", nullptr, video_write, false},
		{"v4l2_ioctl", nullptr, video_ioctl, false},
		{"v4l2_mmap", nullptr, video_mmap, false},
		{"v4l2_munmap", nullptr, video_munmap, false},
		{"v4l2_set_control", nullptr, video_set, false},
		{"v4l2_get_control", nullptr, video_get, false},
	};
	static const c64_host_lib_desc lib = {"libv4l2.so", names, symbols, sizeof(symbols) / sizeof(*symbols)};
	*count = 1;
	return &lib;
}
