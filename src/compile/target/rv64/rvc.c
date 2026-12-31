#include "compile/target/rv64/target.h"
#include <stdlib.h>
#include <string.h>

static inline int rvc_sext12(uint32_t v) {
	return (int)(int32_t)(((v & 4095u) ^ 2048u) - 2048u);
}

static inline int rvc_sext20(uint32_t v) {
	return (int)(int32_t)(((v & 0xfffffu) ^ 0x80000u) - 0x80000u);
}

static inline bool rvc_compact(unsigned r) {
	return ((r - 8u) & ~7u) == 0u;
}

static inline uint16_t rvc_ci(unsigned f3, unsigned rd, unsigned v6) {
	return (uint16_t)((f3 << 13) | ((v6 & 32u) << 7) | (rd << 7) | ((v6 & 31u) << 2) | 1u);
}

static inline uint16_t rvc_ls_q0(unsigned family, unsigned r, unsigned s, unsigned v, bool word) {
	if (!rvc_compact(r) || !rvc_compact(s))
		return 0u;
	if (word) {
		if (v > 124u || (v & 3u))
			return 0u;
		return (uint16_t)((family << 13) | ((v & 56u) << 7) | ((s - 8u) << 7) |
						((r - 8u) << 2) | ((v & 4u) << 4) | ((v & 64u) >> 1));
	}
	if (v > 248u || (v & 7u))
		return 0u;
	return (uint16_t)((family << 13) | ((v & 56u) << 7) | ((s - 8u) << 7) |
					((r - 8u) << 2) | ((v & 192u) >> 1));
}

static inline uint16_t rvc_lsp_q2(unsigned f3, unsigned rd, unsigned v, bool word) {
	if (word) {
		if (!rd || v > 252u || (v & 3u))
			return 0u;
		return (uint16_t)((f3 << 13) | ((v & 32u) << 7) | (rd << 7) | ((v & 28u) << 2) |
						((v & 192u) >> 4) | 2u);
	}
	if ((!rd && f3 != 1u) || v > 504u || (v & 7u))
		return 0u;
	return (uint16_t)((f3 << 13) | ((v & 32u) << 7) | (rd << 7) | ((v & 24u) << 2) |
					((v & 448u) >> 4) | 2u);
}

static inline uint16_t rvc_ssp_q2(unsigned f3, unsigned rs2, unsigned v, bool word) {
	if (word) {
		if (v > 252u || (v & 3u))
			return 0u;
		return (uint16_t)((f3 << 13) | ((v & 60u) << 7) | ((v & 192u) << 1) | (rs2 << 2) | 2u);
	}
	if (v > 504u || (v & 7u))
		return 0u;
	return (uint16_t)((f3 << 13) | ((v & 56u) << 7) | ((v & 448u) << 1) | (rs2 << 2) | 2u);
}

bool rv_rvc_enabled(void) {
	static int state;
	int cur = __atomic_load_n(&state, __ATOMIC_RELAXED);
	if (cur == 0) {
		const char *env = getenv("CRAFT64_RVC");
		cur = (env && env[0] == '0' && env[1] == '\0') ? -1 : 1;
		__atomic_store_n(&state, cur, __ATOMIC_RELAXED);
	}
	return cur > 0;
}

static const uint32_t RVC_COMP_MASK =
	(UINT32_C(1) << (RV_IMM >> 2)) | (UINT32_C(1) << (RV_IMMW >> 2)) |
	(UINT32_C(1) << (RV_LUI >> 2)) | (UINT32_C(1) << (RV_OP >> 2)) |
	(UINT32_C(1) << (RV_OPW >> 2)) | (UINT32_C(1) << (RV_LOAD >> 2)) |
	(UINT32_C(1) << (RV_STORE >> 2)) | (UINT32_C(1) << (RV_FLOAD >> 2)) |
	(UINT32_C(1) << (RV_FSTORE >> 2)) | (UINT32_C(1) << (RV_JALR >> 2));

