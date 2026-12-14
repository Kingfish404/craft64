#define _GNU_SOURCE
#include "compile/cache/storage.h"
#include "core/base/digest.h"
#include "core/base/endian.h"
#include "core/base/format.h"
#include "core/host/linux/host.h"
#include "isa/aarch64/decode/decode.h"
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

enum {
	SHM_BUCKETS = 1u << 19,             /* 524,288 source-key buckets = 2 MiB */
	SHM_PC_BUCKETS = 1u << 19,          /* 524,288 PC-indexed fast buckets = 2 MiB */
	SHM_BUCKET_OFFSET = 4096u,          /* page-aligned bucket table */
	SHM_CHUNK_BYTES = 2u << 20,         /* 2 MiB fallocate growth chunks */
	SHM_MIN_CAP = 8u << 20,             /* 8 MiB minimum capacity (fits 62.5 MiB container /dev/shm) */
	SHM_MAX_CHAIN = 64u,                /* bounded probe length */
	SHM_FD_FLOOR = 1024,                /* keep host shm fd above C64_FD_LIMIT */
	SHM_VERSION = 6u,
	SHM_STALE_SEC = 600,                /* sweep old-fingerprint files >10 min old */
};

static const uint64_t SHM_DEFAULT_MAX_CAP = UINT64_C(3072) << 20; /* 3072 MiB automatic cap */
static const uint64_t SHM_HARD_MAX_CAP = UINT64_C(4096) << 20;    /* 4096 MiB env-configured cap */

#define SHM_MAGIC UINT64_C(0x324d485334364300) /* "\0C64SHM2" */

typedef struct {
	uint64_t magic;
	uint32_t version;
	uint32_t bucket_count;
	uint64_t fingerprint[2];
	uint64_t data_offset;
	uint64_t capacity;
	alignas(64) uint64_t committed;
	alignas(64) uint64_t alloc_pos;
	alignas(64) uint64_t entries;
	alignas(64) uint64_t hits;
	alignas(64) uint64_t full_flag;
} c64_shm_header;

/* Compact packed artifact tables inside shared memory:
	reloc: 4 B (vs 12 B), deopt: 12 B (vs 40 B), link: 16 B (vs 24 B). */
typedef uint32_t c64_shm_reloc;

typedef struct {
	uint16_t offset_w, recovery_w, slow_w;
	uint8_t instruction, element, access, size;
	uint8_t reason_frontier, resume;
} c64_shm_deopt;
static_assert(sizeof(c64_shm_deopt) == 12);

typedef struct {
	uint64_t target;
	uint16_t address_w, check_w, jump_w, pad;
} c64_shm_link;
static_assert(sizeof(c64_shm_link) == 16);

typedef struct {
	uint32_t next_off8;
	uint32_t req_count;
	uint64_t hash;
	uint64_t pc;
	c64_digest profile;
	uint32_t req_flags, abi;
	uint32_t built_count, built_flags;
	uint32_t word_count, reloc_count, deopt_count, link_count;
	uint32_t deferred_edges, cold_offset;
	uint8_t exact, kills_entry_flags, linear, pad0;
	uint32_t next_pc_off8;
	uint8_t host[32];
	alignas(8) uint8_t payload[];
} c64_shm_entry;

typedef struct {
	uint8_t *base;
	c64_shm_header *hdr;
	uint32_t *buckets;
	uint32_t *pc_buckets;
	uint64_t data_offset;
	uint64_t capacity;
	int fd;
} shm_region;

static pthread_mutex_t shm_lock = PTHREAD_MUTEX_INITIALIZER;
static shm_region shm = {.fd = -1};
static shm_region aot_ro = {.fd = -1};
static int shm_state;     /* 0 = uninit, 1 = active, -1 = disabled/failed */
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

static size_t align8(size_t n) {
	return (n + 7u) & ~(size_t)7u;
}

static uint64_t shm_data_start(void) {
	uint64_t end = (uint64_t)SHM_BUCKET_OFFSET +
					((uint64_t)SHM_BUCKETS + (uint64_t)SHM_PC_BUCKETS) * sizeof(uint32_t);
	return (end + 4095u) & ~UINT64_C(4095);
}

