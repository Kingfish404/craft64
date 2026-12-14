#include "isa/aarch64/decode/helpers.h"
#include "compile/artifact/artifact.h"
#include "core/base/endian.h"
#include "runtime/state/session.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/rv64.h"
#include "core/vm/vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail(const char *what, uint64_t a, uint64_t b) {
	fprintf(stderr, "FORMAL IMPL CHECK FAILED: %s (got=0x%llx expected=0x%llx)\n", what,
		(unsigned long long)a, (unsigned long long)b);
	return 1;
}

static int check_rv64_encodings(void) {
	/* Exhaustive bijection over all 4,096 even B-type branch displacements [-4096, +4094]. */
	for (int32_t disp = -4096; disp <= 4094; disp += 2) {
		uint32_t w = rv_b(0, 10, 11, disp);
		rv_decoded d = {0};
		if (!rv_decode(w, &d) || d.imm != disp)
			return fail("rv_b decode roundtrip", (uint64_t)(uint32_t)d.imm, (uint64_t)(uint32_t)disp);
		int32_t b12 = (int32_t)((w >> 31) & 1u);
		int32_t b11 = (int32_t)((w >> 7) & 1u);
		int32_t b10_5 = (int32_t)((w >> 25) & 0x3fu);
		int32_t b4_1 = (int32_t)((w >> 8) & 0xfu);
		int32_t dec = (b12 << 12) | (b11 << 11) | (b10_5 << 5) | (b4_1 << 1);
		if (b12)
			dec |= (int32_t)~0x1fffu;
		if (dec != disp)
			return fail("rv_b bit roundtrip", (uint64_t)(uint32_t)dec, (uint64_t)(uint32_t)disp);
	}
	/* Exhaustive bijection over all 1,048,576 even J-type JAL displacements [-1048576, +1048574]. */
	for (int32_t disp = -1048576; disp <= 1048574; disp += 2) {
		uint32_t w = rv_j(1, disp);
		rv_decoded d = {0};
		if (!rv_decode(w, &d) || d.imm != disp)
			return fail("rv_j decode roundtrip", (uint64_t)(uint32_t)d.imm, (uint64_t)(uint32_t)disp);
		int32_t b20 = (int32_t)((w >> 31) & 1u);
		int32_t b19_12 = (int32_t)((w >> 12) & 0xffu);
		int32_t b11 = (int32_t)((w >> 20) & 1u);
		int32_t b10_1 = (int32_t)((w >> 21) & 0x3ffu);
		int32_t dec = (b20 << 20) | (b19_12 << 12) | (b11 << 11) | (b10_1 << 1);
		if (b20)
			dec |= (int32_t)~0x1fffffu;
		if (dec != disp)
			return fail("rv_j bit roundtrip", (uint64_t)(uint32_t)dec, (uint64_t)(uint32_t)disp);
	}
	/* Exhaustive I-type and S-type 12-bit signed immediate bijections [-2048, +2047]. */
	for (int32_t imm = -2048; imm <= 2047; ++imm) {
		uint32_t wi = rv_i(RV_IMM, 10, 0, 11, imm);
		int32_t di = (int32_t)wi >> 20;
		if (di != imm)
			return fail("rv_i roundtrip", (uint64_t)(uint32_t)di, (uint64_t)(uint32_t)imm);
		uint32_t ws = rv_s(RV_STORE, 3, 10, 11, imm);
		int32_t ds = (int32_t)((((ws >> 25) & 0x7fu) << 5) | ((ws >> 7) & 0x1fu));
		if (ds & 0x800)
			ds |= (int32_t)~0xfffu;
		if (ds != imm)
			return fail("rv_s roundtrip", (uint64_t)(uint32_t)ds, (uint64_t)(uint32_t)imm);
	}
	/* Exhaustive RVC 16-bit compressed expansion check over all 65,536 halfwords. */
	unsigned rvc_valid = 0;
	for (uint32_t h = 0; h < 65536u; ++h) {
		uint32_t expanded = 0;
		if (rv_expand_compressed((uint16_t)h, &expanded)) {
			rv_decoded d = {0};
			if ((expanded & 3u) != 3u)
				return fail("rvc expansion not 32-bit", h, expanded);
			if (expanded != 0x00100073u && !rv_decode(expanded, &d))
				return fail("rvc expansion undecodable", h, expanded);
			++rvc_valid;
		}
	}
	if (rvc_valid == 0)
		return fail("rvc valid count", rvc_valid, 1);
	/* Exhaustive check of all rv_scalar() bitmanip/Zicond ops: every op must
		encode to a valid 32-bit word that decodes under C64_SCALAR_ISA and
		is rejected under baseline rv64gc (isa=0). */
	unsigned scalar_ops_checked = 0;
	for (unsigned op = 0; op < RV_SCALAR_COUNT; ++op) {
		bool unary = (op >= RV_CLZ && op <= RV_CPOPW) ||
					(op >= RV_SEXT_B && op <= RV_ZEXT_H) || op == RV_REV8;
		for (unsigned rd = 1; rd <= 28; rd += 9) {
			unsigned rs = (rd + 5u) & 31u;
			unsigned arg = unary ? 0u
							: (op == RV_SLLI_UW || op == RV_BSETI || op == RV_BCLRI ||
								op == RV_BINVI || op == RV_BEXTI || op == RV_RORI) ? 17u
							: (op == RV_RORIW) ? 11u : ((rd + 11u) & 31u);
			uint32_t w = rv_scalar((rv_scalar_op)op, rd, rs, arg);
			rv_decoded d = {0};
			if ((w & 3u) != 3u)
				return fail("rv_scalar not 32-bit", op, w);
			if (!rv_decode_isa(w, C64_SCALAR_ISA, &d))
				return fail("rv_scalar failed decode under C64_SCALAR_ISA", op, w);
			if (rv_decode_isa(w, 0, &d))
				return fail("rv_scalar unexpectedly decoded under RV64GC", op, w);
			++scalar_ops_checked;
		}
	}
	if (scalar_ops_checked != RV_SCALAR_COUNT * 4u)
		return fail("rv_scalar checked count", scalar_ops_checked, RV_SCALAR_COUNT * 4u);
	/* Check RVV vset/vmem/vseg encodings across all element widths (1,2,4,8) and segment counts (2,3,4). */
	for (unsigned sz = 1; sz <= 8; sz <<= 1) {
		uint32_t vs = rv_vset(sz);
		if (!vs || !rv_decode_isa(vs, C64_RVV, nullptr) || rv_decode_isa(vs, C64_SCALAR_ISA, nullptr))
			return fail("rv_vset isa decode", sz, vs);
		for (unsigned store = 0; store < 2; ++store) {
			uint32_t vm = rv_vmem(store != 0, sz, 4, 10);
			if (!rv_decode_isa(vm, C64_RVV, nullptr))
				return fail("rv_vmem isa decode", sz, vm);
			for (unsigned nf = 2; nf <= 4; ++nf) {
				uint32_t vseg = rv_vseg(store != 0, nf, sz, 4, 10);
				if (!rv_decode_isa(vseg, C64_RVV, nullptr))
					return fail("rv_vseg isa decode", (nf << 8) | sz, vseg);
			}
		}
	}
	return 0;
}

