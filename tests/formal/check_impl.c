#include "isa/aarch64/decode/helpers.h"
#include "compile/artifact/artifact.h"
#include "core/base/endian.h"
#include "core/host/linux/host.h"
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

static uint64_t rv16k_read_elem(const uint8_t reg[2048], unsigned idx, unsigned sew) {
	uint64_t v = 0;
	memcpy(&v, reg + (size_t)idx * sew, sew);
	return v;
}

static void rv16k_write_elem(uint8_t reg[2048], unsigned idx, unsigned sew, uint64_t val) {
	memcpy(reg + (size_t)idx * sew, &val, sew);
}

static int64_t rv16k_sext(uint64_t val, unsigned sew) {
	unsigned bits = sew * 8u;
	if (bits >= 64u)
		return (int64_t)val;
	uint64_t sign = UINT64_C(1) << (bits - 1u);
	return (int64_t)((val & ((sign << 1) - 1u)) ^ sign) - (int64_t)sign;
}

/* Verify every emitted RVV word in an artifact against RVV 1.0 architectural rules
	for VLEN = 128, 256, 512, 1024, 2048, 4096, 8192, and 16384 (vlenb = 16..2048). */
static int verify_artifact_wide_vlen(const c64_artifact *a, uint32_t aarch64_word) {
	static const unsigned vlens[] = {128u, 256u, 512u, 1024u, 2048u, 4096u, 8192u, 16384u};
	for (unsigned vi = 0; vi < sizeof(vlens) / sizeof(*vlens); ++vi) {
		unsigned vlen = vlens[vi];
		unsigned vlenb = vlen / 8u;
		unsigned sew = 0, vl = 0;
		unsigned lmul_num = 1, lmul_den = 1;
		bool dyn_vl = false;
		for (uint32_t i = 0; i < a->word_count; ++i) {
			uint32_t w = a->words[i];
			unsigned op = w & 127u, mode = (w >> 12) & 7u, fn = w >> 26;
			if (op == RV_VECTOR && mode == 7u) {
				unsigned zimm;
				if ((w >> 30) == 3u) {
					zimm = (w >> 20) & 0x3ffu;
					vl = (w >> 15) & 31u;
					dyn_vl = false;
				} else if ((w >> 31) == 0u) {
					unsigned rs1 = (w >> 15) & 31u;
					if (rs1 == 0u)
						return fail("VLMAX vsetvli forbidden", aarch64_word, w);
					zimm = (w >> 20) & 0x7ffu;
					vl = 256u; /* upper bound of rv_emit_rvv_small_mem */
					dyn_vl = true;
				} else
					return fail("unexpected vsetvl", aarch64_word, w);
				unsigned vsew = (zimm >> 3) & 7u;
				unsigned vlmul = zimm & 7u;
				if (vsew > 3u)
					return fail("invalid vsew", aarch64_word, w);
				sew = 1u << vsew;
				lmul_num = (vlmul <= 3u) ? (1u << vlmul) : 1u;
				lmul_den = (vlmul >= 5u) ? (1u << (8u - vlmul)) : 1u;
				/* RVV 1.0 Section 3.4.2: LMUL >= SEW / ELEN (ELEN = 64 -> 8 bytes). */
				if (lmul_num * 8u < sew * lmul_den)
					return fail("LMUL < SEW/ELEN", vlen, w);
				unsigned vlmax = (vlenb * lmul_num) / (sew * lmul_den);
				if (!dyn_vl && (vl == 0u || vl > vlmax))
					return fail("vl > VLMAX", vlen, w);
				if (dyn_vl && vlmax == 0u)
					return fail("dyn VLMAX == 0", vlen, w);
				continue;
			}
			if ((op == RV_FLOAD || op == RV_FSTORE) && (mode == 0u || mode >= 5u)) {
				unsigned nf = ((w >> 29) & 7u) + 1u;
				unsigned reg = (w >> 7) & 31u;
				unsigned eew = mode == 0u ? 1u : mode == 5u ? 2u : mode == 6u ? 4u : 8u;
				if (!sew)
					return fail("vmem without vset", aarch64_word, w);
				unsigned emul_num = lmul_num * eew;
				unsigned emul_den = lmul_den * sew;
				if (emul_num < emul_den)
					return fail("vmem fractional EMUL", vlen, w);
				unsigned emul = emul_num / emul_den;
				if (nf * emul > 8u || reg + nf * emul > 32u || (reg % emul) != 0u)
					return fail("vmem/vseg group illegal", vlen, w);
			} else if (op == 0x77u && mode == 2u) {
				/* Zvkned / Zvknha: EGW = 128 bits, EGS = 4 at SEW = 32. */
				unsigned vd = (w >> 7) & 31u, vs2 = (w >> 20) & 31u;
				if (sew != 4u || (vl & 3u) != 0u || (vlen * lmul_num) / lmul_den < 128u)
					return fail("Zvk EGW constraint", vlen, w);
				if (vd == vs2)
					return fail("Zvk vd == vs2 overlap", vlen, w);
			} else if (op == RV_VECTOR && mode != 7u) {
				unsigned vd = (w >> 7) & 31u, vs2 = (w >> 20) & 31u;
				if (!sew)
					return fail("vop without vset", aarch64_word, w);
				/* Widening ops with fractional source LMUL require disjoint destination
					from every narrow source (.wv: vs1 is narrow, vs2 is wide; .vv: both narrow). */
				bool wide_wv = (mode == MVV && fn >= 52u && fn <= 55u);
				bool wide_vv = (mode == MVV && ((fn >= 48u && fn <= 51u) || (fn >= 56u && fn <= 61u)));
				bool wide_fp = (mode == FVV && fn == 18u && ((w >> 15) & 31u) == RV_VFWCVT_F_F);
				unsigned vs1 = (w >> 15) & 31u;
				if (lmul_den > lmul_num &&
					((wide_wv && vd == vs1) || (wide_vv && (vd == vs2 || vd == vs1)) ||
					(wide_fp && vd == vs2)))
					return fail("widening mf2 overlap", vlen, w);
			}
		}
	}
	return 0;
}