static uint64_t shm_pc_hash(uint64_t pc, uint32_t flags, uint32_t abi, bool exact,
							const c64_digest *profile) {
	uint64_t x = pc ^ ((uint64_t)flags << 32) ^ ((uint64_t)abi << 1) ^ (exact ? 1u : 0u) ^
				c64_load_le64(profile->bytes);
	x ^= x >> 30;
	x *= UINT64_C(0xbf58476d1ce4e5b9);
	x ^= x >> 27;
	x *= UINT64_C(0x94d049bb133111eb);
	return x ^ (x >> 31);
}

static bool shm_trace_is_linear(c64_guest_pc pc, const uint32_t *src, uint32_t count) {
	c64_guest_pc cur = pc;
	uint64_t lr = 0;
	for (uint32_t i = 0; i + 1u < count; ++i) {
		c64_guest_pc next = c64_trace_step(cur, src[i], &lr);
		if (next.value != cur.value + 4u)
			return false;
		cur = next;
	}
	return true;
}

static bool shm_fingerprint(uint64_t out[2]) {
	c64_host_caps caps = c64_host_capabilities();
	struct stat exe_st = {0};
	(void)stat("/proc/self/exe", &exe_st);
	uint8_t buf[16 * 8];
	uint64_t vals[16] = {
		SHM_MAGIC,
		SHM_VERSION,
		C64_NATIVE_ABI,
		C64_ART_SCHEMA,
		C64_BLOCK_INSNS,
		C64_CODE_WORDS,
		((uint64_t)C64_RELOCS << 32) | ((uint64_t)C64_DEOPTS << 16) | C64_LINKS,
		((uint64_t)sizeof(c64_shm_header) << 32) | sizeof(c64_shm_entry),
		((uint64_t)sizeof(c64_shm_reloc) << 32) | ((uint64_t)sizeof(c64_shm_deopt) << 16) |
			sizeof(c64_shm_link),
		((uint64_t)(caps.scalar_isa | caps.ext_isa) << 32) | ((uint64_t)caps.vlenb << 1) |
			(uint64_t)(caps.fast_lui_mem ? 1u : 0u),
		(uint64_t)exe_st.st_dev,
		(uint64_t)exe_st.st_ino,
		(uint64_t)exe_st.st_size,
		(uint64_t)exe_st.st_mtim.tv_sec,
		(uint64_t)exe_st.st_mtim.tv_nsec,
		SHM_BUCKETS,
	};
	for (unsigned i = 0; i < 16u; ++i)
		c64_store_le64(buf + i * 8u, vals[i]);
	c64_digest d;
	if (c64_identity("craft64.shm.memo", C64_NATIVE_ABI, (c64_byte_span){buf, sizeof(buf)}, &d) !=
		C64_OK)
		return false;
	out[0] = c64_load_le64(d.bytes);
	out[1] = c64_load_le64(d.bytes + 8);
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

static bool shm_owned_file(const struct stat *st) {
	return S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 0077) &&
			st->st_nlink <= 1;
}

static bool shm_valid_header(const c64_shm_header *h, uint64_t file_size, const uint64_t fp[2]) {
	uint64_t dstart = shm_data_start();
	if (file_size < dstart + SHM_CHUNK_BYTES)
		return false;
	return h->magic == SHM_MAGIC && h->version == SHM_VERSION && h->bucket_count == SHM_BUCKETS &&
			h->fingerprint[0] == fp[0] && h->fingerprint[1] == fp[1] && h->data_offset == dstart &&
			h->capacity == file_size;
}

static bool shm_valid_bundle_header(const c64_shm_header *h, uint64_t file_size,
									const uint64_t fp[2]) {
	uint64_t dstart = shm_data_start();
	if (file_size < dstart || file_size > SHM_HARD_MAX_CAP)
		return false;
	return h->magic == SHM_MAGIC && h->version == SHM_VERSION && h->bucket_count == SHM_BUCKETS &&
			h->fingerprint[0] == fp[0] && h->fingerprint[1] == fp[1] && h->data_offset == dstart &&
			h->capacity == file_size && h->alloc_pos >= dstart && h->alloc_pos <= file_size;
}