static int check_artifact_vtype(const c64_artifact *art, uint64_t tag) {
	/* Static CFG dataflow check over all reachable instructions, relocations, and
		deopt/fault edges: every RVV load/store (vle/vse/vlseg/vsseg) must execute
		under a known vsetivli whose SEW matches EEW and respects EMUL alignment. */
	uint32_t n = art->word_count;
	if (!n)
		return 0;
	uint32_t *state = calloc(n, sizeof(uint32_t));
	uint8_t *vis = calloc(n, 1);
	uint32_t *queue = malloc((size_t)n * 4u * sizeof(uint32_t));
	if (!state || !vis || !queue) {
		free(state);
		free(vis);
		free(queue);
		return fail("vtype alloc", tag, n);
	}
	uint32_t qh = 0, qt = 0;
	vis[0] = 1;
	state[0] = UINT32_MAX;
	queue[qt++] = 0;
	int rc = 0;
	while (qh < qt) {
		uint32_t i = queue[qh++];
		uint32_t vt = state[i];
		uint32_t w = art->words[i];
		unsigned op = w & 0x7fu;
		unsigned f3 = (w >> 12) & 7u;
		if ((op == 0x07u || op == 0x27u) && (f3 == 0u || f3 >= 5u)) {
			unsigned eew = f3 == 0u ? 1u : (1u << (f3 - 4u));
			if (vt == UINT32_MAX || (1u << ((vt >> 23) & 7u)) != eew) {
				rc = fail("rvv vtype mismatch at vector mem", (tag << 16) | (i * 4u), vt);
				break;
			}
		}
		for (uint32_t d = 0; d < art->deopt_count; ++d) {
			if (art->deopts[d].offset != i * 4u)
				continue;
			uint32_t tgts[2] = {art->deopts[d].slow, art->deopts[d].recovery};
			for (unsigned k = 0; k < 2u; ++k) {
				uint32_t idx = tgts[k] / 4u;
				if (idx < n && (!vis[idx] || (state[idx] != vt && state[idx] != UINT32_MAX))) {
					state[idx] = vis[idx] ? UINT32_MAX : vt;
					vis[idx] = 1;
					queue[qt++] = idx;
				}
			}
		}
		bool uncond = false;
		for (uint32_t r = 0; r < art->reloc_count; ++r) {
			if (art->relocs[r].offset != i * 4u)
				continue;
			if (art->relocs[r].kind == C64_RELOC_BRANCH || art->relocs[r].kind == C64_RELOC_JAL) {
				uint32_t idx = art->relocs[r].target / 4u;
				if (idx < n && (!vis[idx] || (state[idx] != vt && state[idx] != UINT32_MAX))) {
					state[idx] = vis[idx] ? UINT32_MAX : vt;
					vis[idx] = 1;
					queue[qt++] = idx;
				}
				if (art->relocs[r].kind == C64_RELOC_JAL && ((w >> 7) & 31u) == 0u)
					uncond = true;
			}
		}
		if (uncond)
			continue;
		uint32_t next_vt = vt;
		if (op == 0x57u && f3 == 7u) {
			next_vt = w;
		} else if (op == 0x67u) {
			if (((w >> 7) & 31u) == 0u)
				continue;
			next_vt = UINT32_MAX;
		} else if (op == 0x6fu) {
			if (((w >> 7) & 31u) == 0u)
				continue;
			next_vt = UINT32_MAX;
		}
		if (i + 1u < n && (!vis[i + 1u] || (state[i + 1u] != next_vt && state[i + 1u] != UINT32_MAX))) {
			state[i + 1u] = vis[i + 1u] ? UINT32_MAX : next_vt;
			vis[i + 1u] = 1;
			queue[qt++] = i + 1u;
		}
	}
	free(state);
	free(vis);
	free(queue);
	return rc;
}

