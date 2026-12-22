#include "compile/artifact/artifact.h"
#include "compile/target/rv64/target.h"
#include <string.h>

bool c64_relocate_word(uint32_t word, const c64_reloc *r, uint32_t *out) {
	if (!r || !out || ((r->offset | r->target) & 3))
		return false;
	int64_t delta = (int64_t)r->target - r->offset;
	rv_decoded d;
	if (!rv_decode(word, &d) || d.imm || delta < INT32_MIN || delta > INT32_MAX)
		return false;
	uint32_t patched = 0;
	if (r->kind == C64_RELOC_BRANCH && d.opcode == RV_BRANCH)
		patched = rv_b(d.f3, d.rs1, d.rs2, (int)delta);
	if (r->kind == C64_RELOC_JAL && d.opcode == RV_JAL)
		patched = rv_j(d.rd, (int)delta);
	if (!patched)
		return false;
	*out = patched;
	return true;
}

bool c64_host_map_valid(const c64_artifact *a) {
	const c64_block_key *k = &a->key;
	uint32_t resident = 0;
	unsigned slots = 0;
	bool open_unexact = (k->flags & C64_OPEN_BUDGET) && !k->exact;
	for (unsigned g = 0; g < 32; ++g) {
		unsigned r = a->host[g];
		if (!r)
			continue;
		if (!(k->flags & C64_CHAIN) ||
			!(r == 9 || (r >= 15 && r <= 27) || r == 30 || (open_unexact && r == R_T3)))
			return false;
		uint32_t bit = UINT32_C(1) << r;
		if (resident & bit)
			return false;
		resident |= bit;
		++slots;
	}
	return !(k->flags & C64_CHAIN) || (slots >= 12 && slots <= (open_unexact ? 16u : 15u));
}