static bool shm_bundle_file_ok(const struct stat *st) {
	uid_t uid = geteuid();
	return S_ISREG(st->st_mode) && (st->st_uid == uid || st->st_uid == 0) &&
			!(st->st_mode & 0022) && st->st_nlink <= 1;
}

static bool shm_default_bundle_path(char out[static 4096], const uint64_t fp[2]) {
	const char *xdg = secure_getenv("XDG_CACHE_HOME");
	char base[3800];
	if (xdg && xdg[0] == '/') {
		if (!c64_format(base, sizeof(base), "%s/craft64", xdg))
			return false;
	} else {
		const char *home = secure_getenv("HOME");
		if (!home || home[0] != '/')
			return false;
		if (!c64_format(base, sizeof(base), "%s/.cache/craft64", home))
			return false;
	}
	return c64_format(out, 4096, "%s/aot-%016" PRIx64 ".c64b", base, fp[0]);
}

static bool shm_open_bundle_locked(const char *path) {
	if (!path || path[0] != '/')
		return false;
	uint64_t fp[2];
	if (!shm_fingerprint(fp))
		return false;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return false;
	struct stat st;
	if (fstat(fd, &st) != 0 || !shm_bundle_file_ok(&st) || st.st_size <= 0 ||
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
	if (!shm_valid_bundle_header(hdr, size, fp)) {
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
		if (avail >= (UINT64_C(22) << 30))
			cap = SHM_DEFAULT_MAX_CAP;
		else if (avail >= (UINT64_C(10) << 30))
			cap = UINT64_C(2048) << 20;
		else if (avail >= (UINT64_C(6) << 30))
			cap = UINT64_C(1280) << 20;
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
															: fs_avail / 4u;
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
	if (fstat(fd, &st) != 0 || !shm_owned_file(&st) || st.st_size <= 0 ||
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
	if (!shm_valid_header(hdr, size, fp)) {
		munmap(map, (size_t)size);
		close(fd);
		return false;
	}
	(void)flock(fd, LOCK_SH | LOCK_NB);
#ifdef MADV_HUGEPAGE
	(void)madvise(map, (size_t)size, MADV_HUGEPAGE);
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
	if (!shm_fingerprint(fp)) {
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
	hdr->magic = SHM_MAGIC;
	hdr->version = SHM_VERSION;
	hdr->bucket_count = SHM_BUCKETS;
	hdr->fingerprint[0] = fp[0];
	hdr->fingerprint[1] = fp[1];
	hdr->data_offset = dstart;
	hdr->capacity = cap;
	hdr->committed = init_commit;
	hdr->alloc_pos = dstart;
	hdr->entries = 0;
	hdr->hits = 0;
	hdr->full_flag = 0;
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

static bool shm_entry_valid(const c64_shm_entry *e, uint64_t off, uint64_t cap) {
	if (e->req_count == 0 || e->req_count > C64_BLOCK_INSNS || e->built_count == 0 ||
		e->built_count > e->req_count || e->word_count == 0 || e->word_count > C64_CODE_WORDS ||
		e->reloc_count > C64_RELOCS || e->deopt_count > C64_DEOPTS || e->link_count > C64_LINKS ||
		e->exact > 1 || e->deferred_edges >= (1u << e->link_count) ||
		e->cold_offset > e->word_count * 4u)
		return false;
	uint64_t s_src = align8((size_t)e->req_count * sizeof(uint32_t));
	uint64_t s_words = align8((size_t)e->word_count * sizeof(uint32_t));
	uint64_t s_relocs = align8((size_t)e->reloc_count * sizeof(c64_shm_reloc));
	uint64_t s_deopts = align8((size_t)e->deopt_count * sizeof(c64_shm_deopt));
	uint64_t s_links = align8((size_t)e->link_count * sizeof(c64_shm_link));
	uint64_t total = (uint64_t)sizeof(c64_shm_entry) + s_src + s_words + s_relocs + s_deopts +
					s_links;
	return total <= cap && off <= cap - total;
}

static bool shm_match(const c64_shm_entry *e, uint64_t hash, const c64_block_key *k) {
	if (e->hash != hash || e->pc != k->pc.value || e->req_count != k->count ||
		e->req_flags != k->flags || e->abi != k->abi || e->exact != (uint8_t)k->exact ||
		memcmp(e->profile.bytes, k->profile.bytes, 32) != 0)
		return false;
	return memcmp(e->payload, k->source, k->count * sizeof(k->source[0])) == 0;
}

static const c64_shm_entry *shm_find_in_chain(const shm_region *r, uint32_t off8, uint64_t hash,
												const c64_block_key *k) {
	for (unsigned step = 0; off8 && step < SHM_MAX_CHAIN; ++step) {
		uint64_t off = (uint64_t)off8 << 3;
		if (off < r->data_offset || off > r->capacity - sizeof(c64_shm_entry))
			return nullptr;
		const c64_shm_entry *e = (const c64_shm_entry *)(const void *)(r->base + off);
		if (!shm_entry_valid(e, off, r->capacity))
			return nullptr;
		if (shm_match(e, hash, k))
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

static bool shm_pack_tables_ok(const c64_artifact *a) {
	uint32_t max_bytes = a->word_count * 4u;
	for (uint32_t i = 0; i < a->reloc_count; ++i) {
		c64_reloc r = a->relocs[i];
		if ((r.offset | r.target) & 3u || r.offset > max_bytes || r.target > max_bytes ||
			r.kind > 3u)
			return false;
	}
	for (uint32_t i = 0; i < a->deopt_count; ++i) {
		c64_deopt d = a->deopts[i];
		if ((d.offset | d.recovery | d.slow) & 3u || d.offset > max_bytes ||
			d.recovery > max_bytes || d.slow > max_bytes || d.instruction > 255u ||
			d.element > 255u || d.access > 255u || d.size > 255u || d.reason > 15u ||
			d.frontier > 15u || d.resume > 255u)
			return false;
	}
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_direct_link l = a->links[i];
		if ((l.address | l.check | l.jump) & 3u || l.address > max_bytes || l.check > max_bytes ||
			l.jump > max_bytes)
			return false;
	}
	return true;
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
		return state == 1;
	pthread_mutex_lock(&shm_lock);
	if (shm_state != 0) {
		bool active = shm_state == 1;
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
	} else if (shm_fingerprint(fp)) {
		char def_path[4096];
		if (shm_default_bundle_path(def_path, fp))
			(void)shm_open_bundle_locked(def_path);
	}
	if (ok) {
		const char *s_env = secure_getenv("CRAFT64_AOT_SAVE");
		if (s_env && s_env[0] && strcmp(s_env, "0") != 0 && strcmp(s_env, "off") != 0) {
			if (s_env[0] == '/') {
				(void)c64_format(aot_save_path, sizeof(aot_save_path), "%s", s_env);
			} else if (shm_fingerprint(fp)) {
				(void)shm_default_bundle_path(aot_save_path, fp);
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
	if (shm_state == 1) {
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

static bool write_all_fd(int fd, const uint8_t *buf, size_t n) {
	size_t off = 0;
	while (off < n) {
		ssize_t w = write(fd, buf + off, n - off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return false;
		off += (size_t)w;
	}
	return true;
}

bool c64_shm_save_bundle(const char *path) {
	if (__atomic_load_n(&shm_state, __ATOMIC_ACQUIRE) != 1 || !path || path[0] != '/')
		return false;
	uint64_t alloc_pos = __atomic_load_n(&shm.hdr->alloc_pos, __ATOMIC_ACQUIRE);
	uint64_t entries = __atomic_load_n(&shm.hdr->entries, __ATOMIC_ACQUIRE);
	if (!entries || alloc_pos < shm.data_offset || alloc_pos > shm.capacity)
		return false;
	uint64_t save_bytes = (alloc_pos + 4095u) & ~UINT64_C(4095);
	if (save_bytes > shm.capacity)
		save_bytes = shm.capacity;
	/* Ensure parent directories exist. */
	char dir_buf[4096];
	size_t plen = strlen(path);
	if (plen >= sizeof(dir_buf) - 64u)
		return false;
	memcpy(dir_buf, path, plen + 1u);
	for (char *p = dir_buf + 1; *p; ++p) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(dir_buf, 0700);
			*p = '/';
		}
	}
	char tmp[4160];
	if (!c64_format(tmp, sizeof(tmp), "%s.tmp-%ju", path, (uintmax_t)getpid()))
		return false;
	int fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	alignas(64) uint8_t page0[4096];
	memcpy(page0, shm.base, sizeof(page0));
	c64_shm_header *hdr = (c64_shm_header *)(void *)page0;
	hdr->capacity = save_bytes;
	hdr->committed = save_bytes;
	hdr->alloc_pos = alloc_pos;
	hdr->full_flag = 0;
	bool ok = write_all_fd(fd, page0, sizeof(page0)) &&
			write_all_fd(fd, shm.base + sizeof(page0), (size_t)(save_bytes - sizeof(page0)));
	close(fd);
	if (ok && rename(tmp, path) == 0)
		return true;
	(void)unlink(tmp);
	return false;
}

bool c64_shm_active(void) {
	return __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE) == 1 ||
			__atomic_load_n(&aot_ro_active, __ATOMIC_ACQUIRE) == 1;
}

bool c64_shm_exists(const c64_block_key *key) {
	bool has_shm = __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE) == 1;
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

static c64_cache_lookup shm_unpack_entry(const c64_shm_entry *e, bool from_aot, c64_artifact *a) {
	a->key.count = e->built_count;
	a->key.flags = e->built_flags;
	a->word_count = e->word_count;
	a->reloc_count = e->reloc_count;
	a->deopt_count = e->deopt_count;
	a->link_count = e->link_count;
	a->deferred_edges = e->deferred_edges;
	a->cold_offset = e->cold_offset;
	a->kills_entry_flags = e->kills_entry_flags != 0;
	memcpy(a->host, e->host, sizeof(a->host));
	if (!c64_host_map_valid(a))
		return C64_CACHE_REJECT;
	const uint8_t *p = e->payload + align8((size_t)e->req_count * sizeof(uint32_t));
	if (e->word_count)
		memcpy(a->words, p, (size_t)e->word_count * sizeof(a->words[0]));
	p += align8((size_t)e->word_count * sizeof(a->words[0]));
	if (e->reloc_count) {
		const c64_shm_reloc *pr = (const c64_shm_reloc *)(const void *)p;
		for (uint32_t i = 0; i < e->reloc_count; ++i) {
			uint32_t v = pr[i];
			a->relocs[i] = (c64_reloc){
				.offset = (v & 0x3fffu) << 2,
				.target = ((v >> 14) & 0x3fffu) << 2,
				.kind = (v >> 28) & 3u,
			};
		}
	}
	p += align8((size_t)e->reloc_count * sizeof(c64_shm_reloc));
	if (e->deopt_count) {
		const c64_shm_deopt *pd = (const c64_shm_deopt *)(const void *)p;
		for (uint32_t i = 0; i < e->deopt_count; ++i) {
			a->deopts[i] = (c64_deopt){
				.offset = (uint32_t)pd[i].offset_w << 2,
				.recovery = (uint32_t)pd[i].recovery_w << 2,
				.instruction = pd[i].instruction,
				.element = pd[i].element,
				.access = pd[i].access,
				.size = pd[i].size,
				.reason = (uint32_t)(pd[i].reason_frontier & 0xfu),
				.frontier = (uint32_t)(pd[i].reason_frontier >> 4),
				.resume = pd[i].resume,
				.slow = (uint32_t)pd[i].slow_w << 2,
			};
		}
	}
	p += align8((size_t)e->deopt_count * sizeof(c64_shm_deopt));
	if (e->link_count) {
		const c64_shm_link *pl = (const c64_shm_link *)(const void *)p;
		for (uint32_t i = 0; i < e->link_count; ++i) {
			a->links[i] = (c64_direct_link){
				.target = {pl[i].target},
				.address = (uint32_t)pl[i].address_w << 2,
				.check = (uint32_t)pl[i].check_w << 2,
				.jump = (uint32_t)pl[i].jump_w << 2,
			};
		}
	}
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
	bool has_shm = __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE) == 1;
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
	c64_cache_lookup lk = shm_unpack_entry(e, from_aot, a);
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
	uint64_t page_num = pc >> 12;
	uint32_t page_off = (uint32_t)(pc & (C64_PAGE_SIZE - 1u));
	for (unsigned step = 0; off8 && step < SHM_MAX_CHAIN; ++step) {
		uint64_t off = (uint64_t)off8 << 3;
		if (off < reg->data_offset || off > reg->capacity - sizeof(c64_shm_entry))
			return C64_CACHE_MISS;
		const c64_shm_entry *e = (const c64_shm_entry *)(const void *)(reg->base + off);
		if (!shm_entry_valid(e, off, reg->capacity))
			return C64_CACHE_MISS;
		if (e->pc == pc && e->req_flags == flags && e->abi == abi && e->exact == (uint8_t)exact &&
			memcmp(e->profile.bytes, profile->bytes, 32) == 0) {
			bool matched = false;
			if (e->linear) {
				matched = page_off + (uint32_t)e->req_count * 4u <= C64_PAGE_SIZE &&
						memcmp(page_data + page_off, e->payload,
								(size_t)e->req_count * sizeof(uint32_t)) == 0;
			} else {
				const uint32_t *src = (const uint32_t *)(const void *)e->payload;
				c64_guest_pc cur = {pc};
				uint64_t lr = 0;
				matched = true;
				for (uint32_t j = 0; j < e->req_count; ++j) {
					if ((cur.value >> 12) != page_num ||
						c64_load_le32(page_data + (cur.value & (C64_PAGE_SIZE - 1u))) != src[j]) {
						matched = false;
						break;
					}
					cur = c64_trace_step(cur, src[j], &lr);
				}
			}
			if (matched) {
				a->key.pc.value = pc;
				a->key.abi = abi;
				a->key.exact = exact;
				a->key.profile = *profile;
				memcpy(a->key.source, e->payload, (size_t)e->built_count * sizeof(uint32_t));
				c64_cache_lookup lk = shm_unpack_entry(e, from_aot, a);
				if (lk == C64_CACHE_HIT && from_aot && aot_save_path[0]) {
					c64_block_key rk = a->key;
					rk.count = e->req_count;
					rk.flags = e->req_flags;
					memcpy(rk.source, e->payload, (size_t)e->req_count * sizeof(uint32_t));
					(void)c64_shm_put(&rk, a);
				}
				return lk;
			}
		}
		off8 = from_aot ? e->next_pc_off8
						: __atomic_load_n(&e->next_pc_off8, __ATOMIC_ACQUIRE);
	}
	return C64_CACHE_MISS;
}

c64_cache_lookup c64_shm_lookup_pc(uint64_t pc, uint32_t flags, uint32_t abi, bool exact,
									const c64_digest *profile, const uint8_t *page_data,
									c64_artifact *a) {
	bool has_shm = __atomic_load_n(&shm_state, __ATOMIC_ACQUIRE) == 1;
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
	if (__atomic_load_n(&shm_state, __ATOMIC_ACQUIRE) != 1 || !request || !a ||
		__atomic_load_n(&shm.hdr->full_flag, __ATOMIC_RELAXED) != 0 ||
		!c64_prefix_matches(request, &a->key) || !a->word_count ||
		a->word_count > C64_CODE_WORDS || a->reloc_count > C64_RELOCS ||
		a->deopt_count > C64_DEOPTS || a->link_count > C64_LINKS ||
		a->deferred_edges >= (1u << a->link_count) || a->cold_offset > a->word_count * 4u ||
		!shm_pack_tables_ok(a))
		return false;
	uint64_t h = c64_memo_hash(request);
	unsigned b = (unsigned)(h & (SHM_BUCKETS - 1u));
	uint32_t head = __atomic_load_n(&shm.buckets[b], __ATOMIC_ACQUIRE);
	if (shm_find_in_chain(&shm, head, h, request))
		return true;

	size_t s_src = align8((size_t)request->count * sizeof(uint32_t));
	size_t s_words = align8((size_t)a->word_count * sizeof(a->words[0]));
	size_t s_relocs = align8((size_t)a->reloc_count * sizeof(c64_shm_reloc));
	size_t s_deopts = align8((size_t)a->deopt_count * sizeof(c64_shm_deopt));
	size_t s_links = align8((size_t)a->link_count * sizeof(c64_shm_link));
	size_t total = sizeof(c64_shm_entry) + s_src + s_words + s_relocs + s_deopts + s_links;
	uint64_t off = shm_alloc(&shm, total);
	if (!off)
		return false;

	c64_shm_entry *e = (c64_shm_entry *)(void *)(shm.base + off);
	e->next_off8 = 0;
	e->req_count = request->count;
	e->hash = h;
	e->pc = request->pc.value;
	e->profile = request->profile;
	e->req_flags = request->flags;
	e->abi = request->abi;
	e->built_count = a->key.count;
	e->built_flags = a->key.flags;
	e->word_count = a->word_count;
	e->reloc_count = a->reloc_count;
	e->deopt_count = a->deopt_count;
	e->link_count = a->link_count;
	e->deferred_edges = a->deferred_edges;
	e->cold_offset = a->cold_offset;
	e->exact = (uint8_t)request->exact;
	e->kills_entry_flags = a->kills_entry_flags ? 1u : 0u;
	e->linear = shm_trace_is_linear(request->pc, request->source, request->count) ? 1u : 0u;
	e->pad0 = 0;
	e->next_pc_off8 = 0;
	memcpy(e->host, a->host, sizeof(e->host));
	uint8_t *p = e->payload;
	memcpy(p, request->source, (size_t)request->count * sizeof(uint32_t));
	p += s_src;
	if (a->word_count)
		memcpy(p, a->words, (size_t)a->word_count * sizeof(a->words[0]));
	p += s_words;
	if (a->reloc_count) {
		c64_shm_reloc *pr = (c64_shm_reloc *)(void *)p;
		for (uint32_t i = 0; i < a->reloc_count; ++i)
			pr[i] = (a->relocs[i].offset >> 2) | ((a->relocs[i].target >> 2) << 14) |
					((a->relocs[i].kind & 3u) << 28);
	}
	p += s_relocs;
	if (a->deopt_count) {
		c64_shm_deopt *pd = (c64_shm_deopt *)(void *)p;
		for (uint32_t i = 0; i < a->deopt_count; ++i) {
			c64_deopt d = a->deopts[i];
			pd[i] = (c64_shm_deopt){
				.offset_w = (uint16_t)(d.offset >> 2),
				.recovery_w = (uint16_t)(d.recovery >> 2),
				.slow_w = (uint16_t)(d.slow >> 2),
				.instruction = (uint8_t)d.instruction,
				.element = (uint8_t)d.element,
				.access = (uint8_t)d.access,
				.size = (uint8_t)d.size,
				.reason_frontier = (uint8_t)((d.reason & 0xfu) | ((d.frontier & 0xfu) << 4)),
				.resume = (uint8_t)d.resume,
			};
		}
	}
	p += s_deopts;
	if (a->link_count) {
		c64_shm_link *pl = (c64_shm_link *)(void *)p;
		for (uint32_t i = 0; i < a->link_count; ++i) {
			c64_direct_link l = a->links[i];
			pl[i] = (c64_shm_link){
				.target = l.target.value,
				.address_w = (uint16_t)(l.address >> 2),
				.check_w = (uint16_t)(l.check >> 2),
				.jump_w = (uint16_t)(l.jump >> 2),
				.pad = 0,
			};
		}
	}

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
	/* MAP_SHARED region and fd are inherited directly without CoW faults. */
	pthread_mutex_unlock(&shm_lock);
	shm_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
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