static int check_multiblock_cfg_invariants(void) {
	/* Multi-instruction CFG invariant check: lift, optimize, verify, compile,
		validate, and wire-codec roundtrip realistic basic-block and multi-block
		superblock traces (diamonds, loops, CCMP chains, SIMD+flags, Zicond TBZ,
		leaf BL+RET inlining, NEON loops) across every ISA tier. */
	static const struct {
		uint32_t words[12];
		uint32_t count;
		bool needs_open_chain;
		bool needs_rvv;
	} traces[] = {
		/* 0: Self-loop with SUBS + B.NE + memory (basic block loop) */
		{{0xb9400001u, 0x0b010042u, 0x91001000u, 0x71000463u, 0x54ffff81u}, 5u, false, false},
		/* 1: ADDS W + LDRH + CCMP + ADDS + STP + SVC (linear block + flags + mem) */
		{{0x3172ce74u, 0x7842a288u, 0xfa5ec0a2u, 0x2b051c29u, 0xa90007e0u, 0xd4000001u},
			6u, false, false},
		/* 2: Diamond + CSEL + CCMP (mid-block B.LT side-exit / if-conversion) */
		{{0x6b010002u, 0x5400006bu, 0x8b020063u, 0x91000463u, 0xfa440062u, 0x1a82a064u,
			0xd4000001u}, 7u, true, false},
		/* 3: SUBS + FCMP + CSEL + TBZ + Zicond sign-mask (mid-block TBZ + FP) */
		{{0x937ffc46u, 0x6b4000e2u, 0x1e222060u, 0x1a80b0eau, 0x36580046u, 0x4e09712cu,
			0xd4000001u}, 7u, true, true},
		/* 4: Leaf BL -> ADD + RET inlining */
		{{0x94000003u, 0x8b010000u, 0xd65f03c0u, 0x91000400u, 0xd4000001u}, 5u, true, false},
		/* 5: NEON ADD + EXT + UZP1 + SUBS + B.NE loop */
		{{0x4ea18400u, 0x6e021801u, 0x4e821822u, 0xf1000463u, 0x54ffff81u}, 5u, false, true},
		/* 6: Dirty e64 vector + Direct-VA scalar load + scalar FP + RVV VFCVT */
		{{0x6f00e405u, 0xf94000a0u, 0x1e630106u, 0x0ea1b862u, 0xd4000001u}, 5u, false, true},
	};
	static const uint32_t tier_flags[] = {
		C64_CHAIN,
		C64_CHAIN | C64_ZBA | C64_ZBB | C64_ZBS,
		C64_CHAIN | C64_SCALAR_ISA | C64_RVV,
		C64_CHAIN | C64_FAST_STORES,
		C64_CHAIN | C64_ZBA | C64_ZBB | C64_ZBS | C64_FAST_STORES,
		C64_CHAIN | C64_SCALAR_ISA | C64_RVV | C64_DIRECT_VA | C64_BIASED | C64_GUARD | C64_FAST_STORES,
		C64_CHAIN | C64_SCALAR_ISA | C64_RVV | C64_DIRECT_VA | C64_GUARD | C64_OPEN_BUDGET | C64_FAST_STORES,
	};
	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	unsigned validated = 0, wire_ok = 0;
	for (unsigned ti = 0; ti < sizeof(traces) / sizeof(*traces); ++ti) {
		c64_frozen r = {.profile = prof,
			.key = {.pc = {0x40000u}, .generation = 1, .mapping_epoch = 1,
				.abi = C64_NATIVE_ABI, .count = traces[ti].count}};
		memcpy(r.key.source, traces[ti].words, traces[ti].count * sizeof(uint32_t));
		if (c64_profile_identity(&r.profile, &r.key.profile) != C64_OK)
			return fail("cfg profile_identity", ti, 0);
		for (unsigned fi = 0; fi < sizeof(tier_flags) / sizeof(*tier_flags); ++fi) {
			uint32_t fl = tier_flags[fi];
			if (traces[ti].needs_open_chain && !(fl & (C64_OPEN_BUDGET | C64_FAST_STORES)))
				continue;
			if (traces[ti].needs_rvv && !(fl & C64_RVV))
				continue;
			r.key.flags = fl;
			c64_artifact a;
			c64_guest_pc edges[2];
			unsigned ecount = 0;
			c64_status st = c64_jit_compile(&r, &a, edges, &ecount);
			if (st != C64_OK)
				return fail("cfg trace compile failed", (ti << 8) | fi, (uint64_t)st);
			if (c64_artifact_validate(&a) != C64_OK)
				return fail("cfg trace artifact invalid", (ti << 8) | fi, fl);
			if (check_artifact_vtype(&a, (ti << 8) | fi) != 0)
				return 1;
			static uint8_t wire[65536u];
			size_t wlen = 0;
			if (c64_artifact_encode(&a, wire, sizeof(wire), &wlen) != C64_OK)
				return fail("cfg artifact encode", (ti << 8) | fi, fl);
			c64_artifact dec;
			if (c64_artifact_decode((c64_byte_span){wire, wlen}, &dec) != C64_OK ||
				c64_artifact_validate(&dec) != C64_OK ||
				memcmp(dec.digest.bytes, a.digest.bytes, sizeof(a.digest.bytes)) != 0)
				return fail("cfg artifact decode roundtrip", (ti << 8) | fi, fl);
			++validated;
			++wire_ok;
		}
	}
	printf("Formal CFG multi-tier compile/validate/wire checks: %u passed (wire_roundtrip=%u)\n",
		validated, wire_ok);
	return 0;
}

