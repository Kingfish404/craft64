#define _GNU_SOURCE
#include "compile/cache/shm_internal.h"

#if defined(__linux__)
#include "core/base/digest.h"
#include "core/base/format.h"
#include "core/host/linux/host.h"
#include "isa/aarch64/decode/decode.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static_assert(((uint64_t)C64_RVV_MAX_VLENB << 1) < (UINT64_C(1) << 32));

bool c64_shm_fingerprint(uint64_t out[2]) {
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

void c64_shm_init_header(c64_shm_header *hdr, const uint64_t fp[2], uint64_t dstart,
						uint64_t cap, uint64_t init_commit) {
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
}

bool c64_shm_owned_file(const struct stat *st) {
	return S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 0077) &&
			st->st_nlink <= 1;
}

bool c64_shm_bundle_file_ok(const struct stat *st) {
	uid_t uid = geteuid();
	return S_ISREG(st->st_mode) && (st->st_uid == uid || st->st_uid == 0) &&
			!(st->st_mode & 0022) && st->st_nlink <= 1;
}

bool c64_shm_valid_header(const c64_shm_header *h, uint64_t file_size, const uint64_t fp[2]) {
	uint64_t dstart = shm_data_start();
	if (file_size < dstart + SHM_CHUNK_BYTES)
		return false;
	return h->magic == SHM_MAGIC && h->version == SHM_VERSION && h->bucket_count == SHM_BUCKETS &&
			h->fingerprint[0] == fp[0] && h->fingerprint[1] == fp[1] && h->data_offset == dstart &&
			h->capacity == file_size;
}

bool c64_shm_valid_bundle_header(const c64_shm_header *h, uint64_t file_size,
									const uint64_t fp[2]) {
	uint64_t dstart = shm_data_start();
	if (file_size < dstart || file_size > SHM_HARD_MAX_CAP)
		return false;
	return h->magic == SHM_MAGIC && h->version == SHM_VERSION && h->bucket_count == SHM_BUCKETS &&
			h->fingerprint[0] == fp[0] && h->fingerprint[1] == fp[1] && h->data_offset == dstart &&
			h->capacity == file_size && h->alloc_pos >= dstart && h->alloc_pos <= file_size;
}

bool c64_shm_default_bundle_path(char out[static 4096], const uint64_t fp[2]) {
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

bool c64_shm_write_bundle(const shm_region *region, const char *path) {
	uint64_t alloc_pos = __atomic_load_n(&region->hdr->alloc_pos, __ATOMIC_ACQUIRE);
	uint64_t entries = __atomic_load_n(&region->hdr->entries, __ATOMIC_ACQUIRE);
	if (!entries || alloc_pos < region->data_offset || alloc_pos > region->capacity)
		return false;
	uint64_t save_bytes = (alloc_pos + 4095u) & ~UINT64_C(4095);
	if (save_bytes > region->capacity)
		save_bytes = region->capacity;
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
	memcpy(page0, region->base, sizeof(page0));
	c64_shm_header *hdr = (c64_shm_header *)(void *)page0;
	hdr->capacity = save_bytes;
	hdr->committed = save_bytes;
	hdr->alloc_pos = alloc_pos;
	hdr->full_flag = 0;
	bool ok = write_all_fd(fd, page0, sizeof(page0)) &&
			write_all_fd(fd, region->base + sizeof(page0), (size_t)(save_bytes - sizeof(page0)));
	close(fd);
	if (ok && rename(tmp, path) == 0)
		return true;
	(void)unlink(tmp);
	return false;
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

const c64_shm_entry *c64_shm_entry_at(const shm_region *r, uint32_t off8) {
	uint64_t off = (uint64_t)off8 << 3;
	if (off < r->data_offset || off > r->capacity - sizeof(c64_shm_entry))
		return nullptr;
	const c64_shm_entry *e = (const c64_shm_entry *)(const void *)(r->base + off);
	if (!shm_entry_valid(e, off, r->capacity))
		return nullptr;
	return e;
}

bool c64_shm_match(const c64_shm_entry *e, uint64_t hash, const c64_block_key *k) {
	if (e->hash != hash || e->pc != k->pc.value || e->req_count != k->count ||
		e->req_flags != k->flags || e->abi != k->abi || e->exact != (uint8_t)k->exact ||
		memcmp(e->profile.bytes, k->profile.bytes, 32) != 0)
		return false;
	return memcmp(e->payload, k->source, k->count * sizeof(k->source[0])) == 0;
}

bool c64_shm_match_pc(const c64_shm_entry *e, uint64_t pc, uint32_t flags, uint32_t abi,
						bool exact, const c64_digest *profile, const uint8_t *page_data, c64_artifact *a) {
	uint64_t page_num = pc >> 12;
	uint32_t page_off = (uint32_t)(pc & (C64_PAGE_SIZE - 1u));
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
			return true;
		}
	}
	return false;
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

bool c64_shm_packable(const c64_block_key *request, const c64_artifact *a) {
	if (!c64_prefix_matches(request, &a->key) || !a->word_count ||
		a->word_count > C64_CODE_WORDS || a->reloc_count > C64_RELOCS ||
		a->deopt_count > C64_DEOPTS || a->link_count > C64_LINKS ||
		a->deferred_edges >= (1u << a->link_count) || a->cold_offset > a->word_count * 4u ||
		!shm_pack_tables_ok(a))
		return false;
	return true;
}

size_t c64_shm_entry_size(const c64_block_key *request, const c64_artifact *a, c64_shm_sizes *sizes) {
	size_t s_src = align8((size_t)request->count * sizeof(uint32_t));
	size_t s_words = align8((size_t)a->word_count * sizeof(a->words[0]));
	size_t s_relocs = align8((size_t)a->reloc_count * sizeof(c64_shm_reloc));
	size_t s_deopts = align8((size_t)a->deopt_count * sizeof(c64_shm_deopt));
	size_t s_links = align8((size_t)a->link_count * sizeof(c64_shm_link));
	size_t total = sizeof(c64_shm_entry) + s_src + s_words + s_relocs + s_deopts + s_links;
	*sizes = (c64_shm_sizes){s_src, s_words, s_relocs, s_deopts};
	return total;
}

void c64_shm_pack_entry(c64_shm_entry *e, const c64_block_key *request, const c64_artifact *a,
						uint64_t h, const c64_shm_sizes *sizes) {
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
	p += sizes->src;
	if (a->word_count)
		memcpy(p, a->words, (size_t)a->word_count * sizeof(a->words[0]));
	p += sizes->words;
	if (a->reloc_count) {
		c64_shm_reloc *pr = (c64_shm_reloc *)(void *)p;
		for (uint32_t i = 0; i < a->reloc_count; ++i)
			pr[i] = (a->relocs[i].offset >> 2) | ((a->relocs[i].target >> 2) << 14) |
					((a->relocs[i].kind & 3u) << 28);
	}
	p += sizes->relocs;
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
	p += sizes->deopts;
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
}

c64_cache_lookup c64_shm_unpack_entry(const c64_shm_entry *e, c64_artifact *a) {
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
	return C64_CACHE_HIT;
}

#endif
