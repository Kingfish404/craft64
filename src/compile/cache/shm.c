#define _GNU_SOURCE
#include "compile/cache/shm_internal.h"
#include "core/base/format.h"
#include "core/host/linux/host.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

static const uint64_t SHM_DEFAULT_MAX_CAP = UINT64_C(4096) << 20; /* 4096 MiB automatic cap */

static pthread_mutex_t shm_lock = PTHREAD_MUTEX_INITIALIZER;
static shm_region shm = {.fd = -1};
static shm_region aot_ro = {.fd = -1};
static int shm_state;     /* 0 = uninit, 1 = active, 2 = deferred post-fork remap, -1 = disabled/failed */
static int aot_ro_active; /* 0 = closed, 1 = read-only bundle mapped */
static bool shm_stats_enabled;
static bool shm_stats_registered;
static bool aot_save_registered;
static char aot_save_path[4096];
static uint64_t shm_proc_hits;
static uint64_t shm_proc_misses;
static uint64_t shm_proc_puts;
static uint64_t aot_proc_hits;
static thread_local uint32_t shm_tls_hits;

static bool shm_ensure_mapped(void) {
	int st = __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE);
	if (st == 1)
		return true;
	if (st != 2)
		return false;
	pthread_mutex_lock(&shm_lock);
	st = __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE);
	if (st == 1) {
		pthread_mutex_unlock(&shm_lock);
		return true;
	}
	if (st != 2 || shm.fd < 0 || !shm.capacity) {
		pthread_mutex_unlock(&shm_lock);
		return false;
	}
	void *map = mmap(nullptr, (size_t)shm.capacity, PROT_READ | PROT_WRITE, MAP_SHARED, shm.fd, 0);
	if (map == MAP_FAILED) {
		close(shm.fd);
		shm = (shm_region){.fd = -1};
		__atomic_store_n(&shm_state, -1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&shm_lock);
		return false;
	}
#ifdef MADV_HUGEPAGE
	(void)madvise(map, (size_t)shm.capacity, MADV_HUGEPAGE);
#endif
#ifdef MADV_DONTFORK
	(void)madvise(map, (size_t)shm.capacity, MADV_DONTFORK);
#endif
	uint32_t *buckets = (uint32_t *)(void *)((uint8_t *)map + SHM_BUCKET_OFFSET);
	shm.base = map;
	shm.hdr = map;
	shm.buckets = buckets;
	shm.pc_buckets = buckets + SHM_BUCKETS;
	__atomic_store_n(&shm_state, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&shm_lock);
	return true;
}

static void shm_stats_dump(void) {
	if (__atomic_load_n(&shm_state, __ATOMIC_ACQUIRE) != 1 || !shm.hdr)
		return;
	uint64_t hits = __atomic_load_n(&shm_proc_hits, __ATOMIC_RELAXED);
	uint64_t ahits = __atomic_load_n(&aot_proc_hits, __ATOMIC_RELAXED);
	uint64_t misses = __atomic_load_n(&shm_proc_misses, __ATOMIC_RELAXED);
	uint64_t puts = __atomic_load_n(&shm_proc_puts, __ATOMIC_RELAXED);
	if (!hits && !ahits && !misses && !puts)
		return;
	uint64_t entries = __atomic_load_n(&shm.hdr->entries, __ATOMIC_RELAXED);
	uint64_t total_hits = __atomic_load_n(&shm.hdr->hits, __ATOMIC_RELAXED);
	uint64_t used = __atomic_load_n(&shm.hdr->alloc_pos, __ATOMIC_RELAXED);
	fprintf(stderr,
			"craft64: shm_cache pid=%d hits=%" PRIu64 " aot_hits=%" PRIu64 " misses=%" PRIu64
			" puts=%" PRIu64 " shared_entries=%" PRIu64 " shared_hits=%" PRIu64 " used=%" PRIu64
			"/%" PRIu64 " KiB\n",
			(int)getpid(), hits, ahits, misses, puts, entries, total_hits, used >> 10,
			shm.capacity >> 10);
}

static bool shm_lock_dir(int fd) {
	while (flock(fd, LOCK_EX))
		if (errno != EINTR)
			return false;
	return true;
}

