#include "compile/artifact/artifact.h"
#include "compile/target/rv64/target.h"
#include "core/vm/layout.h"
#include <string.h>
#include <stdlib.h>

/* Cold returns materialize a bounded exit token in a0 before a local jump.
	Decode its value independently of the compiler's immediate selection. */
static bool returns_token(const c64_artifact *a, uint32_t offset, uint64_t token) {
	rv_model m = {0};
	bool skip_t3 = (a->key.flags & C64_CHAIN) &&
					(a->key.flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) && !a->key.exact;
	for (uint32_t i = offset / 4; i < a->word_count && i < offset / 4 + 4; ++i) {
		rv_decoded d;
		if (!rv_decode_isa(a->words[i], a->key.flags, &d))
			return false;
		if ((a->key.flags & C64_CHAIN) &&
			((d.opcode == RV_IMM && d.rd == R_T3 && d.rs1 == R_T3) ||
			(skip_t3 && i > offset / 4 && d.rd != R_A0)))
			return m.x[R_A0] == token;
		if (d.opcode == RV_JAL)
			return !d.rd && m.x[R_A0] == token;
		if (d.rd != R_A0 ||
			(d.opcode != RV_LUI &&
			((d.opcode != RV_IMM && d.opcode != RV_IMMW) || d.f3 || (d.rs1 && d.rs1 != R_A0))) ||
			!rv_model_step(&m, a->words[i]))
			return false;
	}
	return false;
}
static bool control_point(const c64_artifact *a, uint32_t cursor, uint32_t origin, bool budget) {
	if (cursor >= a->deopt_count)
		return false;
	c64_deopt p = a->deopts[cursor];
	if (p.reason != (budget ? C64_DEOPT_BUDGET : C64_DEOPT_CONTROL) ||
		p.frontier != (budget ? C64_BEFORE_INSTRUCTION : C64_AFTER_INSTRUCTION) ||
		p.resume != C64_RESUME_DISPATCH || p.instruction != origin || p.access || p.size || p.element)
		return false;
	if (budget)
		return p.recovery == p.offset + 4 && a->words[p.offset / 4] == rv_b(1, R_LIMIT, R_T0, 0) &&
				returns_token(a, p.recovery, C64_EXIT_LIMIT | (uint64_t)origin << 8);
	if (a->key.flags & C64_CHAIN)
		return p.offset == p.recovery;
	return p.offset == p.recovery && a->words[p.offset / 4] == rv_i(RV_LOAD, R_RA, 3, R_SP, 0);
}