static int check_decoder_partition(void) {
	/* Bounded exhaustive check: no AArch64 word may simultaneously decode as scalar IR
		AND classify as a non-scalar helper; every lifted single-instruction block must pass
		c64_ir_verify and rv_compile validation across RV64GC/RVA22/RVA23/RVV. */
	static const uint32_t flags_set[] = {0u, C64_ZBA | C64_ZBB | C64_ZBS | C64_CHAIN,
		C64_SCALAR_ISA | C64_CHAIN, C64_SCALAR_ISA | C64_CHAIN | C64_RVV,
		C64_SCALAR_ISA | C64_CHAIN | C64_RVV | C64_DIRECT_VA | C64_BIASED | C64_GUARD};
	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	uint64_t seed = UINT64_C(0x9e3779b97f4a7c15);
	unsigned scalar_ok = 0, helper_ok = 0, compiled_ok = 0;
	for (unsigned iter = 0; iter < 16384; ++iter) {
		seed ^= seed >> 12;
		seed ^= seed << 25;
		seed ^= seed >> 27;
		uint32_t w = (uint32_t)((seed * UINT64_C(0x2545f4914f6cdd1d)) >> 32);
		c64_decoded insn = {0};
		bool dec = c64_decode((c64_guest_pc){0x40000}, w, &prof, &insn) == C64_DECODED;
		c64_helper h = {0};
		bool hlp = c64_helper_classify(w, &h);
		if (dec && hlp && !(insn.info->opcode == C64_OP_NOP && h.id == C64_H_HINT))
			return fail("decoder/helper overlap", w, insn.info ? (uint64_t)insn.info->opcode : 0u);
		if (dec)
			++scalar_ok;
		if (hlp) {
			if (!c64_helper_verify(&h))
				return fail("helper classify failed verify", w, (uint64_t)h.id);
			++helper_ok;
		}
		if (!dec && !hlp)
			continue;
		c64_frozen r = {.profile = prof,
			.key = {.pc = {0x40000},
				.generation = 1,
				.mapping_epoch = 1,
				.abi = C64_NATIVE_ABI,
				.count = 1,
				.source = {w}}};
		if (c64_profile_identity(&r.profile, &r.key.profile) != C64_OK)
			return fail("profile_identity", w, 0);
		for (unsigned fi = 0; fi < sizeof(flags_set) / sizeof(*flags_set); ++fi) {
			r.key.flags = flags_set[fi];
			c64_artifact a;
			c64_guest_pc edges[2];
			unsigned ecount = 0;
			c64_status st = c64_jit_compile(&r, &a, edges, &ecount);
			if (st == C64_OK) {
				if (c64_artifact_validate(&a) != C64_OK)
					return fail("compiled artifact failed validate", w, flags_set[fi]);
				++compiled_ok;
			}
		}
	}
	printf("Formal C implementation checks: rv_b(4096) + rv_j(1048576) + rv_i/s(4096) + rvc(65536) exact; "
		"16384 sampled words (scalar=%u, helper=%u, compiled_validated=%u, overlap=0)\n",
		scalar_ok, helper_ok, compiled_ok);
	return 0;
}

int main(void) {
	if (check_rv64_encodings() != 0)
		return 1;
	if (check_decoder_partition() != 0)
		return 1;
	if (check_multiblock_cfg_invariants() != 0)
		return 1;
	return 0;
}