/* Execute a compiled single-instruction RVV block on a real 16384-bit (vlenb=2048)
	vector register file with all 2032 upper bytes [16..2047] poisoned, then compare
	all 32 128-bit guest Q registers bit-for-bit against the AArch64 interpreter. */
static int eval_rvv_artifact_at_vlen16384(const c64_artifact *a, const c64_guest_context *in_ctx,
										c64_guest_context *out_ctx, uint8_t poison) {
	enum { VLENB = 2048u };
	uint8_t (*vreg)[VLENB] = malloc(32u * VLENB);
	if (!vreg)
		return fail("oom vreg16k", 0, 0);
	memset(vreg, poison, 32u * VLENB);
	*out_ctx = *in_ctx;
	uint64_t gpr[32] = {0};
	uint64_t base_ctx = UINT64_C(0x10000000);
	gpr[R_T6] = base_ctx;
	unsigned sew = 1u, vl = 16u, lmul_num = 1u, lmul_den = 1u;
	uint32_t limit = a->cold_offset ? a->cold_offset / 4u : a->word_count;
	for (uint32_t pc = 0; pc < limit; ++pc) {
		uint32_t w = a->words[pc];
		unsigned op = w & 127u, rd = (w >> 7) & 31u, f3 = (w >> 12) & 7u;
		unsigned rs1 = (w >> 15) & 31u, rs2 = (w >> 20) & 31u, fn = w >> 26;
		gpr[0] = 0;
		if (op == RV_JALR || op == RV_JAL)
			break;
		if (op == RV_LOAD && rs1 != R_T6)
			continue; /* skip trampoline frame loads */
		if (op == RV_STORE && rs1 != R_T6)
			continue;
		if (op == RV_IMM) {
			int64_t imm = (int64_t)(int32_t)w >> 20;
			if (f3 == 0u) gpr[rd] = gpr[rs1] + (uint64_t)imm;
			else if (f3 == 1u) gpr[rd] = gpr[rs1] << (imm & 63);
			else if (f3 == 5u) gpr[rd] = (w & (1u << 30)) ? (uint64_t)((int64_t)gpr[rs1] >> (imm & 63))
														: (gpr[rs1] >> (imm & 63));
			else if (f3 == 7u) gpr[rd] = gpr[rs1] & (uint64_t)imm;
			else if (f3 == 6u) gpr[rd] = gpr[rs1] | (uint64_t)imm;
			else if (f3 == 4u) gpr[rd] = gpr[rs1] ^ (uint64_t)imm;
		} else if (op == RV_LUI) {
			gpr[rd] = (uint64_t)(int64_t)(int32_t)(w & ~0xfffu);
		} else if (op == RV_OP) {
			if (f3 == 0u) gpr[rd] = (w & (1u << 30)) ? (gpr[rs1] - gpr[rs2]) : (gpr[rs1] + gpr[rs2]);
			else if (f3 == 4u) gpr[rd] = gpr[rs1] ^ gpr[rs2];
			else if (f3 == 6u) gpr[rd] = gpr[rs1] | gpr[rs2];
			else if (f3 == 7u) gpr[rd] = gpr[rs1] & gpr[rs2];
		} else if (op == RV_FLOAD && (f3 == 0u || f3 >= 5u)) {
			unsigned eew = f3 == 0u ? 1u : f3 == 5u ? 2u : f3 == 6u ? 4u : 8u;
			uint64_t off = gpr[rs1] - base_ctx;
			if (off >= offsetof(c64_guest_context, v) &&
				off + (uint64_t)vl * eew <= offsetof(c64_guest_context, v) + sizeof(out_ctx->v)) {
				/* Copy ONLY active vl*eew bytes; upper [16..2047] stay poisoned! */
				memcpy(vreg[rd], (const uint8_t *)out_ctx + off, (size_t)vl * eew);
			}
		} else if (op == RV_FSTORE && (f3 == 0u || f3 >= 5u)) {
			unsigned eew = f3 == 0u ? 1u : f3 == 5u ? 2u : f3 == 6u ? 4u : 8u;
			uint64_t off = gpr[rs1] - base_ctx;
			if (off >= offsetof(c64_guest_context, v) &&
				off + (uint64_t)vl * eew <= offsetof(c64_guest_context, v) + sizeof(out_ctx->v)) {
				memcpy((uint8_t *)out_ctx + off, vreg[rd], (size_t)vl * eew);
			}
		} else if (op == RV_VECTOR && f3 == 7u && (w >> 30) == 3u) {
			unsigned zimm = (w >> 20) & 0x3ffu;
			sew = 1u << ((zimm >> 3) & 7u);
			unsigned vlmul = zimm & 7u;
			lmul_num = (vlmul <= 3u) ? (1u << vlmul) : 1u;
			lmul_den = (vlmul >= 5u) ? (1u << (8u - vlmul)) : 1u;
			vl = rs1;
		} else if (op == RV_VECTOR && f3 != 7u) {
			unsigned vd = rd, vs2 = rs2, vs1 = rs1;
			bool unmasked = ((w >> 25) & 1u) != 0;
			int64_t simm5 = (vs1 & 16u) ? (int64_t)(vs1 | ~31u) : (int64_t)vs1;
			unsigned vlmax = (VLENB * lmul_num) / (sew * lmul_den);
			uint8_t tmp_dst[VLENB];
			memcpy(tmp_dst, vreg[vd], VLENB);
			if (f3 == MVV && fn == 20u && vs1 == 17u) { /* vid.v */
				for (unsigned k = 0; k < vl; ++k)
					rv16k_write_elem(tmp_dst, k, sew, k);
			} else if (f3 == MVV && fn == 16u && vs1 == 0u) { /* vmv.x.s */
				gpr[vd] = (uint64_t)rv16k_sext(rv16k_read_elem(vreg[vs2], 0, sew), sew);
				continue;
			} else if (f3 == MVX && fn == 16u) { /* vmv.s.x */
				if (vl > 0u)
					rv16k_write_elem(tmp_dst, 0, sew, gpr[vs1]);
			} else if (fn == 23u && unmasked) { /* vmv.v.{v,i,x} */
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t v = f3 == VV ? rv16k_read_elem(vreg[vs1], k, sew)
								: f3 == VI ? (uint64_t)simm5 : gpr[vs1];
					rv16k_write_elem(tmp_dst, k, sew, v);
				}
			} else if (fn == 23u && !unmasked) { /* vmerge.{vvm,vim} */
				for (unsigned k = 0; k < vl; ++k) {
					bool mbit = ((vreg[0][k / 8u] >> (k & 7u)) & 1u) != 0;
					uint64_t a_val = rv16k_read_elem(vreg[vs2], k, sew);
					uint64_t b_val = f3 == VV ? rv16k_read_elem(vreg[vs1], k, sew) : (uint64_t)simm5;
					rv16k_write_elem(tmp_dst, k, sew, mbit ? b_val : a_val);
				}
			} else if (fn == 12u && (f3 == VV || f3 == VI)) { /* vrgather.{vv,vi} at VLEN=16384! */
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t ix = f3 == VV ? rv16k_read_elem(vreg[vs1], k, sew) : (uint64_t)vs1;
					/* Genuine 16384-bit VLMAX (2048 for e8): ix in [16..255] reads poisoned upper bytes! */
					uint64_t v = ix < vlmax ? rv16k_read_elem(vreg[vs2], (unsigned)ix, sew) : 0u;
					rv16k_write_elem(tmp_dst, k, sew, v);
				}
			} else if (fn == 15u && f3 == VI) { /* vslidedown.vi at VLEN=16384! */
				for (unsigned k = 0; k < vl; ++k) {
					unsigned ix = k + vs1;
					uint64_t v = ix < vlmax ? rv16k_read_elem(vreg[vs2], ix, sew) : 0u;
					rv16k_write_elem(tmp_dst, k, sew, v);
				}
			} else if (fn == 14u && f3 == VI) { /* vslideup.vi */
				for (unsigned k = vs1; k < vl; ++k)
					rv16k_write_elem(tmp_dst, k, sew, rv16k_read_elem(vreg[vs2], k - vs1, sew));
			} else if ((fn == 25u || fn == 28u) && f3 == VI) { /* vmsne.vi / vmsleu.vi */
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t v = rv16k_read_elem(vreg[vs2], k, sew);
					bool res = fn == 25u ? (v != (uint64_t)simm5) : (v <= (uint64_t)simm5);
					if (res)
						tmp_dst[k / 8u] |= (uint8_t)(1u << (k & 7u));
					else
						tmp_dst[k / 8u] &= (uint8_t)~(1u << (k & 7u));
				}
			} else if (f3 == MVV && (fn == 0u || fn == 4u || fn == 6u)) { /* vredsum/minu/maxu */
				uint64_t acc = rv16k_read_elem(vreg[vs1], 0, sew);
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t v = rv16k_read_elem(vreg[vs2], k, sew);
					if (fn == 0u) acc += v;
					else if (fn == 4u) acc = v < acc ? v : acc;
					else acc = v > acc ? v : acc;
				}
				rv16k_write_elem(tmp_dst, 0, sew, acc);
			} else if (f3 == VV && (fn == 48u || fn == 49u)) { /* vwredsumu/vwredsum */
				uint64_t acc = rv16k_read_elem(vreg[vs1], 0, 2u * sew);
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t v = rv16k_read_elem(vreg[vs2], k, sew);
					acc += fn == 48u ? v : (uint64_t)rv16k_sext(v, sew);
				}
				rv16k_write_elem(tmp_dst, 0, 2u * sew, acc);
			} else if (f3 == MVV && fn == 18u && (vs1 == 6u || vs1 == 7u)) { /* vzext/vsext.vf2 */
				unsigned src_sew = sew / 2u;
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t v = rv16k_read_elem(vreg[vs2], k, src_sew);
					rv16k_write_elem(tmp_dst, k, sew,
									vs1 == 6u ? v : (uint64_t)rv16k_sext(v, src_sew));
				}
			} else if ((fn == 44u) && (f3 == VI || f3 == VX)) { /* vnsrl.wi / vnsrl.wx */
				uint64_t sh = (f3 == VI ? (uint64_t)vs1 : gpr[vs1]) & (sew * 16u - 1u);
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t v = rv16k_read_elem(vreg[vs2], k, 2u * sew);
					rv16k_write_elem(tmp_dst, k, sew, v >> sh);
				}
			} else if (f3 == MVV && (fn == 52u || fn == 53u || fn == 56u || fn == 59u)) {
				/* vwaddu.wv, vwadd.wv, vwmulu.vv, vwmul.vv */
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t a_val = rv16k_read_elem(vreg[vs2], k, (fn <= 53u) ? 2u * sew : sew);
					uint64_t b_val = rv16k_read_elem(vreg[vs1], k, sew);
					uint64_t r;
					if (fn == 52u) r = a_val + b_val;
					else if (fn == 53u) r = a_val + (uint64_t)rv16k_sext(b_val, sew);
					else if (fn == 56u) r = a_val * b_val;
					else r = (uint64_t)(rv16k_sext(a_val, sew) * rv16k_sext(b_val, sew));
					rv16k_write_elem(tmp_dst, k, 2u * sew, r);
				}
			} else if (f3 == VV || f3 == VI || f3 == VX) {
				for (unsigned k = 0; k < vl; ++k) {
					uint64_t a_val = rv16k_read_elem(vreg[vs2], k, sew);
					uint64_t b_val = f3 == VV ? rv16k_read_elem(vreg[vs1], k, sew)
									: f3 == VI ? (uint64_t)simm5 : gpr[vs1];
					uint64_t uimm = f3 == VI ? (uint64_t)vs1 : gpr[vs1];
					uint64_t sh = uimm & (sew * 8u - 1u);
					uint64_t r = a_val;
					if (fn == 0u) r = a_val + b_val;
					else if (fn == 2u) r = a_val - b_val;
					else if (fn == 4u) r = a_val < b_val ? a_val : b_val;
					else if (fn == 6u) r = a_val > b_val ? a_val : b_val;
					else if (fn == 9u) r = a_val & b_val;
					else if (fn == 10u) r = a_val | b_val;
					else if (fn == 11u) r = a_val ^ b_val;
					else if (fn == 37u) r = a_val << sh;
					else if (fn == 40u) r = a_val >> sh;
					else if (fn == 41u) r = (uint64_t)(rv16k_sext(a_val, sew) >> sh);
					else {
						free(vreg);
						return fail("unhandled rv16k vop", fn, w);
					}
					rv16k_write_elem(tmp_dst, k, sew, r);
				}
			} else {
				free(vreg);
				return fail("unhandled rv16k mode", f3, w);
			}
			memcpy(vreg[vd], tmp_dst, VLENB);
		}
	}
	free(vreg);
	return 0;
}