bool c64_deopts_valid(const c64_artifact *a) {
	c64_guest_profile profile = c64_profile_default();
	uint32_t cursor = 0, faults = 0;
	for (uint32_t i = 0; i < a->deopt_count; ++i) {
		c64_deopt d = a->deopts[i];
		if (((d.offset | d.recovery) & 3) || d.offset >= 4 * a->word_count ||
			d.recovery >= 4 * a->word_count || (i && d.offset <= a->deopts[i - 1].offset))
			return false;
	}
	c64_guest_pc visited[C64_BLOCK_INSNS];
	c64_guest_pc cur_pc = a->key.pc;
	uint64_t lr = 0;
	uint64_t p0 = a->key.pc.value / C64_PAGE_SIZE, p2 = p0;
	for (uint32_t i = 0; i < a->key.count; ++i) {
		if (i && !(a->key.flags & C64_CHAIN) && !control_point(a, cursor++, i, true))
			return false;
		c64_decoded source;
		c64_guest_pc pc = cur_pc;
		visited[i] = pc;
		uint64_t p1 = pc.value / C64_PAGE_SIZE;
		if (p1 != p0) {
			int64_t delta = (int64_t)p1 - (int64_t)p0;
			bool ok_delta = lr ? (delta >= -32767 && delta <= 32767) : (delta == 1 || delta == -1);
			if (a->key.exact || !(a->key.flags & C64_CHAIN) || !ok_delta || (p2 != p0 && p1 != p2))
				return false;
			p2 = p1;
		}
		c64_helper h;
		if (c64_helper_classify(a->key.source[i], &h)) {
			c64_helper nh;
			unsigned pg;
			uint16_t pmask;
			if (rv_sve_as_neon(&h, &nh, &pg, &pmask) &&
				(a->key.flags & (C64_CHAIN | C64_DIRECT_VA | C64_GUARD)) ==
					(C64_CHAIN | C64_DIRECT_VA | C64_GUARD))
				h = nh;
			if (rv_atomic_form(&h, a->key.flags)) {
				if (h.id != C64_H_DMB && h.id != C64_H_DSB && h.id != C64_H_ISB &&
					h.id != C64_H_CLREX && h.id != C64_H_READ_TLS && h.id != C64_H_WRITE_TLS &&
					h.id != C64_H_READ_TPIDRRO &&
					h.id != C64_H_READ_NZCV && h.id != C64_H_WRITE_NZCV &&
					h.id != C64_H_READ_DCZID && h.id != C64_H_READ_CNTVCT &&
					h.id != C64_H_HINT && !rv_crypto_form(h.id) &&
					h.id != C64_H_PRFUM && h.id != C64_H_PRFM_REG &&
					h.id != C64_H_ADC && h.id != C64_H_ADCS &&
					h.id != C64_H_SBC && h.id != C64_H_SBCS &&
					!( (h.id == C64_H_LDR_LITERAL || h.id == C64_H_VLDR_LITERAL) && !a->key.exact &&
					(pc.value + h.offset) >= c64_aperture_from_flags(a->key.flags))) {
					bool is_cache = h.id == C64_H_CVAU || h.id == C64_H_CVAC ||
									h.id == C64_H_CIVAC || h.id == C64_H_IVAU;
					bool is_zva = h.id == C64_H_ZVA;
					bool is_load = is_cache || h.id == C64_H_LDAR || h.id == C64_H_LDAPR ||
									h.id == C64_H_LDAPUR || h.id == C64_H_LDXR ||
									h.id == C64_H_LDAXR || h.id == C64_H_LDR_LITERAL ||
									h.id == C64_H_VLDR_LITERAL;
					bool subword_lse = (h.id == C64_H_LDADD || h.id == C64_H_LDCLR ||
										h.id == C64_H_LDEOR || h.id == C64_H_LDSET ||
										h.id == C64_H_SWP || h.id == C64_H_CAS) &&
										h.size < 4;
					bool vldr16 = h.id == C64_H_VLDR_LITERAL && h.size == 16;
					unsigned n = (h.id == C64_H_CAS || h.id == C64_H_STXR || h.id == C64_H_STLXR ||
									subword_lse || vldr16)
									? 2u
									: 1u;
					unsigned acc = is_load ? C64_ACCESS_READ : C64_ACCESS_WRITE;
					unsigned expect_op = is_load ? RV_LOAD
										: is_zva || ((h.id == C64_H_STLR || h.id == C64_H_STLUR) && h.size < 4)
											? RV_STORE
											: RV_AMO;
					unsigned d_size = is_cache ? 1u : (vldr16 || is_zva) ? 8u : h.size;
					unsigned expect_size = is_cache ? 1u
						: ((h.id == C64_H_STXR || h.id == C64_H_STLXR) && h.size < 4) || subword_lse
							? 4u
							: d_size;
					for (unsigned k = 0; k < n; ++k, ++cursor, ++faults) {
						if (cursor >= a->deopt_count)
							return false;
						c64_deopt d = a->deopts[cursor];
						rv_decoded access;
						if (d.reason != C64_DEOPT_MEMORY || d.resume != C64_RESUME_GUEST_FAULT ||
							d.frontier != C64_BEFORE_INSTRUCTION || d.instruction != i || d.element != 0 ||
							d.size != d_size || d.access != acc || (d.slow & 3) || d.slow <= d.offset ||
							d.recovery != d.slow || !rv_decode(a->words[d.offset / 4], &access) ||
							(access.opcode != expect_op &&
							!(h.id == C64_H_VLDR_LITERAL && !vldr16 && access.opcode == RV_FLOAD)) ||
							(1u << (access.f3 & 3)) != expect_size)
							return false;
					}
				}
				cur_pc.value += 4;
				continue;
			}
			rv_helper_kind kind = rv_helper_lowering(&h, a->key.flags);
			if (kind != RV_HL_UNSUPPORTED && kind != RV_HL_ATOMIC_SYS) {
				bool has_vec_deopt = (a->key.flags & C64_DIRECT_VA) &&
									((a->key.flags & C64_GUARD) || !a->key.exact);
				if (h.count && has_vec_deopt) {
					bool is_ldst = h.id == C64_H_LDST2 || h.id == C64_H_LDST3 || h.id == C64_H_LDST4;
					if (a->is_baseline) {
						while (cursor < a->deopt_count && a->deopts[cursor].instruction == i) {
							c64_deopt d = a->deopts[cursor++];
							if (d.reason != C64_DEOPT_MEMORY || d.resume != C64_RESUME_GUEST_FAULT ||
								(d.slow & 3) || d.slow <= d.offset || d.recovery != d.slow)
								return false;
							++faults;
						}
					} else if (!(a->key.flags & C64_RVV) && (is_ldst || h.size == 16)) {
						if (!is_ldst && h.load && h.count <= 2) {
							unsigned n = (unsigned)h.count * 2u;
							for (unsigned k = 0; k < n; ++k, ++cursor, ++faults) {
								if (cursor >= a->deopt_count)
									return false;
								c64_deopt d = a->deopts[cursor];
								rv_decoded access;
								if (d.reason != C64_DEOPT_MEMORY ||
									d.resume != C64_RESUME_GUEST_FAULT ||
									d.frontier != C64_BEFORE_INSTRUCTION ||
									d.instruction != i || d.element != 0 ||
									d.size != 8u || d.access != C64_ACCESS_READ ||
									(d.slow & 3) || d.slow <= d.offset ||
									d.recovery != d.slow ||
									!rv_decode(a->words[d.offset / 4], &access) ||
									access.opcode != RV_LOAD || access.f3 != 3u)
									return false;
							}
						}
					} else {
						unsigned n = is_ldst ? 1u : (unsigned)h.count;
						unsigned expect_size = is_ldst ? (unsigned)h.size * h.count : (unsigned)h.size;
						for (unsigned k = 0; k < n; ++k, ++cursor, ++faults) {
							if (cursor >= a->deopt_count)
								return false;
							c64_deopt d = a->deopts[cursor];
							if (d.reason != C64_DEOPT_MEMORY || d.resume != C64_RESUME_GUEST_FAULT ||
								d.frontier != (k ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION) ||
								d.instruction != i || d.element != k || d.size != expect_size ||
								d.access != (h.load ? C64_ACCESS_READ : C64_ACCESS_WRITE) ||
								(d.slow & 3) || d.slow <= d.offset || d.recovery != d.slow)
								return false;
						}
					}
				}
				cur_pc.value += 4;
				continue;
			}
		}
		if (c64_trace_decode(pc, a->key.source[i], &profile, &source) != C64_DECODED)
			return false;
		unsigned effects = source.info->effects;
		bool side_cond =
			(a->key.flags & C64_CHAIN) && (a->key.flags & (C64_OPEN_BUDGET | C64_FAST_STORES)) &&
			(source.info->form == C64_FORM_CB19 || source.info->form == C64_FORM_TB14 ||
			source.info->form == C64_FORM_COND19);
		if (side_cond) {
			uint64_t tgt = c64_pc_target(&source).value;
			for (uint32_t j = 0; j <= i; ++j)
				if (visited[j].value == tgt) {
					side_cond = false;
					break;
				}
		}
		bool inline_call = (a->key.flags & C64_CHAIN) && !a->key.exact &&
							source.info->opcode == C64_OP_BL && !lr;
		bool inline_ret = (a->key.flags & C64_CHAIN) && !a->key.exact &&
							source.info->opcode == C64_OP_RET && a->key.source[i] == 0xd65f03c0u &&
							lr != 0;
		if ((effects & (C64_EFFECT_FLOW | C64_EFFECT_WRITE)) && i + 1 != a->key.count &&
			!((a->key.flags & C64_CHAIN) &&
				(source.info->opcode == C64_OP_B || side_cond || inline_call || inline_ret ||
				(effects & C64_EFFECT_WRITE))))
			return false;
		cur_pc = c64_trace_step(pc, a->key.source[i], &lr);
		if (!(effects & (C64_EFFECT_READ | C64_EFFECT_WRITE)))
			continue;
		bool store = (effects & C64_EFFECT_WRITE) != 0;
		bool signed_source =
			source.info->opcode == C64_OP_LDR_SIGNED || source.info->opcode == C64_OP_LDPSW;
		unsigned count = source.info->form == C64_FORM_PAIR ? 2u : 1u;
		for (unsigned element = 0; element < count; ++element) {
			/* Non-exact blocks may forward a redundant scalar load from a
				dominating in-block load/store, omitting its memory deopt point. */
			if (!store && !a->key.exact &&
				(cursor >= a->deopt_count || a->deopts[cursor].reason != C64_DEOPT_MEMORY ||
				a->deopts[cursor].instruction != i || a->deopts[cursor].element != element))
				continue;
			if (cursor >= a->deopt_count)
				return false;
			c64_deopt d = a->deopts[cursor++];
			rv_decoded access;
			if (a->is_baseline) {
				if (d.reason != C64_DEOPT_MEMORY || d.resume != C64_RESUME_GUEST_FAULT ||
					d.frontier != (element ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION) ||
					d.instruction != i || d.element != element ||
					d.size != source.access_bytes ||
					d.access != (store ? C64_ACCESS_WRITE : C64_ACCESS_READ) ||
					(d.slow & 3) || d.slow <= d.offset || d.recovery != d.slow ||
					!rv_decode(a->words[d.offset / 4], &access) ||
					access.opcode != (store ? RV_STORE : RV_LOAD))
					return false;
				++faults;
				continue;
			}
			bool direct = (a->key.flags & C64_DIRECT_VA) != 0;
			unsigned base = direct && !(a->key.flags & C64_BIASED) ? R_A1 : R_A4;
			if (d.reason != C64_DEOPT_MEMORY || d.resume != C64_RESUME_GUEST_FAULT ||
				d.frontier != (element ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION) ||
				d.offset >= d.recovery || d.instruction != i || d.element != element ||
				d.size != source.access_bytes ||
				d.access != (store ? C64_ACCESS_WRITE : C64_ACCESS_READ) ||
				!rv_decode(a->words[d.offset / 4], &access) ||
				access.opcode != (store ? RV_STORE : RV_LOAD) ||
				((!direct || (a->key.flags & C64_BIASED)) && access.rs1 != base) ||
				(!direct && access.imm != (int)offsetof(c64_page, data)) ||
				(d.slow & 3) || d.slow <= d.offset ||
				d.slow >= d.recovery ||
				(store ? (!direct && access.rs2 != R_A2)
						: (!access.rd || (!(a->key.flags & C64_CHAIN) && access.rd != R_A0))) ||
				(1u << (access.f3 & 3)) != d.size ||
				(!store && d.size < 8 && access.f3 < 4 && !signed_source &&
				!(d.size == 4 && access.f3 == 2 && (a->key.flags & C64_CHAIN))) ||
				!returns_token(a, d.recovery,
								C64_EXIT_FAULT | (uint64_t)i << 8 | (uint64_t)faults << 16))
				return false;
			++faults;
		}
	}
	if (a->is_baseline)
		return cursor == a->deopt_count;
	return control_point(a, cursor, a->key.count - 1, false) && cursor + 1 == a->deopt_count;
}