static const uint32_t RVC_ALIGN4_MASK =
	(UINT32_C(1) << (RV_VECTOR >> 2)) | (UINT32_C(1) << (0x77u >> 2)) |
	(UINT32_C(1) << (RV_FLOAD >> 2)) | (UINT32_C(1) << (RV_FSTORE >> 2));

/* Compress a single 32-bit RV64GC instruction into its architectural 16-bit
	RVC encoding when an exact non-HINT encoding exists; returns 0 otherwise. */
uint16_t rv_try_compress(uint32_t w) {
	unsigned op = w & 127u;
	if ((op & 3u) != 3u || !(RVC_COMP_MASK & (UINT32_C(1) << (op >> 2))))
		return 0u;
	unsigned rd = (w >> 7) & 31u;
	unsigned f3 = (w >> 12) & 7u;
	unsigned rs1 = (w >> 15) & 31u;

	switch (op) {
	case RV_IMM: {
		int imm = rvc_sext12(w >> 20);
		if (f3 == 0u) {
			if (!rd)
				return (!rs1 && !imm) ? 0x0001u : 0u;
			if (!rs1)
				return (imm >= -32 && imm <= 31) ? rvc_ci(2u, rd, (unsigned)imm) : 0u;
			if (rs1 == rd) {
				if (!imm)
					return 0u;
				if (rd == R_SP && imm >= -512 && imm <= 496 && !(imm & 15)) {
					unsigned v = (unsigned)imm;
					return (uint16_t)(0x6101u | ((v & 512u) << 3) | ((v & 16u) << 2) |
									((v & 64u) >> 1) | ((v & 384u) >> 4) | ((v & 32u) >> 3));
				}
				return (imm >= -32 && imm <= 31) ? rvc_ci(0u, rd, (unsigned)imm) : 0u;
			}
			if (rs1 == R_SP && rvc_compact(rd) && imm > 0 && imm <= 1020 && !(imm & 3)) {
				unsigned v = (unsigned)imm;
				return (uint16_t)(((v & 48u) << 7) | ((v & 960u) << 1) | ((v & 4u) << 4) |
								((v & 8u) << 2) | ((rd - 8u) << 2));
			}
			if (!imm)
				return (uint16_t)(0x8002u | (rd << 7) | (rs1 << 2));
			return 0u;
		}
		if (f3 == 1u) {
			unsigned f7 = w >> 25;
			if ((f7 >> 1) != 0u || rd != rs1 || !rd)
				return 0u;
			unsigned sh = (w >> 20) & 63u;
			return sh ? (uint16_t)((rd << 7) | ((sh & 32u) << 7) | ((sh & 31u) << 2) | 2u) : 0u;
		}
		if (f3 == 5u) {
			unsigned hi6 = w >> 26;
			if ((hi6 != 0u && hi6 != 16u) || rd != rs1 || !rvc_compact(rd))
				return 0u;
			unsigned sh = (w >> 20) & 63u;
			if (!sh)
				return 0u;
			return (uint16_t)(0x8001u | (hi6 ? 0x0400u : 0u) | ((rd - 8u) << 7) |
							((sh & 32u) << 7) | ((sh & 31u) << 2));
		}
		if (f3 == 7u && rd == rs1 && rvc_compact(rd) && imm >= -32 && imm <= 31) {
			unsigned v = (unsigned)imm;
			return (uint16_t)(0x8801u | ((rd - 8u) << 7) | ((v & 32u) << 7) | ((v & 31u) << 2));
		}
		return 0u;
	}
	case RV_IMMW:
		if (f3 == 0u && rd && rd == rs1) {
			int imm = rvc_sext12(w >> 20);
			if (imm >= -32 && imm <= 31)
				return rvc_ci(1u, rd, (unsigned)imm);
		}
		return 0u;
	case RV_LUI: {
		if (!rd || rd == R_SP)
			return 0u;
		int hi = rvc_sext20(w >> 12);
		if (!hi || hi < -32 || hi > 31)
			return 0u;
		return rvc_ci(3u, rd, (unsigned)hi);
	}
	case RV_OP: {
		unsigned f7 = w >> 25;
		unsigned rs2 = (w >> 20) & 31u;
		if (f7 == 0u) {
			if (f3 == 0u && rd) {
				if (!rs1 && rs2)
					return (uint16_t)(0x8002u | (rd << 7) | (rs2 << 2));
				if (!rs2 && rs1)
					return (uint16_t)(0x8002u | (rd << 7) | (rs1 << 2));
				if (rs1 == rd && rs2)
					return (uint16_t)(0x9002u | (rd << 7) | (rs2 << 2));
				if (rs2 == rd && rs1)
					return (uint16_t)(0x9002u | (rd << 7) | (rs1 << 2));
				return 0u;
			}
			if (f3 == 4u || f3 == 6u || f3 == 7u) {
				unsigned sub = f3 == 4u ? 1u : f3 == 6u ? 2u : 3u;
				if (rs1 == rd && rvc_compact(rd) && rvc_compact(rs2))
					return (uint16_t)(0x8c01u | (sub << 5) | ((rd - 8u) << 7) | ((rs2 - 8u) << 2));
				if (rs2 == rd && rvc_compact(rd) && rvc_compact(rs1))
					return (uint16_t)(0x8c01u | (sub << 5) | ((rd - 8u) << 7) | ((rs1 - 8u) << 2));
			}
		} else if (f7 == 32u && f3 == 0u && rs1 == rd && rvc_compact(rd) && rvc_compact(rs2)) {
			return (uint16_t)(0x8c01u | ((rd - 8u) << 7) | ((rs2 - 8u) << 2));
		}
		return 0u;
	}
	case RV_OPW:
		if (f3 == 0u) {
			unsigned f7 = w >> 25;
			unsigned rs2 = (w >> 20) & 31u;
			if (f7 == 0u) {
				if (rs1 == rd && rvc_compact(rd) && rvc_compact(rs2))
					return (uint16_t)(0x9c21u | ((rd - 8u) << 7) | ((rs2 - 8u) << 2));
				if (rs2 == rd && rvc_compact(rd) && rvc_compact(rs1))
					return (uint16_t)(0x9c21u | ((rd - 8u) << 7) | ((rs1 - 8u) << 2));
			} else if (f7 == 32u && rs1 == rd && rvc_compact(rd) && rvc_compact(rs2)) {
				return (uint16_t)(0x9c01u | ((rd - 8u) << 7) | ((rs2 - 8u) << 2));
			}
		}
		return 0u;
	case RV_LOAD:
		if (f3 == 2u || f3 == 3u) {
			unsigned v = (unsigned)rvc_sext12(w >> 20);
			bool word = f3 == 2u;
			if (rs1 == R_SP)
				return rvc_lsp_q2(f3, rd, v, word);
			return rvc_ls_q0(f3, rd, rs1, v, word);
		}
		return 0u;
	case RV_STORE:
		if (f3 == 2u || f3 == 3u) {
			unsigned rs2 = (w >> 20) & 31u;
			unsigned v = (unsigned)rvc_sext12(((w >> 25) << 5) | rd);
			bool word = f3 == 2u;
			if (rs1 == R_SP)
				return rvc_ssp_q2(word ? 6u : 7u, rs2, v, word);
			return rvc_ls_q0(word ? 6u : 7u, rs2, rs1, v, word);
		}
		return 0u;
	case RV_FLOAD:
		if (f3 == 3u) {
			unsigned v = (unsigned)rvc_sext12(w >> 20);
			if (rs1 == R_SP)
				return rvc_lsp_q2(1u, rd, v, false);
			return rvc_ls_q0(1u, rd, rs1, v, false);
		}
		return 0u;
	case RV_FSTORE:
		if (f3 == 3u) {
			unsigned rs2 = (w >> 20) & 31u;
			unsigned v = (unsigned)rvc_sext12(((w >> 25) << 5) | rd);
			if (rs1 == R_SP)
				return rvc_ssp_q2(5u, rs2, v, false);
			return rvc_ls_q0(5u, rs2, rs1, v, false);
		}
		return 0u;
	case RV_JALR:
		if (f3 == 0u && (w >> 20) == 0u && rs1) {
			if (rd == 0u)
				return (uint16_t)(0x8002u | (rs1 << 7));
			if (rd == R_RA)
				return (uint16_t)(0x9002u | (rs1 << 7));
		}
		return 0u;
	default:
		return 0u;
	}
}