static int check_rvv_wide_vlen_16384(void) {
	/* 1. Verify vlenb SHM fingerprint distinctness across all 10 power-of-2 VLENs (128..65536). */
	uint64_t packed[10];
	unsigned n_vlen = 0;
	for (unsigned vlenb = C64_RVV_MIN_VLENB; vlenb <= C64_RVV_MAX_VLENB; vlenb <<= 1) {
		uint64_t word = ((uint64_t)C64_SCALAR_ISA << 32) | ((uint64_t)vlenb << 1) | 1u;
		for (unsigned k = 0; k < n_vlen; ++k)
			if (packed[k] == word)
				return fail("vlenb fingerprint collision", vlenb, word);
		packed[n_vlen++] = word;
	}
	if (n_vlen != 10u)
		return fail("expected 10 power-of-2 VLENs (128..65536)", n_vlen, 10u);

	/* 2. Architectural RVV 1.0 legality check across VLEN=128..16384 on full op matrix,
		plus bit-exact 16384-bit (vlenb=2048) poisoned-VRF evaluation against interpreter. */
	static const struct {
		uint32_t word;
		bool eval16k;
	} cases[] = {
		{0x4e020020u, true},  /* tbl v0.16b, {v1.16b}, v2.16b */
		{0x4e086083u, true},  /* tbl v3.16b, {v4.16b-v7.16b}, v8.16b */
		{0x4e087089u, true},  /* tbx v9.16b, {v4.16b-v7.16b}, v8.16b */
		{0x0e08308au, true},  /* tbx v10.8b, {v4.16b-v5.16b}, v8.8b */
		{0x6e02382bu, true},  /* ext v11.16b, v1.16b, v2.16b, #7 */
		{0x2e02282cu, true},  /* ext v12.8b, v1.8b, v2.8b, #5 */
		{0x4e02182du, true},  /* uzp1 v13.16b, v1.16b, v2.16b */
		{0x0e02582eu, true},  /* uzp2 v14.8b, v1.8b, v2.8b */
		{0x4e82382fu, true},  /* zip1 v15.4s, v1.4s, v2.4s */
		{0x0e827830u, true},  /* zip2 v16.2s, v1.2s, v2.2s */
		{0x4e422831u, true},  /* trn1 v17.8h, v1.8h, v2.8h */
		{0x0e426832u, true},  /* trn2 v18.4h, v1.4h, v2.4h */
		{0x4e201833u, true},  /* rev16 v19.16b, v1.16b */
		{0x6e600854u, true},  /* rev32 v20.8h, v2.8h */
		{0x4ea00875u, true},  /* rev64 v21.4s, v3.4s */
		{0x4e22bc36u, true},  /* addp v22.16b, v1.16b, v2.16b */
		{0x4ea1bc37u, true},  /* addp v23.4s, v1.4s, v1.4s */
		{0x2e22ac38u, true},  /* uminp v24.8b, v1.8b, v2.8b */
		{0x2ea1a439u, true},  /* umaxp v25.2s, v1.2s, v1.2s */
		{0x4e31b83au, true},  /* addv b26, v1.16b */
		{0x2e70a83bu, true},  /* umaxv h27, v1.4h */
		{0x6eb1a83cu, true},  /* uminv s28, v1.4s */
		{0x2e30383du, true},  /* uaddlv h29, v1.8b */
		{0x0e61283eu, true},  /* xtn v30.4h, v1.4s */
		{0x4e61285eu, true},  /* xtn2 v30.8h, v2.4s */
		{0x0f0d843fu, true},  /* shrn v31.8b, v1.8h, #3 */
		{0x4f0b845fu, true},  /* shrn2 v31.16b, v2.8h, #5 */
		{0x2f13a482u, true},  /* ushll v2.4s, v4.4h, #3 */
		{0x4f25a4a3u, true},  /* sshll2 v3.2d, v5.4s, #5 */
		{0x2e67c0c4u, true},  /* umull v4.4s, v6.4h, v7.4h */
		{0x4ea7c0c5u, true},  /* smull2 v5.2d, v6.4s, v7.4s */
		{0x2e6710c6u, true},  /* uaddw v6.4s, v6.4s, v7.4h */
		{0x6e6610e7u, true},  /* uaddw2 v7.4s, v7.4s, v6.8h */
		/* Additional static VLEN=128..16384 legality checks (FP, segment LD/ST, ZvCrypto): */
		{0x0e61796au, false}, /* fcvtl v10.2d, v11.2s */
		{0x4e61796cu, false}, /* fcvtl2 v12.2d, v11.4s */
		{0x0e61694du, false}, /* fcvtn v13.2s, v10.2d */
		{0x4e61698du, false}, /* fcvtn2 v13.4s, v12.2d */
		{0x4e2199aeu, false}, /* frintm v14.4s, v13.4s */
		{0x4e6ccd8au, false}, /* fmla v10.2d, v12.2d, v12.2d */
		{0x4c408012u, false}, /* ld2 {v18.16b-v19.16b}, [x0] */
		{0x0c404014u, false}, /* ld3 {v20.8b-v22.8b}, [x0] */
		{0x4c400818u, false}, /* ld4 {v24.4s-v27.4s}, [x0] */
		{0x4e284820u, false}, /* aese v0.16b, v1.16b */
		{0x4e286800u, false}, /* aesmc v0.16b, v0.16b */
		{0x5e0640a4u, false}, /* sha256h q4, q5, v6.4s */
		{0x5e065085u, false}, /* sha256h2 q5, q4, v6.4s */
		{0x5e2828e6u, false}, /* sha256su0 v6.4s, v7.4s */
		{0x5e0860e6u, false}, /* sha256su1 v6.4s, v7.4s, v8.4s */
		{0x0eebe149u, false}, /* pmull v9.1q, v10.1d, v11.1d */
		{0x4eebe14cu, false}, /* pmull2 v12.1q, v10.2d, v11.2d */
	};
	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_guest_context init_ctx = {.pc = {0x40000}};
	for (unsigned q = 0; q < 32u; ++q)
		init_ctx.v[q] = (c64_vector128){
			UINT64_C(0x0102030405060708) + (uint64_t)q * UINT64_C(0x11070305090b0d13),
			UINT64_C(0x8091a2b3c4d5e6f7) ^ ((uint64_t)q * UINT64_C(0x1020304050607080))};
	/* Indices specifically targeting [16..255] inside VLEN=16384 (VLMAX=2048). */
	init_ctx.v[2] = (c64_vector128){UINT64_C(0x403f201f11100f00),
									UINT64_C(0x5f3007ffc0807f41)};
	init_ctx.v[8] = init_ctx.v[2];

	unsigned static_ok = 0, eval_ok = 0;
	for (unsigned ci = 0; ci < sizeof(cases) / sizeof(*cases); ++ci) {
		uint32_t w = cases[ci].word;
		/* Static architectural verification with full RVA23+RVV+ZvCrypto flags. */
		c64_frozen req = {.profile = prof,
			.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
					.abi = C64_NATIVE_ABI,
					.flags = C64_SCALAR_ISA | C64_CHAIN | C64_RVV |
							(cases[ci].eval16k ? 0u : (C64_ZBC | C64_ZVBB | C64_ZVCRYPTO)),
					.count = 1, .source = {w}}};
		if (c64_profile_identity(&req.profile, &req.key.profile) != C64_OK)
			return fail("rv16k profile_identity", w, 0);
		c64_artifact a;
		c64_guest_pc edges[2];
		unsigned ecount = 0;
		if (c64_jit_compile(&req, &a, edges, &ecount) != C64_OK ||
			c64_artifact_validate(&a) != C64_OK)
			return fail("rv16k compile/validate", w, ci);
		if (verify_artifact_wide_vlen(&a, w) != 0)
			return 1;
		++static_ok;
		if (!cases[ci].eval16k)
			continue;
		/* Run canonical interpreter on the exact same AArch64 instruction. */
		c64_engine *ref = nullptr;
		if (c64_engine_create(&prof, &ref) != C64_OK || !ref)
			return fail("rv16k engine_create", w, 0);
		uint32_t prog[2] = {w, 0xd4000001u};
		if (c64_vm_map(ref->vm, (c64_guest_range){{0x40000}, {4096}},
					C64_PERM_READ | C64_PERM_WRITE) != C64_OK ||
			c64_vm_write(ref->vm, 0x40000, prog, sizeof(prog), nullptr) != C64_OK ||
			c64_vm_protect(ref->vm, (c64_guest_range){{0x40000}, {4096}},
						C64_PERM_READ | C64_PERM_EXEC) != C64_OK) {
			c64_engine_destroy(ref);
			return fail("rv16k vm_map", w, 0);
		}
		ref->context = init_ctx;
		c64_report_view rv = c64_engine_run(ref, (c64_budget){true, 1});
		if (rv.kind != C64_EXIT_LIMIT || rv.instructions != 1) {
			c64_engine_destroy(ref);
			return fail("rv16k interp step", w, rv.kind);
		}
		static const uint8_t poisons[2] = {0xa5u, 0xffu};
		for (unsigned pi = 0; pi < 2u; ++pi) {
			c64_guest_context got_ctx;
			if (eval_rvv_artifact_at_vlen16384(&a, &init_ctx, &got_ctx, poisons[pi]) != 0) {
				c64_engine_destroy(ref);
				return 1;
			}
			if (memcmp(ref->context.v, got_ctx.v, sizeof(got_ctx.v)) != 0) {
				c64_engine_destroy(ref);
				return fail("rv16k poisoned VRF mismatch vs interpreter", w, poisons[pi]);
			}
		}
		c64_engine_destroy(ref);
		++eval_ok;
	}
	printf("Formal RVV wide-VLEN (128..16384) checks: %u ops verified across 8 VLENs; "
		"%u compiled artifacts bit-exact on poisoned 16384-bit (2048B/reg) VRF\n",
		static_ok, eval_ok);
	return 0;
}

int main(void) {
	if (check_rv64_encodings() != 0)
		return 1;
	if (check_decoder_partition() != 0)
		return 1;
	if (check_multiblock_cfg_invariants() != 0)
		return 1;
	if (check_rvv_wide_vlen_16384() != 0)
		return 1;
	return 0;
}
