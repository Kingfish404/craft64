#ifndef C64_STORAGE_H
#define C64_STORAGE_H
#include "compiler/compiler.h"
#include <time.h>

enum { C64_AOT_LIMIT = 4096, C64_AOT_BYTES = 64 * 1024 * 1024 };
typedef enum { C64_CACHE_MISS, C64_CACHE_HIT, C64_CACHE_REJECT } c64_cache_lookup;
typedef struct {
	int dir;
	uint64_t budget, used;
	struct timespec stamp;
	uint8_t signing_key[32];
} c64_storage;
void c64_storage_open(c64_storage *s, const c64_run_config *cfg);
bool c64_storage_tag(const c64_storage *s, const char *domain, const c64_digest *key,
					const uint8_t digest[static 32], c64_digest *out);
void c64_storage_close(c64_storage *s);
c64_byte_span c64_storage_read(const c64_storage *s, const c64_digest *id, bool bundle, size_t max,
								ino_t *inode);
size_t c64_storage_read_pack(const c64_storage *s, const c64_digest *id, uint8_t *buf, size_t max);
/* A miss can still supply the normalized key for the matching write-back. */
typedef struct {
	c64_digest id;
	bool known;
} c64_pack_probe;
bool c64_pack_exists(const c64_storage *s, const c64_block_key *key);
void c64_storage_discard_bundle(c64_storage *s, const c64_digest *id, ino_t inode);
void c64_storage_unmap(c64_byte_span span);
bool c64_storage_write(c64_storage *s, const c64_digest *id, bool bundle, c64_byte_span bytes);
bool c64_pack_id(const c64_block_key *key, c64_digest *out);
bool c64_pack_get(c64_storage *s, c64_frozen *r, c64_artifact *a);
c64_cache_lookup c64_pack_get_fast(c64_storage *s, c64_frozen *r, c64_artifact *a,
									c64_pack_probe *probe);
bool c64_pack_put(c64_storage *s, const c64_block_key *request, const c64_artifact *a);
bool c64_pack_put_id(c64_storage *s, const c64_block_key *request, const c64_artifact *a,
					const c64_digest *known_id);
/* A process-wide memory of compiled translations shared by guest threads,
	each of which owns a JIT. Keys and lookups mirror the pack store. */
bool c64_prefix_matches(const c64_block_key *request, const c64_block_key *built);
uint64_t c64_memo_hash(const c64_block_key *k);
bool c64_memo_exists(const c64_block_key *key);
bool c64_memo_get(c64_frozen *r, c64_artifact *a);
void c64_memo_put(const c64_block_key *request, const c64_artifact *a);
void c64_memo_stats(size_t *entries, size_t *bytes);
void c64_memo_prefork(void);
void c64_memo_postfork_parent(void);
void c64_memo_fork_child(void);
/* Cross-process lock-free shared translation cache backed by a single MAP_SHARED
	tmpfs file for immutable ELF and shared-library code. */
bool c64_shm_enable(bool default_on);
bool c64_shm_open_dir(const char *dir, uint64_t max_bytes);
void c64_shm_close(void);
bool c64_shm_active(void);
bool c64_shm_exists(const c64_block_key *key);
c64_cache_lookup c64_shm_lookup(c64_frozen *r, c64_artifact *a);
c64_cache_lookup c64_shm_lookup_pc(uint64_t pc, uint32_t flags, uint32_t abi, bool exact,
									const c64_digest *profile, const uint8_t *page_data,
									c64_artifact *a);
static inline bool c64_shm_get(c64_frozen *r, c64_artifact *a) {
	return c64_shm_lookup(r, a) == C64_CACHE_HIT;
}
bool c64_shm_put(const c64_block_key *request, const c64_artifact *a);
void c64_shm_prefork(void);
void c64_shm_postfork_parent(void);
void c64_shm_fork_child(void);
/* Bind an already decoded and validated artifact to this request. */
bool c64_rebind_artifact(c64_frozen *r, c64_artifact *a);

typedef struct {
	c64_byte_span file;
	uint32_t count;
	bool heap, borrowed;
	ino_t inode;
	/* Private to this executor, even when the bytes belong to the loader. */
	uint64_t rejected[(C64_AOT_LIMIT + 63) / 64];
} c64_bundle;
typedef struct {
	uint64_t pc;
	uint8_t *data;
	size_t size;
} c64_record;
bool c64_bundle_open(c64_bundle *b, c64_storage *s, const c64_digest *plan);
bool c64_bundle_build(c64_bundle *b, c64_storage *s, const c64_digest *plan, c64_record *records,
						unsigned count);
void c64_bundle_close(c64_bundle *b);
c64_byte_span c64_bundle_find(const c64_bundle *b, uint64_t pc);
c64_cache_lookup c64_bundle_get(c64_bundle *b, c64_storage *s, c64_frozen *r, c64_artifact *a);
typedef struct c64_backend {
	/* Without a pool, demand compilation runs synchronously. A forked AOT
		executor can still use a single external compiler via demand_worker. */
	c64_pool *pool;
	c64_worker demand_worker;
	char *demand_worker_path;
	c64_storage disk;
	c64_bundle bundle;
	bool process;
} c64_backend;
c64_status c64_aot_prepare(c64_engine *e, const c64_run_config *run, const uint64_t *roots, size_t count);
#endif