static inline bool rvc_needs_align4(uint32_t w) {
	unsigned op = w & 127u;
	if (op == RV_VECTOR || op == 0x77u)
		return true;
	if (op == RV_FLOAD || op == RV_FSTORE) {
		unsigned f3 = (w >> 12) & 7u;
		return f3 == 0u || f3 >= 5u;
	}
	return false;
}

uint32_t rv_rvc_plan(const uint32_t *words, uint32_t word_count, const uint64_t *pin32_bits,
					const uint64_t *align4_bits, uint16_t *comp_out, uint16_t *off_map) {
	uint32_t cur = 0;
	uint32_t last_c = UINT32_MAX;
	for (uint32_t base = 0; base < word_count; base += 64u) {
		uint32_t end = base + 64u < word_count ? base + 64u : word_count;
		uint64_t a_bits = align4_bits ? align4_bits[base >> 6] : 0u;
		uint64_t p_bits = pin32_bits ? pin32_bits[base >> 6] : 0u;
		for (uint32_t i = base; i < end; ++i, a_bits >>= 1, p_bits >>= 1) {
			uint32_t w = words[i];
			unsigned op = w & 127u;
			uint32_t op_bit = (op & 3u) == 3u ? (UINT32_C(1) << (op >> 2)) : 0u;
			if ((a_bits & 1u) || ((op_bit & RVC_ALIGN4_MASK) && rvc_needs_align4(w))) {
				if (cur & 2u) {
					if (last_c != UINT32_MAX) {
						comp_out[last_c] = 0u;
						for (uint32_t k = last_c + 1u; k < i; ++k)
							off_map[k] = (uint16_t)(off_map[k] + 2u);
					}
					cur += 2u;
				}
				last_c = UINT32_MAX;
			}
			off_map[i] = (uint16_t)cur;
			uint16_t c = (!(p_bits & 1u) && (op_bit & RVC_COMP_MASK)) ? rv_try_compress(w) : 0u;
			comp_out[i] = c;
			if (c) {
				last_c = i;
				cur += 2u;
			} else {
				cur += 4u;
			}
		}
	}
	if (cur & 2u)
		cur += 2u;
	off_map[word_count] = (uint16_t)cur;
	return cur;
}

void rv_rvc_emit(const uint32_t *words, uint32_t start_word, uint32_t end_word,
				const uint16_t *comp, const uint16_t *off_map, uint8_t *dst) {
	uint32_t base = off_map[start_word];
	uint8_t *p = dst;
	for (uint32_t i = start_word; i < end_word; ++i) {
		uint32_t want = (uint32_t)off_map[i] - base;
		while ((size_t)(p - dst) < want) {
			uint16_t nop = 0x0001u;
			memcpy(p, &nop, 2u);
			p += 2;
		}
		uint16_t c = comp[i];
		if (c) {
			memcpy(p, &c, 2u);
			p += 2;
		} else {
			uint32_t w = words[i];
			memcpy(p, &w, 4u);
			p += 4;
		}
	}
	uint32_t end_off = (uint32_t)off_map[end_word] - base;
	while ((size_t)(p - dst) < end_off) {
		uint16_t nop = 0x0001u;
		memcpy(p, &nop, 2u);
		p += 2;
	}
}