static bool shm_open_bundle_locked(const char *path) {
	if (!path || path[0] != '/')
		return false;
	uint64_t fp[2];
	if (!c64_shm_fingerprint(fp))
		return false;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return false;
	struct stat st;
	if (fstat(fd, &st) != 0 || !c64_shm_bundle_file_ok(&st) || st.st_size <= 0 ||
		(uint64_t)st.st_size > SHM_HARD_MAX_CAP) {
		close(fd);
		return false;
	}
	uint64_t size = (uint64_t)st.st_size;
	void *map = mmap(nullptr, (size_t)size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return false;
	const c64_shm_header *hdr = map;
	if (!c64_shm_valid_bundle_header(hdr, size, fp)) {
		munmap(map, (size_t)size);
		return false;
	}
	if (aot_ro.base) {
		__atomic_store_n(&aot_ro_active, 0, __ATOMIC_RELEASE);
		munmap(aot_ro.base, (size_t)aot_ro.capacity);
	}
	uint32_t *buckets = (uint32_t *)(void *)((uint8_t *)map + SHM_BUCKET_OFFSET);
	aot_ro = (shm_region){
		.base = map,
		.hdr = map,
		.buckets = buckets,
		.pc_buckets = buckets + SHM_BUCKETS,
		.data_offset = hdr->data_offset,
		.capacity = size,
		.fd = -1,
	};
	__atomic_store_n(&aot_ro_active, 1, __ATOMIC_RELEASE);
	return true;
}

static void shm_aot_save_atexit(void) {
	if (aot_save_path[0])
		(void)c64_shm_save_bundle(aot_save_path);
}

static int shm_elevate_fd(int fd) {
	int high = fcntl(fd, F_DUPFD_CLOEXEC, SHM_FD_FLOOR);
	if (high >= 0) {
		close(fd);
		return high;
	}
	return fd;
}

static void shm_sweep_stale(int dir_fd, const char *keep_name) {
	int dup_fd = openat(dir_fd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	if (dup_fd < 0)
		return;
	DIR *d = fdopendir(dup_fd);
	if (!d) {
		close(dup_fd);
		return;
	}
	time_t now = time(nullptr);
	struct dirent *ent;
	while ((ent = readdir(d))) {
		const char *name = ent->d_name;
		size_t len = strlen(name);
		if (len != 25u || strncmp(name, "memo-", 5u) != 0 || strcmp(name + 21u, ".shm") != 0 ||
			strcmp(name, keep_name) == 0)
			continue;
		struct stat st;
		if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode) ||
			st.st_uid != geteuid())
			continue;
		bool removable = now > st.st_mtim.tv_sec + SHM_STALE_SEC;
		if (!removable) {
			int cfd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
			if (cfd >= 0) {
				if (flock(cfd, LOCK_EX | LOCK_NB) == 0)
					removable = true;
				close(cfd);
			}
		}
		if (removable)
			(void)unlinkat(dir_fd, name, 0);
	}
	closedir(d);
}

static uint64_t shm_choose_capacity(int dir_fd, uint64_t requested) {
	uint64_t cap = requested;
	if (!cap) {
		uint64_t avail = c64_host_memory_available();
		if (avail >= (UINT64_C(16) << 30))
			cap = SHM_DEFAULT_MAX_CAP;
		else if (avail >= (UINT64_C(10) << 30))
			cap = UINT64_C(3072) << 20;
		else if (avail >= (UINT64_C(6) << 30))
			cap = UINT64_C(1536) << 20;
		else if (avail >= (UINT64_C(4) << 30))
			cap = UINT64_C(512) << 20;
		else if (avail >= (UINT64_C(2) << 30))
			cap = UINT64_C(128) << 20;
		else
			cap = UINT64_C(32) << 20;
	}
	struct statvfs vfs;
	if (fstatvfs(dir_fd, &vfs) == 0 && vfs.f_frsize > 0) {
		uint64_t fs_avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
		uint64_t fs_cap = fs_avail <= (UINT64_C(256) << 20) ? fs_avail / 2u
						: fs_avail <= (UINT64_C(512) << 20) ? (UINT64_C(128) << 20)
															: fs_avail / 3u;
		if (fs_cap < cap)
			cap = fs_cap;
	}
	uint64_t min_cap = requested && requested < SHM_MIN_CAP ? requested : SHM_MIN_CAP;
	uint64_t floor_cap = shm_data_start() + SHM_CHUNK_BYTES;
	if (min_cap < floor_cap)
		min_cap = floor_cap;
	if (cap < min_cap)
		return 0;
	if (cap > SHM_HARD_MAX_CAP)
		cap = SHM_HARD_MAX_CAP;
	return cap & ~UINT64_C(4095);
}

