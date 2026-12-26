#include "core/base/arena.h"
#include "runtime/jit/jit.h"
#include <string.h>

c64_status c64_block_fault_map_mapped(const c64_artifact *a, const c64_executable *rx,
									const uint16_t *off_map, c64_fault_map *out) {
	uint32_t split_off = rx->cold_base && rx->cold_size ? rx->size : 0;
	unsigned n = c64_artifact_fault_count(a);
	c64_fault_table *table = nullptr;
	if ((n || a->key.exact) && rx->slab) {
		table = c64_slab_fault_table(rx->slab, n);
		if (!table)
			return C64_ERR_NOMEM;
	}
	return c64_fault_map_build_mapped(a, (uintptr_t)rx->base, (uintptr_t)rx->cold_base, split_off,
									off_map, table, rx->slab != nullptr, out);
}

c64_status c64_block_fault_map(const c64_artifact *a, const c64_executable *rx, c64_fault_map *out) {
	return c64_block_fault_map_mapped(a, rx, nullptr, out);
}

static c64_status install(c64_engine *e, const c64_frozen *r, const c64_artifact *a, c64_jit_block *block,
							bool locally_compiled, bool check_source) {
	c64_digest expected;
	unsigned mode_mask =
		r->unguarded ? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD)) : C64_MODE_MASK;
	if (r->key.mapping_epoch != e->vm->mapping_epoch ||
		r->key.generation != c64_vm_page_generation(e->vm, r->key.pc.value) ||
		r->key.exact != e->jit->exact || (r->key.flags & mode_mask) != (e->jit->flags & mode_mask) ||
		((!locally_compiled || check_source) &&
		(memcmp(r->key.profile.bytes, e->jit->profile.bytes, 32) ||
		memcmp(r->key.image.bytes, e->jit->image.bytes, 32))) ||
		(check_source &&
		(locally_compiled
				? (a->key.abi != r->key.abi || a->key.exact != r->key.exact ||
				a->key.pc.value != r->key.pc.value || a->key.count != r->key.count ||
				a->key.flags != r->key.flags ||
				memcmp(a->key.source, r->key.source, r->key.count * sizeof(r->key.source[0])) != 0)
				: (c64_block_identity(&r->key, &expected) != C64_OK ||
				memcmp(a->identity.bytes, expected.bytes, 32) != 0))))
		return C64_ERR_FORMAT;
	int16_t page2_delta = 0;
	if (!check_source && r->page2_known) {
		page2_delta = r->page2_delta;
	} else {
		c64_guest_pc pc = r->key.pc;
		uint64_t p0 = pc.value / C64_PAGE_SIZE;
		uint64_t lr = 0;
		for (uint32_t i = 0; i < r->key.count; ++i) {
			uint32_t word = r->key.source[i];
			if (check_source) {
				uint32_t fetched = 0;
				if (c64_vm_fetch(e->vm, pc.value, &fetched, nullptr) != C64_OK || fetched != word)
					return C64_ERR_FORMAT;
			}
			uint64_t pg = pc.value / C64_PAGE_SIZE;
			if (pg != p0) {
				int64_t delta = (int64_t)pg - (int64_t)p0;
				if (delta >= -32767 && delta <= 32767)
					page2_delta = (int16_t)delta;
			}
			pc = c64_trace_step(pc, word, &lr);
		}
	}
	size_t omark = 0;
	uint16_t *off_map = c64_host_scratch_push(((size_t)a->word_count + 1u) * sizeof(*off_map), &omark);
	if (!off_map)
		return C64_ERR_NOMEM;
	bool compressed = false;
	c64_status st = c64_publish_links_mapped(a, e->jit, locally_compiled, &block->rx, off_map, &compressed);
	if (st == C64_OK) {
		st = c64_block_fault_map_mapped(a, &block->rx, compressed ? off_map : nullptr, &block->faults);
		if (st == C64_OK) {
			block->key = c64_block_meta_from_key(&r->key);
			bool kills = a->kills_entry_flags;
			if (!kills && !e->jit->exact && !r->libc_thunk) {
				if (r->kills_flags_known) {
					kills = r->kills_flags;
				} else {
					bool allow_mem = __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_ACQUIRE);
					c64_cfg_node dn = {0};
					c64_jit_discover_ex(r, &dn, allow_mem);
					kills = dn.kills_flags;
				}
			}
			block->kills_flags = kills;
			block->libc_thunk = r->libc_thunk & 0x7fffu;
			block->depends_on_plt_got = r->plt_got_addr != 0;
			block->baseline = a->is_baseline ? 1u : 0u;
			block->key.page2_delta = page2_delta;
		} else
			c64_unpublish(&block->rx);
	}
	if (off_map)
		c64_host_scratch_pop(off_map, omark);
	return st;
}

c64_status c64_install_result(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
								c64_jit_block *block, bool local) {
	return install(e, r, a, block, local, !local);
}
c64_status c64_install_cached(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
								c64_jit_block *block) {
	return install(e, r, a, block, true, true);
}

c64_status c64_jit_install(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
							c64_jit_block *block) {
	return c64_install_result(e, r, a, block, false);
}

/* The compiler hands this executor its output directly. Imported records go
	through the independent replay in c64_jit_install. Both paths validate the
	source generation and resolve relocations before publication. */
c64_status c64_jit_compile_local(c64_engine *e, const c64_frozen *r, c64_artifact *a,
								c64_jit_block *block) {
	c64_guest_pc successors[2];
	uint32_t successor_count = 0;
	c64_status st = c64_jit_lower(r, a, successors, &successor_count, false);
	return st == C64_OK ? c64_install_result(e, r, a, block, true) : st;
}