c64_status c64_artifact_check_layout(const c64_artifact *a) {
	if (!a)
		return C64_ERR_ARGUMENT;
	const c64_block_key *k = &a->key;
	if (k->abi != C64_NATIVE_ABI || k->exact > 1 || !k->count || k->count > C64_BLOCK_INSNS ||
		(k->pc.value & 3) ||
		(k->flags & ~(unsigned)(C64_MODE_MASK | C64_DEAD_TAKEN | C64_DEAD_NEXT | C64_DEAD_SIDE_MASK)) ||
		((k->flags & C64_RVV) && !(k->flags & C64_CHAIN)) ||
		((k->flags & C64_OPEN_BUDGET) && !(k->flags & C64_CHAIN)) ||
		((k->flags & C64_ASYNC_IRQ) &&
		(!(k->flags & C64_CHAIN) || (k->flags & C64_OPEN_BUDGET) || k->exact)) ||
		((k->flags & C64_SINGLE_PIC) && (!(k->flags & C64_ASYNC_IRQ) || k->exact)) ||
		((k->flags & C64_FAST_STORES) && !(k->flags & C64_CHAIN)) ||
		((k->flags & C64_HI_VA) && (!(k->flags & C64_CHAIN) || k->exact)) ||
		((k->flags & C64_FP_FZ) && (!(k->flags & C64_CHAIN) || k->exact)) ||
		((k->flags & (C64_BIASED | C64_GUARD | C64_WIDE_APERTURE | C64_STRICT_ALIGN)) &&
		!(k->flags & C64_DIRECT_VA)) ||
		((k->flags & C64_WIDE_APERTURE) && (k->flags & C64_INDEX_GUARD)) ||
		((k->flags & C64_INDEX_GUARD) && !(k->flags & C64_GUARD)) ||
		((k->flags & C64_DIRECT_VA) && !(k->flags & C64_CHAIN)) || !k->mapping_epoch ||
		!k->generation || !a->word_count || a->word_count > C64_CODE_WORDS ||
		a->reloc_count > C64_RELOCS || a->deopt_count > C64_DEOPTS)
		return C64_ERR_FORMAT;
	if (!c64_host_map_valid(a))
		return C64_ERR_FORMAT;
	if (a->link_count > C64_LINKS || a->deferred_edges >= (1u << a->link_count))
		return C64_ERR_FORMAT;
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_direct_link l = a->links[i];
		if (l.target.value == UINT64_MAX) {
			if (!(k->flags & C64_CHAIN) || !(k->flags & (C64_OPEN_BUDGET | C64_FAST_STORES)) ||
				k->exact || ((l.address | l.check | l.jump) & 3) || l.address != l.jump ||
				l.check < l.address || l.check / 4 >= a->word_count ||
				(a->cold_offset && l.check >= a->cold_offset) ||
				l.address / 4 + 1 >= a->word_count ||
				a->words[l.address / 4] != rv_u(RV_AUIPC, R_T1, 0) ||
				a->words[l.address / 4 + 1] != rv_i(RV_IMM, R_T1, 0, R_T1, 0))
				return C64_ERR_FORMAT;
			continue;
		}
		if (!(k->flags & C64_CHAIN) || ((l.target.value | l.address | l.check | l.jump) & 3) ||
			l.check / 4 >= a->word_count || l.address > l.jump || l.jump >= l.check)
			return C64_ERR_FORMAT;
		if (rv_link_inline_words(a->words, a->word_count, l.address, l.jump)) {
			if (!(k->flags & (C64_OPEN_BUDGET | C64_FAST_STORES)) || k->exact ||
				(a->deferred_edges & (1u << i)) ||
				l.address + 8 >= l.check ||
				a->words[l.address / 4 + 1] != rv_i(RV_LOAD, R_T2, 3, R_T1, 0) ||
				a->words[l.address / 4 + 2] != rv_i(RV_JALR, 0, 0, R_T2, 0))
				return C64_ERR_FORMAT;
			continue;
		}
		if (l.check / 4 + 2 >= a->word_count ||
			(a->words[l.address / 4] != rv_j(0, 0) &&
			a->words[l.address / 4] != rv_j(R_RA, 0)) ||
			a->words[l.check / 4] != rv_u(RV_AUIPC, R_T1, 0))
			return C64_ERR_FORMAT;
		if (l.address == l.jump) {
			if (!(k->flags & (C64_OPEN_BUDGET | C64_FAST_STORES)) ||
				a->words[l.check / 4 + 1] != rv_i(RV_LOAD, R_T2, 3, R_T1, 0) ||
				a->words[l.check / 4 + 2] != rv_i(RV_JALR, 0, 0, R_T2, 0))
				return C64_ERR_FORMAT;
		} else if (a->words[l.check / 4 + 1] != rv_i(RV_IMM, R_T1, 0, R_T1, 0) ||
					a->words[l.check / 4 + 2] != rv_i(RV_LOAD, R_T0, 3, R_T1, 0) ||
					(a->words[l.jump / 4] != rv_i(RV_JALR, R_RA, 0, R_T2, 0) &&
					a->words[l.jump / 4] != rv_i(RV_JALR, 0, 0, R_T2, 0)))
			return C64_ERR_FORMAT;
	}
	uint32_t reloc = 0;
	for (uint32_t i = 0; i < a->word_count; ++i) {
		rv_decoded d;
		if (!rv_decode_isa(a->words[i], k->flags, &d))
			return C64_ERR_FORMAT;
		if (d.opcode != RV_BRANCH && d.opcode != RV_JAL)
			continue;
		if (reloc == a->reloc_count)
			return C64_ERR_FORMAT;
		const c64_reloc *r = &a->relocs[reloc++];
		uint32_t word;
		if (r->offset != 4 * i || r->target >= 4 * a->word_count ||
			!c64_relocate_word(a->words[i], r, &word))
			return C64_ERR_FORMAT;
	}
	return reloc == a->reloc_count && c64_deopts_valid(a) ? C64_OK : C64_ERR_FORMAT;
}

c64_status c64_artifact_validate(const c64_artifact *a) {
	c64_status st = c64_artifact_check_layout(a);
	if (st != C64_OK)
		return st;
	c64_digest id;
	if (c64_block_identity(&a->key, &id) != C64_OK ||
		memcmp(id.bytes, a->identity.bytes, 32) || c64_artifact_digest(a, &id) != C64_OK ||
		memcmp(id.bytes, a->digest.bytes, 32))
		return C64_ERR_FORMAT;
	return C64_OK;
}