static bool shm_try_attach(int dir_fd, const char *name, const uint64_t fp[2]) {
	int fd = openat(dir_fd, name, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return false;
	struct stat st;
	if (fstat(fd, &st) != 0 || !c64_shm_owned_file(&st) || st.st_size <= 0 ||
		(uint64_t)st.st_size > SHM_HARD_MAX_CAP) {
		close(fd);
		return false;
	}
	uint64_t size = (uint64_t)st.st_size;
	void *map = mmap(nullptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return false;
	}
	c64_shm_header *hdr = map;
	if (!c64_shm_valid_header(hdr, size, fp)) {
		munmap(map, (size_t)size);
		close(fd);
		return false;
	}
	(void)flock(fd, LOCK_SH | LOCK_NB);
#ifdef MADV_HUGEPAGE
	(void)madvise(map, (size_t)size, MADV_HUGEPAGE);
#endif
#ifdef MADV_DONTFORK
	(void)madvise(map, (size_t)size, MADV_DONTFORK);
#endif
	uint32_t *buckets = (uint32_t *)(void *)((uint8_t *)map + SHM_BUCKET_OFFSET);
	shm = (shm_region){
		.base = map,
		.hdr = hdr,
		.buckets = buckets,
		.pc_buckets = buckets + SHM_BUCKETS,
		.data_offset = hdr->data_offset,
		.capacity = size,
		.fd = shm_elevate_fd(fd),
	};
	return true;
}

static bool shm_open_in_dir(const char *dir, uint64_t max_bytes, bool explicit_enable) {
	if (!dir || dir[0] != '/')
		return false;
	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		if (explicit_enable || shm_stats_enabled)
			fprintf(stderr, "craft64: shm_cache skipped path=%s reason=mkdir_errno_%d\n", dir, errno);
		return false;
	}
	int dir_fd = open(dir, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
	if (dir_fd < 0) {
		if (explicit_enable || shm_stats_enabled)
			fprintf(stderr, "craft64: shm_cache skipped path=%s reason=open_errno_%d\n", dir, errno);
		return false;
	}
	struct stat dst;
	if (fstat(dir_fd, &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != geteuid() ||
		(dst.st_mode & 0777) != 0700) {
		if (explicit_enable || shm_stats_enabled)
			fprintf(stderr,
					"craft64: shm_cache skipped path=%s reason=owner_or_mode "
					"(need uid=%u mode=0700, got uid=%u mode=%04o)\n",
					dir, (unsigned)geteuid(), (unsigned)dst.st_uid,
					(unsigned)(dst.st_mode & 0777));
		close(dir_fd);
		return false;
	}
	uint64_t fp[2];
	if (!c64_shm_fingerprint(fp)) {
		close(dir_fd);
		return false;
	}
	char name[32];
	snprintf(name, sizeof(name), "memo-%016" PRIx64 ".shm", fp[0]);

	/* Fast path: lock-free attach to an existing initialized shm cache. */
	if (shm_try_attach(dir_fd, name, fp)) {
		close(dir_fd);
		return true;
	}

	/* Slow path: serialize creation and atomic publication under dir flock. */
	if (!shm_lock_dir(dir_fd)) {
		close(dir_fd);
		return false;
	}
	if (shm_try_attach(dir_fd, name, fp)) {
		flock(dir_fd, LOCK_UN);
		close(dir_fd);
		return true;
	}
	/* Skip creating an ephemeral shared cache for PID 1 inside a default 64 MiB
		container /dev/shm when no pre-existing cache is mounted and the user did
		not explicitly opt in via CRAFT64_SHARED_CACHE*. */
	if (!explicit_enable && getpid() == 1) {
		struct statvfs vfs;
		if (fstatvfs(dir_fd, &vfs) == 0 && vfs.f_frsize > 0) {
			uint64_t fs_total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
			if (fs_total > 0 && fs_total <= (UINT64_C(64) << 20)) {
				flock(dir_fd, LOCK_UN);
				close(dir_fd);
				return false;
			}
		}
	}
	(void)unlinkat(dir_fd, name, 0);

	uint64_t cap = shm_choose_capacity(dir_fd, max_bytes);
	if (!cap) {
		flock(dir_fd, LOCK_UN);
		close(dir_fd);
		return false;
	}
	static unsigned shm_temp_seq;
	unsigned seq = __atomic_fetch_add(&shm_temp_seq, 1u, __ATOMIC_RELAXED);
	char temp[64];
	snprintf(temp, sizeof(temp), ".shm-%ju-%u", (uintmax_t)getpid(), seq);
	int fd = openat(dir_fd, temp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		flock(dir_fd, LOCK_UN);
		close(dir_fd);
		return false;
	}
	uint64_t dstart = shm_data_start();
	uint64_t init_commit = dstart + SHM_CHUNK_BYTES;
	if (init_commit > cap)
		init_commit = cap;
	bool ok = ftruncate(fd, (off_t)cap) == 0 && fallocate(fd, 0, 0, (off_t)init_commit) == 0;
	void *map = ok ? mmap(nullptr, (size_t)cap, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
					: MAP_FAILED;
	if (map == MAP_FAILED) {
		close(fd);
		(void)unlinkat(dir_fd, temp, 0);
		flock(dir_fd, LOCK_UN);
		close(dir_fd);
		return false;
	}
	c64_shm_header *hdr = map;
	c64_shm_init_header(hdr, fp, dstart, cap, init_commit);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	if (renameat(dir_fd, temp, dir_fd, name) != 0) {
		munmap(map, (size_t)cap);
		close(fd);
		(void)unlinkat(dir_fd, temp, 0);
		flock(dir_fd, LOCK_UN);
		close(dir_fd);
		return false;
	}
	(void)flock(fd, LOCK_SH | LOCK_NB);
#ifdef MADV_HUGEPAGE
	(void)madvise(map, (size_t)cap, MADV_HUGEPAGE);
#endif
#ifdef MADV_DONTFORK
	(void)madvise(map, (size_t)cap, MADV_DONTFORK);
#endif
	shm_sweep_stale(dir_fd, name);
	flock(dir_fd, LOCK_UN);
	close(dir_fd);
	uint32_t *buckets = (uint32_t *)(void *)((uint8_t *)map + SHM_BUCKET_OFFSET);
	shm = (shm_region){
		.base = map,
		.hdr = hdr,
		.buckets = buckets,
		.pc_buckets = buckets + SHM_BUCKETS,
		.data_offset = dstart,
		.capacity = cap,
		.fd = shm_elevate_fd(fd),
	};
	return true;
}

static const c64_shm_entry *shm_find_in_chain(const shm_region *r, uint32_t off8, uint64_t hash,
												const c64_block_key *k) {
	for (unsigned step = 0; off8 && step < SHM_MAX_CHAIN; ++step) {
		const c64_shm_entry *e = c64_shm_entry_at(r, off8);
		if (!e)
			return nullptr;
		if (c64_shm_match(e, hash, k))
			return e;
		off8 = __atomic_load_n(&e->next_off8, __ATOMIC_ACQUIRE);
	}
	return nullptr;
}

static bool shm_ensure_committed(const shm_region *r, uint64_t need) {
	if (need > r->capacity)
		return false;
	uint64_t comm = __atomic_load_n(&r->hdr->committed, __ATOMIC_ACQUIRE);
	if (need <= comm)
		return true;
	uint64_t target = (need + SHM_CHUNK_BYTES - 1u) & ~(uint64_t)(SHM_CHUNK_BYTES - 1u);
	if (target > r->capacity)
		target = r->capacity;
	while (fallocate(r->fd, 0, (off_t)comm, (off_t)(target - comm)) != 0) {
		if (errno == EINTR)
			continue;
		return false;
	}
	while (comm < target &&
			!__atomic_compare_exchange_n(&r->hdr->committed, &comm, target, true, __ATOMIC_RELEASE,
										__ATOMIC_ACQUIRE)) {
	}
	return true;
}

static uint64_t shm_alloc(const shm_region *r, size_t total) {
	total = align8(total);
	uint64_t cur = __atomic_load_n(&r->hdr->alloc_pos, __ATOMIC_RELAXED);
	for (;;) {
		if (cur < r->data_offset || total > r->capacity || cur > r->capacity - total) {
			if (cur >= r->data_offset && r->capacity >= cur && r->capacity - cur < 8192u)
				__atomic_store_n(&r->hdr->full_flag, 1u, __ATOMIC_RELEASE);
			return 0;
		}
		if (cur + total > __atomic_load_n(&r->hdr->committed, __ATOMIC_ACQUIRE)) {
			if (!shm_ensure_committed(r, cur + total)) {
				__atomic_store_n(&r->hdr->full_flag, 1u, __ATOMIC_RELEASE);
				return 0;
			}
		}
		if (__atomic_compare_exchange_n(&r->hdr->alloc_pos, &cur, cur + total, true,
										__ATOMIC_RELAXED, __ATOMIC_RELAXED))
			return cur;
	}
}

bool c64_shm_enable(bool default_on) {
	const char *env = secure_getenv("CRAFT64_SHARED_CACHE");
	if (env && (env[0] == '\0' || strcmp(env, "off") == 0 || strcmp(env, "0") == 0)) {
		pthread_mutex_lock(&shm_lock);
		if (shm_state == 0)
			__atomic_store_n(&shm_state, -1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&shm_lock);
		return false;
	}
	bool want = default_on || (env != nullptr && env[0] != '\0');
	if (!want)
		return false;
	int state = __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE);
	if (state != 0)
		return state == 1 || state == 2;
	pthread_mutex_lock(&shm_lock);
	if (shm_state != 0) {
		bool active = shm_state == 1 || shm_state == 2;
		pthread_mutex_unlock(&shm_lock);
		return active;
	}
	if (geteuid() != getuid() || getegid() != getgid()) {
		__atomic_store_n(&shm_state, -1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&shm_lock);
		return false;
	}
	const char *stats = secure_getenv("CRAFT64_SHARED_CACHE_STATS");
	if (stats && stats[0] && strcmp(stats, "0") != 0) {
		shm_stats_enabled = true;
		if (!shm_stats_registered) {
			shm_stats_registered = true;
			atexit(shm_stats_dump);
		}
	}
	uint64_t req_bytes = 0;
	const char *mb_env = secure_getenv("CRAFT64_SHARED_CACHE_MB");
	if (mb_env && mb_env[0]) {
		char *end = nullptr;
		unsigned long long mb = strtoull(mb_env, &end, 10);
		if (end && *end == '\0' && mb > 0 && mb <= (SHM_HARD_MAX_CAP >> 20))
			req_bytes = (uint64_t)mb << 20;
	}
	bool explicit_enable = (env != nullptr && env[0] != '\0') || req_bytes != 0;
	bool ok = false;
	if (env && env[0] == '/') {
		ok = shm_open_in_dir(env, req_bytes, true);
	} else {
		char path[4096];
		if (c64_format(path, sizeof(path), "/dev/shm/craft64-%ju", (uintmax_t)geteuid()))
			ok = shm_open_in_dir(path, req_bytes, explicit_enable);
		if (!ok) {
			const char *runtime = secure_getenv("XDG_RUNTIME_DIR");
			if (runtime && runtime[0] == '/' &&
				c64_format(path, sizeof(path), "%s/craft64-shm", runtime))
				ok = shm_open_in_dir(path, req_bytes, explicit_enable);
		}
	}
	uint64_t fp[2];
	const char *b_env = secure_getenv("CRAFT64_AOT_BUNDLE");
	if (b_env && (b_env[0] == '\0' || strcmp(b_env, "0") == 0 || strcmp(b_env, "off") == 0)) {
		/* Explicitly disabled. */
	} else if (b_env && b_env[0] == '/') {
		(void)shm_open_bundle_locked(b_env);
	} else if (c64_shm_fingerprint(fp)) {
		char def_path[4096];
		if (c64_shm_default_bundle_path(def_path, fp))
			(void)shm_open_bundle_locked(def_path);
	}
	if (ok) {
		const char *s_env = secure_getenv("CRAFT64_AOT_SAVE");
		if (s_env && s_env[0] && strcmp(s_env, "0") != 0 && strcmp(s_env, "off") != 0) {
			if (s_env[0] == '/') {
				(void)c64_format(aot_save_path, sizeof(aot_save_path), "%s", s_env);
			} else if (c64_shm_fingerprint(fp)) {
				(void)c64_shm_default_bundle_path(aot_save_path, fp);
			}
			if (aot_save_path[0] && !aot_save_registered) {
				aot_save_registered = true;
				atexit(shm_aot_save_atexit);
			}
		}
	}
	bool has_aot = __atomic_load_n(&aot_ro_active, __ATOMIC_ACQUIRE) == 1;
	__atomic_store_n(&shm_state, ok ? 1 : -1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&shm_lock);
	return ok || has_aot;
}

bool c64_shm_open_dir(const char *dir, uint64_t max_bytes) {
	pthread_mutex_lock(&shm_lock);
	if (shm_state == 1 || shm_state == 2) {
		if (shm.base)
			munmap(shm.base, (size_t)shm.capacity);
		if (shm.fd >= 0)
			close(shm.fd);
		shm = (shm_region){.fd = -1};
		__atomic_store_n(&shm_state, 0, __ATOMIC_RELEASE);
	}
	bool ok = shm_open_in_dir(dir, max_bytes, true);
	__atomic_store_n(&shm_state, ok ? 1 : -1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&shm_lock);
	return ok;
}

void c64_shm_close(void) {
	pthread_mutex_lock(&shm_lock);
	__atomic_store_n(&shm_state, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&aot_ro_active, 0, __ATOMIC_RELEASE);
	if (shm.base)
		munmap(shm.base, (size_t)shm.capacity);
	if (shm.fd >= 0)
		close(shm.fd);
	shm = (shm_region){.fd = -1};
	if (aot_ro.base)
		munmap(aot_ro.base, (size_t)aot_ro.capacity);
	aot_ro = (shm_region){.fd = -1};
	pthread_mutex_unlock(&shm_lock);
}

bool c64_shm_open_bundle(const char *path) {
	pthread_mutex_lock(&shm_lock);
	bool ok = shm_open_bundle_locked(path);
	pthread_mutex_unlock(&shm_lock);
	return ok;
}

void c64_shm_close_bundle(void) {
	pthread_mutex_lock(&shm_lock);
	__atomic_store_n(&aot_ro_active, 0, __ATOMIC_RELEASE);
	if (aot_ro.base)
		munmap(aot_ro.base, (size_t)aot_ro.capacity);
	aot_ro = (shm_region){.fd = -1};
	pthread_mutex_unlock(&shm_lock);
}

bool c64_shm_save_bundle(const char *path) {
	if (!shm_ensure_mapped() || !path || path[0] != '/')
		return false;
	return c64_shm_write_bundle(&shm, path);
}

bool c64_shm_active(void) {
	int st = __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE);
	return st == 1 || st == 2 || __atomic_load_n(&aot_ro_active, __ATOMIC_ACQUIRE) == 1;
}

bool c64_shm_exists(const c64_block_key *key) {
	bool has_shm = shm_ensure_mapped();
	bool has_aot = __atomic_load_n(&aot_ro_active, __ATOMIC_ACQUIRE) == 1;
	if ((!has_shm && !has_aot) || !key || !key->count || key->count > C64_BLOCK_INSNS)
		return false;
	uint64_t h = c64_memo_hash(key);
	if (has_shm) {
		uint32_t head = __atomic_load_n(&shm.buckets[h & (SHM_BUCKETS - 1u)], __ATOMIC_ACQUIRE);
		if (shm_find_in_chain(&shm, head, h, key) != nullptr)
			return true;
	}
	if (has_aot) {
		uint32_t ahead = aot_ro.buckets[h & (SHM_BUCKETS - 1u)];
		return shm_find_in_chain(&aot_ro, ahead, h, key) != nullptr;
	}
	return false;
}

static c64_cache_lookup shm_decode_hit(const c64_shm_entry *e, bool from_aot, c64_artifact *a) {
	c64_cache_lookup lk = c64_shm_unpack_entry(e, a);
	if (lk != C64_CACHE_HIT)
		return lk;
	if (!from_aot) {
		if ((++shm_tls_hits & 255u) == 0u)
			__atomic_fetch_add(&shm.hdr->hits, 256u, __ATOMIC_RELAXED);
		if (shm_stats_enabled)
			__atomic_fetch_add(&shm_proc_hits, 1, __ATOMIC_RELAXED);
	} else if (shm_stats_enabled) {
		__atomic_fetch_add(&aot_proc_hits, 1, __ATOMIC_RELAXED);
	}
	return C64_CACHE_HIT;
}

c64_cache_lookup c64_shm_lookup(c64_frozen *r, c64_artifact *a) {
	bool has_shm = shm_ensure_mapped();
	bool has_aot = __atomic_load_n(&aot_ro_active, __ATOMIC_ACQUIRE) == 1;
	if ((!has_shm && !has_aot) || !r || !a)
		return C64_CACHE_MISS;
	const c64_block_key *k = &r->key;
	if (!k->count || k->count > C64_BLOCK_INSNS)
		return C64_CACHE_MISS;
	uint64_t h = c64_memo_hash(k);
	bool from_aot = false;
	const c64_shm_entry *e = nullptr;
	if (has_shm) {
		uint32_t head = __atomic_load_n(&shm.buckets[h & (SHM_BUCKETS - 1u)], __ATOMIC_ACQUIRE);
		e = shm_find_in_chain(&shm, head, h, k);
	}
	if (!e && has_aot) {
		uint32_t ahead = aot_ro.buckets[h & (SHM_BUCKETS - 1u)];
		e = shm_find_in_chain(&aot_ro, ahead, h, k);
		from_aot = e != nullptr;
	}
	if (!e) {
		if (shm_stats_enabled)
			__atomic_fetch_add(&shm_proc_misses, 1, __ATOMIC_RELAXED);
		return C64_CACHE_MISS;
	}
	a->key = *k;
	c64_cache_lookup lk = shm_decode_hit(e, from_aot, a);
	if (lk == C64_CACHE_HIT) {
		if (from_aot && aot_save_path[0])
			(void)c64_shm_put(k, a);
		r->key.count = e->built_count;
		r->key.flags = e->built_flags;
	}
	return lk;
}

static c64_cache_lookup shm_lookup_pc_in(const shm_region *reg, bool from_aot, uint64_t pc,
										uint32_t flags, uint32_t abi, bool exact,
										const c64_digest *profile, const uint8_t *page_data,
										c64_artifact *a) {
	uint64_t h = shm_pc_hash(pc, flags, abi, exact, profile);
	uint32_t off8 = from_aot
						? reg->pc_buckets[h & (SHM_PC_BUCKETS - 1u)]
						: __atomic_load_n(&reg->pc_buckets[h & (SHM_PC_BUCKETS - 1u)], __ATOMIC_ACQUIRE);
	for (unsigned step = 0; off8 && step < SHM_MAX_CHAIN; ++step) {
		const c64_shm_entry *e = c64_shm_entry_at(reg, off8);
		if (!e)
			return C64_CACHE_MISS;
		if (c64_shm_match_pc(e, pc, flags, abi, exact, profile, page_data, a)) {
			c64_cache_lookup lk = shm_decode_hit(e, from_aot, a);
			if (lk == C64_CACHE_HIT && from_aot && aot_save_path[0]) {
				c64_block_key rk = a->key;
				rk.count = e->req_count;
				rk.flags = e->req_flags;
				memcpy(rk.source, e->payload, (size_t)e->req_count * sizeof(uint32_t));
				(void)c64_shm_put(&rk, a);
			}
			return lk;
		}
		off8 = from_aot ? e->next_pc_off8
						: __atomic_load_n(&e->next_pc_off8, __ATOMIC_ACQUIRE);
	}
	return C64_CACHE_MISS;
}

c64_cache_lookup c64_shm_lookup_pc(uint64_t pc, uint32_t flags, uint32_t abi, bool exact,
									const c64_digest *profile, const uint8_t *page_data,
									c64_artifact *a) {
	bool has_shm = shm_ensure_mapped();
	bool has_aot = __atomic_load_n(&aot_ro_active, __ATOMIC_ACQUIRE) == 1;
	if ((!has_shm && !has_aot) || !profile || !page_data || !a || (pc & 3u) != 0)
		return C64_CACHE_MISS;
	c64_cache_lookup lk =
		has_shm ? shm_lookup_pc_in(&shm, false, pc, flags, abi, exact, profile, page_data, a)
				: C64_CACHE_MISS;
	if (lk == C64_CACHE_MISS && has_aot)
		lk = shm_lookup_pc_in(&aot_ro, true, pc, flags, abi, exact, profile, page_data, a);
	return lk;
}

bool c64_shm_put(const c64_block_key *request, const c64_artifact *a) {
	if (!shm_ensure_mapped() || !request || !a ||
		__atomic_load_n(&shm.hdr->full_flag, __ATOMIC_RELAXED) != 0 ||
		!c64_shm_packable(request, a))
		return false;
	uint64_t h = c64_memo_hash(request);
	unsigned b = (unsigned)(h & (SHM_BUCKETS - 1u));
	uint32_t head = __atomic_load_n(&shm.buckets[b], __ATOMIC_ACQUIRE);
	if (shm_find_in_chain(&shm, head, h, request))
		return true;

	c64_shm_sizes sizes;
	size_t total = c64_shm_entry_size(request, a, &sizes);
	uint64_t off = shm_alloc(&shm, total);
	if (!off)
		return false;

	c64_shm_entry *e = (c64_shm_entry *)(void *)(shm.base + off);
	c64_shm_pack_entry(e, request, a, h, &sizes);

	uint32_t new_off8 = (uint32_t)(off >> 3);
	head = __atomic_load_n(&shm.buckets[b], __ATOMIC_ACQUIRE);
	for (unsigned tries = 0; tries < 16u; ++tries) {
		if (shm_find_in_chain(&shm, head, h, request))
			return true;
		__atomic_store_n(&e->next_off8, head, __ATOMIC_RELAXED);
		if (__atomic_compare_exchange_n(&shm.buckets[b], &head, new_off8, false, __ATOMIC_RELEASE,
										__ATOMIC_ACQUIRE)) {
			if ((request->flags & ~(uint32_t)C64_MODE_MASK) == 0u) {
				uint64_t ph = shm_pc_hash(request->pc.value, request->flags, request->abi,
											request->exact, &request->profile);
				unsigned pb = (unsigned)(ph & (SHM_PC_BUCKETS - 1u));
				uint32_t phead = __atomic_load_n(&shm.pc_buckets[pb], __ATOMIC_ACQUIRE);
				for (unsigned pt = 0; pt < 16u; ++pt) {
					__atomic_store_n(&e->next_pc_off8, phead, __ATOMIC_RELAXED);
					if (__atomic_compare_exchange_n(&shm.pc_buckets[pb], &phead, new_off8, false,
													__ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
						break;
				}
			}
			__atomic_fetch_add(&shm.hdr->entries, 1, __ATOMIC_RELAXED);
			if (shm_stats_enabled)
				__atomic_fetch_add(&shm_proc_puts, 1, __ATOMIC_RELAXED);
			return true;
		}
	}
	return false;
}

void c64_shm_prefork(void) {
	pthread_mutex_lock(&shm_lock);
}

void c64_shm_postfork_parent(void) {
	pthread_mutex_unlock(&shm_lock);
}

void c64_shm_fork_child(void) {
	/* With MADV_DONTFORK, the 4 GiB MAP_SHARED VMA is omitted across fork();
		retain shm.fd and lazily re-mmap only if this child actually queries shm. */
	pthread_mutex_unlock(&shm_lock);
	shm_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
#ifdef MADV_DONTFORK
	if (__atomic_load_n(&shm_state, __ATOMIC_RELAXED) == 1 && shm.base && shm.fd >= 0) {
		shm.base = nullptr;
		shm.hdr = nullptr;
		shm.buckets = nullptr;
		shm.pc_buckets = nullptr;
		__atomic_store_n(&shm_state, 2, __ATOMIC_RELEASE);
	}
#endif
	__atomic_store_n(&shm_proc_hits, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&shm_proc_misses, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&shm_proc_puts, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&aot_proc_hits, 0, __ATOMIC_RELAXED);
	aot_save_path[0] = '\0';
	shm_tls_hits = 0;
}

#else
bool c64_shm_enable(bool default_on) {
	(void)default_on;
	return false;
}
bool c64_shm_open_dir(const char *dir, uint64_t max_bytes) {
	(void)dir;
	(void)max_bytes;
	return false;
}
void c64_shm_close(void) {}
bool c64_shm_open_bundle(const char *path) {
	(void)path;
	return false;
}
void c64_shm_close_bundle(void) {}
bool c64_shm_save_bundle(const char *path) {
	(void)path;
	return false;
}
bool c64_shm_active(void) {
	return false;
}
bool c64_shm_exists(const c64_block_key *key) {
	(void)key;
	return false;
}
c64_cache_lookup c64_shm_lookup(c64_frozen *r, c64_artifact *a) {
	(void)r;
	(void)a;
	return C64_CACHE_MISS;
}
c64_cache_lookup c64_shm_lookup_pc(uint64_t pc, uint32_t flags, uint32_t abi, bool exact,
									const c64_digest *profile, const uint8_t *page_data,
									c64_artifact *a) {
	(void)pc;
	(void)flags;
	(void)abi;
	(void)exact;
	(void)profile;
	(void)page_data;
	(void)a;
	return C64_CACHE_MISS;
}
bool c64_shm_put(const c64_block_key *request, const c64_artifact *a) {
	(void)request;
	(void)a;
	return false;
}
void c64_shm_prefork(void) {}
void c64_shm_postfork_parent(void) {}
void c64_shm_fork_child(void) {}
#endif
