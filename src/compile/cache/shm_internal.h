#ifndef C64_SHM_INTERNAL_H
#define C64_SHM_INTERNAL_H

#include "compile/cache/storage.h"

#if defined(__linux__)
#include "core/base/endian.h"
#include <sys/stat.h>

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

static inline size_t align8(size_t n) {
	return (n + 7u) & ~(size_t)7u;
}

static inline uint64_t shm_data_start(void) {
	uint64_t end = (uint64_t)SHM_BUCKET_OFFSET +
					((uint64_t)SHM_BUCKETS + (uint64_t)SHM_PC_BUCKETS) * sizeof(uint32_t);
	return (end + 4095u) & ~UINT64_C(4095);
}

static inline uint64_t shm_pc_hash(uint64_t pc, uint32_t flags, uint32_t abi, bool exact,
									const c64_digest *profile) {
	uint64_t x = pc ^ ((uint64_t)flags << 32) ^ ((uint64_t)abi << 1) ^ (exact ? 1u : 0u) ^
				c64_load_le64(profile->bytes);
	x ^= x >> 30;
	x *= UINT64_C(0xbf58476d1ce4e5b9);
	x ^= x >> 27;
	x *= UINT64_C(0x94d049bb133111eb);
	return x ^ (x >> 31);
}

/* Aligned payload strides used while packing, never stored in the mapping. */
typedef struct {
	size_t src, words, relocs, deopts;
} c64_shm_sizes;

bool c64_shm_fingerprint(uint64_t out[2]);
void c64_shm_init_header(c64_shm_header *hdr, const uint64_t fp[2], uint64_t dstart,
						uint64_t cap, uint64_t init_commit);

bool c64_shm_owned_file(const struct stat *st);
bool c64_shm_bundle_file_ok(const struct stat *st);
bool c64_shm_valid_header(const c64_shm_header *h, uint64_t file_size, const uint64_t fp[2]);
bool c64_shm_valid_bundle_header(const c64_shm_header *h, uint64_t file_size,
									const uint64_t fp[2]);

bool c64_shm_default_bundle_path(char out[static 4096], const uint64_t fp[2]);
bool c64_shm_write_bundle(const shm_region *region, const char *path);

const c64_shm_entry *c64_shm_entry_at(const shm_region *r, uint32_t off8);
bool c64_shm_match(const c64_shm_entry *e, uint64_t hash, const c64_block_key *k);
bool c64_shm_match_pc(const c64_shm_entry *e, uint64_t pc, uint32_t flags, uint32_t abi,
						bool exact, const c64_digest *profile, const uint8_t *page_data, c64_artifact *a);

bool c64_shm_packable(const c64_block_key *request, const c64_artifact *a);
size_t c64_shm_entry_size(const c64_block_key *request, const c64_artifact *a, c64_shm_sizes *sizes);
void c64_shm_pack_entry(c64_shm_entry *e, const c64_block_key *request, const c64_artifact *a,
						uint64_t h, const c64_shm_sizes *sizes);
c64_cache_lookup c64_shm_unpack_entry(const c64_shm_entry *e, c64_artifact *a);
#endif

#endif