void c64_fault_map_destroy(c64_fault_map *map) {
	if (!map->shared)
		free(map->table);
	*map = (c64_fault_map){0};
}
static uintptr_t map_fault_pc(uintptr_t base, uintptr_t cold_base, uint32_t split_off,
								const uint16_t *off_map, uint32_t off) {
	uint32_t moff = off_map ? (uint32_t)off_map[off / 4u] : off;
	return split_off && moff >= split_off ? cold_base + (moff - split_off) : base + moff;
}
unsigned c64_artifact_fault_count(const c64_artifact *a) {
	if (!a || a->deopt_count > C64_DEOPTS)
		return 0;
	unsigned n = 0;
	for (uint32_t i = 0; i < a->deopt_count; ++i)
		n += a->deopts[i].reason == C64_DEOPT_MEMORY;
	return n;
}

c64_status c64_fault_map_build_mapped(const c64_artifact *a, uintptr_t base, uintptr_t cold_base,
									uint32_t split_off, const uint16_t *off_map,
									c64_fault_table *table, bool shared, c64_fault_map *out) {
	if (!out || !a)
		return C64_ERR_ARGUMENT;
	*out = (c64_fault_map){0};
	if (a->word_count > C64_CODE_WORDS || a->deopt_count > C64_DEOPTS ||
		a->key.count > C64_BLOCK_INSNS || base > UINTPTR_MAX - 4 * a->word_count)
		return C64_ERR_FORMAT;
	unsigned n = c64_artifact_fault_count(a);
	if (n > C64_FAULTS)
		return C64_ERR_FORMAT;
	bool need_table = n > 0 || a->key.exact != 0;
	uintptr_t origin = (cold_base && cold_base < base) ? cold_base : base;
	if (need_table) {
		out->shared = table ? shared : false;
		out->table = table ? table : malloc(sizeof(*out->table) + (size_t)n * sizeof(c64_fault_state));
		if (!out->table)
			return C64_ERR_NOMEM;
		out->table->base = origin;
		memcpy(out->table->host, a->host, sizeof(out->table->host));
	}
	uint32_t pc_idx = 0;
	c64_guest_pc cur_pc = a->key.pc;
	uint64_t cur_lr = 0;
	for (uint32_t i = 0; i < a->deopt_count; ++i) {
		c64_deopt d = a->deopts[i];
		if (d.reason != C64_DEOPT_MEMORY)
			continue;
		if (out->count == C64_FAULTS || d.instruction >= a->key.count ||
			d.offset >= 4 * a->word_count || d.recovery >= 4 * a->word_count ||
			d.element > UINT8_MAX || d.access > UINT8_MAX || d.size > UINT8_MAX) {
			c64_fault_map_destroy(out);
			return C64_ERR_FORMAT;
		}
		if (d.instruction < pc_idx) {
			pc_idx = 0;
			cur_pc = a->key.pc;
			cur_lr = 0;
		}
		while (pc_idx < d.instruction) {
			cur_pc = c64_trace_step(cur_pc, a->key.source[pc_idx], &cur_lr);
			++pc_idx;
		}
		uintptr_t hpc = map_fault_pc(base, cold_base, split_off, off_map, d.offset);
		uintptr_t rpc = map_fault_pc(base, cold_base, split_off, off_map, d.recovery);
		uintptr_t spc = map_fault_pc(base, cold_base, split_off, off_map, d.slow);
		if (hpc < origin || rpc < origin || spc < origin ||
			hpc - origin > UINT32_MAX || rpc - origin > UINT32_MAX || spc - origin > UINT32_MAX) {
			c64_fault_map_destroy(out);
			return C64_ERR_FORMAT;
		}
		out->table->points[out->count++] = (c64_fault_state){
			.host_off = (uint32_t)(hpc - origin),
			.recovery_off = (uint32_t)(rpc - origin),
			.slow_off = (uint32_t)(spc - origin),
			.encoding = a->key.source[d.instruction],
			.guest_pc = cur_pc,
			.instruction = (uint16_t)d.instruction,
			.element = (uint8_t)d.element,
			.access = (uint8_t)d.access,
			.size = (uint8_t)d.size};
	}
	return C64_OK;
}

c64_status c64_fault_map_build_into(const c64_artifact *a, uintptr_t base, uintptr_t cold_base,
									uint32_t split_off, c64_fault_table *table, bool shared,
									c64_fault_map *out) {
	return c64_fault_map_build_mapped(a, base, cold_base, split_off, nullptr, table, shared, out);
}

c64_status c64_fault_map_build(const c64_artifact *a, uintptr_t base, c64_fault_map *out) {
	return c64_fault_map_build_into(a, base, 0, 0, nullptr, false, out);
}

const c64_fault_state *c64_fault_find(const c64_fault_map *map, uintptr_t pc) {
	if (!map || !map->count || !map->table || pc < map->table->base)
		return nullptr;
	uintptr_t diff = pc - map->table->base;
	if (diff > UINT32_MAX)
		return nullptr;
	uint32_t off = (uint32_t)diff;
	const c64_fault_state *pts = map->table->points;
	uint32_t lo = 0, hi = map->count;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (pts[mid].host_off < off)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < map->count && pts[lo].host_off == off ? &pts[lo] : nullptr;
}
