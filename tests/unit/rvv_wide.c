#include "test.h"
#include "compile/backend/rv64/rv64.h"
#include "runtime/jit/jit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__riscv) && __riscv_xlen == 64
static unsigned long poison_rvv_upper_lanes(uint8_t byte) {
	/* A nonzero rd requests VLMAX. With rd=rs1=x0 the old vl is reused,
		and changing VLMAX can set vill on real hardware. */
	unsigned long vl;
	__asm__ volatile(
		".option push\n"
		".option arch, +v\n"
		"vsetvli %0, zero, e8, m1, ta, ma\n"
		"vmv.v.x v0, %1\n"  "vmv.v.x v1, %1\n"  "vmv.v.x v2, %1\n"  "vmv.v.x v3, %1\n"
		"vmv.v.x v4, %1\n"  "vmv.v.x v5, %1\n"  "vmv.v.x v6, %1\n"  "vmv.v.x v7, %1\n"
		"vmv.v.x v8, %1\n"  "vmv.v.x v9, %1\n"  "vmv.v.x v10, %1\n" "vmv.v.x v11, %1\n"
		"vmv.v.x v12, %1\n" "vmv.v.x v13, %1\n" "vmv.v.x v14, %1\n" "vmv.v.x v15, %1\n"
		"vmv.v.x v16, %1\n" "vmv.v.x v17, %1\n" "vmv.v.x v18, %1\n" "vmv.v.x v19, %1\n"
		"vmv.v.x v20, %1\n" "vmv.v.x v21, %1\n" "vmv.v.x v22, %1\n" "vmv.v.x v23, %1\n"
		"vmv.v.x v24, %1\n" "vmv.v.x v25, %1\n" "vmv.v.x v26, %1\n" "vmv.v.x v27, %1\n"
		"vmv.v.x v28, %1\n" "vmv.v.x v29, %1\n" "vmv.v.x v30, %1\n" "vmv.v.x v31, %1\n"
		".option pop\n"
		: "=&r"(vl)
		: "r"((unsigned long)byte)
		: "memory");
	return vl;
}

static unsigned long read_rvv_vstart(void) {
	unsigned long v = 0;
	__asm__ volatile(
		".option push\n"
		".option arch, +v\n"
		"csrr %0, 0x008\n"
		".option pop\n"
		: "=r"(v));
	return v;
}
#else
static unsigned long poison_rvv_upper_lanes(uint8_t byte) { (void)byte; return 0; }
static unsigned long read_rvv_vstart(void) { return 0; }
#endif

static void wide_vlen_poison_int_crypto(unsigned vlenb) {
	c64_test_begin("wide-VLEN upper-lane poison across TBL/TBX/EXT/UZP/ZIP/TRN/ADDP/narrow/widen/LDST/crypto");
	const uint32_t prog[] = {
		0x4e020020u, /* tbl v0.16b, {v1.16b}, v2.16b */
		0x4e086083u, /* tbl v3.16b, {v4.16b-v7.16b}, v8.16b */
		0x4e087089u, /* tbx v9.16b, {v4.16b-v7.16b}, v8.16b */
		0x0e08308au, /* tbx v10.8b, {v4.16b-v5.16b}, v8.8b */
		0x6e02382bu, /* ext v11.16b, v1.16b, v2.16b, #7 */
		0x2e02282cu, /* ext v12.8b, v1.8b, v2.8b, #5 */
		0x4e02182du, /* uzp1 v13.16b, v1.16b, v2.16b */
		0x0e02582eu, /* uzp2 v14.8b, v1.8b, v2.8b */
		0x4e82382fu, /* zip1 v15.4s, v1.4s, v2.4s */
		0x0e827830u, /* zip2 v16.2s, v1.2s, v2.2s */
		0x4e422831u, /* trn1 v17.8h, v1.8h, v2.8h */
		0x0e426832u, /* trn2 v18.4h, v1.4h, v2.4h */
		0x4e201833u, /* rev16 v19.16b, v1.16b */
		0x6e600854u, /* rev32 v20.8h, v2.8h */
		0x4ea00875u, /* rev64 v21.4s, v3.4s */
		0x4e22bc36u, /* addp v22.16b, v1.16b, v2.16b */
		0x4ea1bc37u, /* addp v23.4s, v1.4s, v1.4s */
		0x2e22ac38u, /* uminp v24.8b, v1.8b, v2.8b */
		0x2ea1a439u, /* umaxp v25.2s, v1.2s, v1.2s */
		0x4e31b83au, /* addv b26, v1.16b */
		0x2e70a83bu, /* umaxv h27, v1.4h */
		0x6eb1a83cu, /* uminv s28, v1.4s */
		0x2e30383du, /* uaddlv h29, v1.8b */
		0x0e61283eu, /* xtn v30.4h, v1.4s */
		0x4e61285eu, /* xtn2 v30.8h, v2.4s */
		0x0f0d843fu, /* shrn v31.8b, v1.8h, #3 */
		0x4f0b845fu, /* shrn2 v31.16b, v2.8h, #5 */
		0x0e614820u, /* sqxtn v0.4h, v1.4s */
		0x2e612841u, /* sqxtun v1.4h, v2.4s */
		0x2f13a482u, /* ushll v2.4s, v4.4h, #3 */
		0x4f25a4a3u, /* sshll2 v3.2d, v5.4s, #5 */
		0x2e67c0c4u, /* umull v4.4s, v6.4h, v7.4h */
		0x4ea7c0c5u, /* smull2 v5.2d, v6.4s, v7.4s */
		0x2e6710c6u, /* uaddw v6.4s, v6.4s, v7.4h */
		0x6e6610e7u, /* uaddw2 v7.4s, v7.4s, v6.8h */
		0x4c408012u, /* ld2 {v18.16b-v19.16b}, [x0] */
		0x4c008032u, /* st2 {v18.16b-v19.16b}, [x1] */
		0x0c404014u, /* ld3 {v20.8b-v22.8b}, [x0] */
		0x0c004054u, /* st3 {v20.8b-v22.8b}, [x2] */
		0x4c400818u, /* ld4 {v24.4s-v27.4s}, [x0] */
		0x4c000878u, /* st4 {v24.4s-v27.4s}, [x3] */
		0x4e284820u, /* aese v0.16b, v1.16b */
		0x4e286800u, /* aesmc v0.16b, v0.16b */
		0x4e285862u, /* aesd v2.16b, v3.16b */
		0x4e287842u, /* aesimc v2.16b, v2.16b */
		0x5e0640a4u, /* sha256h q4, q5, v6.4s */
		0x5e065085u, /* sha256h2 q5, q4, v6.4s */
		0x5e2828e6u, /* sha256su0 v6.4s, v7.4s */
		0x5e0860e6u, /* sha256su1 v6.4s, v7.4s, v8.4s */
		0x0eebe149u, /* pmull v9.1q, v10.1d, v11.1d */
		0x4eebe14cu, /* pmull2 v12.1q, v10.2d, v11.2d */
		0xd4000001u, /* svc #0 */
	};
	const uint8_t poisons[2] = {0xa5u, 0xffu};
	for (unsigned p = 0; p < 2u; ++p) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
		uint8_t src[128];
		for (unsigned k = 0; k < sizeof(src); ++k)
			src[k] = (uint8_t)(0x11u + k * 7u);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, src, sizeof(src), nullptr) == C64_OK);
		ref->context.x[0] = 0x52000;
		ref->context.x[1] = 0x52100;
		ref->context.x[2] = 0x52200;
		ref->context.x[3] = 0x52300;
		for (unsigned q = 0; q < 32u; ++q)
			ref->context.v[q] = (c64_vector128){
				UINT64_C(0x0102030405060708) + (uint64_t)q * UINT64_C(0x11070305090b0d13),
				UINT64_C(0x8091a2b3c4d5e6f7) ^ ((uint64_t)q * UINT64_C(0x1020304050607080))};
		/* Probe indices across 16/32/64/128-byte boundaries (VLEN=128/256/512/1024). */
		ref->context.v[2] = (c64_vector128){UINT64_C(0x403f201f11100f00),
											UINT64_C(0x5f3007ffc0807f41)};
		ref->context.v[8] = (c64_vector128){UINT64_C(0x403f201f11100f00),
											UINT64_C(0x5f3007ffc0807f41)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_BIASED;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.jit_stats = true;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 128});
		poison_rvv_upper_lanes(poisons[p]);
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 128});
		C64_CHECK(r0.kind == C64_EXIT_SYSCALL && j0.kind == r0.kind && j0.pc.value == r0.pc.value);
		C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		C64_CHECK(ref->context.fpsr == jit->context.fpsr && ref->context.nzcv == jit->context.nzcv);
		uint8_t rmem[0x400], jmem[0x400];
		C64_REQUIRE(c64_vm_read(ref->vm, 0x52000, rmem, sizeof(rmem), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_read(jit->vm, 0x52000, jmem, sizeof(jmem), nullptr) == C64_OK);
		C64_CHECK(!memcmp(rmem, jmem, sizeof(rmem)));
		c64_jit_stats st = c64_engine_jit_stats(jit);
		C64_CHECK(st.compiled_blocks > 0 && st.fallbacks == 0);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	(void)vlenb;
}

static void wide_vlen_poison_fp(void) {
	c64_test_begin("wide-VLEN upper-lane poison across FCVTL/FCVTN, FRINTM, VFCMP and FMLA");
	const uint32_t prog[] = {
		0x0e61796au, /* fcvtl v10.2d, v11.2s */
		0x4e61796cu, /* fcvtl2 v12.2d, v11.4s */
		0x0e61694du, /* fcvtn v13.2s, v10.2d */
		0x4e61698du, /* fcvtn2 v13.4s, v12.2d */
		0x4e2199aeu, /* frintm v14.4s, v13.4s */
		0x0e2199afu, /* frintm v15.2s, v13.2s */
		0x4e2de5d0u, /* fcmeq v16.4s, v14.4s, v13.4s */
		0x2eafe5d1u, /* fcmgt v17.2s, v14.2s, v15.2s */
		0x4e6ccd8au, /* fmla v10.2d, v12.2d, v12.2d */
		0xd4000001u, /* svc #0 */
	};
	const uint8_t poisons[2] = {0xa5u, 0xffu};
	for (unsigned p = 0; p < 2u; ++p) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		/* Finite floats: {1.5f, -2.25f, 3.75f, -0.5f}. */
		ref->context.v[11] = (c64_vector128){UINT64_C(0xc01000003fc00000),
											UINT64_C(0xbf00000040700000)};
		/* Non-zero upper lanes in destinations to verify zeroing/preservation. */
		ref->context.v[13] = (c64_vector128){UINT64_C(0xdeadbeefcafebabe),
											UINT64_C(0x7fc000017f800001)};
		ref->context.v[15] = (c64_vector128){UINT64_C(0x1122334455667788),
											UINT64_C(0x7fc000027fc00003)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_BIASED;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.jit_stats = true;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 32});
		poison_rvv_upper_lanes(poisons[p]);
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 32});
		C64_CHECK(r0.kind == C64_EXIT_SYSCALL && j0.kind == r0.kind && j0.pc.value == r0.pc.value);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		C64_CHECK(ref->context.fpsr == jit->context.fpsr);
		c64_jit_stats st = c64_engine_jit_stats(jit);
		C64_CHECK(st.compiled_blocks > 0 && st.fallbacks == 0);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void wide_vlen_fault_vstart(void) {
	c64_test_begin("partial vector load fault clears vstart even with q_dirty == 0");
	const uint32_t progs[2][2] = {
		{0x4c400000u, 0xd4000001u}, /* ld4 {v0.16b-v3.16b}, [x0]; svc #0 */
		{0x3dc00000u, 0xd4000001u}, /* ldr q0, [x0]; svc #0 */
	};
	const uint64_t offsets[2] = {4096u - 32u, 4096u - 8u};
	for (unsigned k = 0; k < 2u; ++k) {
		c64_engine *ref = c64_test_chain_program(0x40000, progs[k], 2u), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		const uint64_t data = 0x56000;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{data}, {4096}}, 3) == C64_OK);
		ref->context.x[0] = data + offsets[k];
		for (unsigned r = 0; r < 4u; ++r)
			ref->context.v[r] = (c64_vector128){UINT64_C(0x1020304050607080) + r,
												UINT64_C(0x90a0b0c0d0e0f000) + r};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_BIASED;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		poison_rvv_upper_lanes(0xa5u);
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(read_rvv_vstart() == 0);
		C64_CHECK(r0.kind == C64_EXIT_FAULT && j0.kind == C64_EXIT_FAULT);
		C64_CHECK(r0.pc.value == j0.pc.value &&
					r0.fault.address.value == j0.fault.address.value &&
					j0.fault.address.value == data + 4096u);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, 4u * sizeof(ref->context.v[0])));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void wide_vlen_small_mem(unsigned vlenb) {
	c64_test_begin("wide-VLEN inline RVV e8/m4 small-mem (memcpy/memmove/memset/bzero/memcmp)");
	const uint32_t prog[] = {
		0x94000002u, /* 0x40000: bl 0x40008 (thunk target) */
		0xd4000001u, /* 0x40004: svc #0 */
		0xd65f03c0u, /* 0x40008: ret (fallback if thunk skipped) */
	};
	const uint16_t kinds[] = {C64_LIBC_MEMCPY, C64_LIBC_MEMMOVE, C64_LIBC_MEMSET,
								C64_LIBC_BZERO, C64_LIBC_MEMCMP};
	const size_t sizes[] = {0, 1, 7, 8, 15, 16, 31, 32, 63, 64, 65, 127, 128, 129, 192, 255, 256};
	const uint64_t base = 0x60000;
	for (unsigned ki = 0; ki < C64_COUNT(kinds); ++ki) {
		uint16_t kind = kinds[ki];
		c64_engine *jit = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
		C64_REQUIRE(jit);
		jit->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(jit->vm, (c64_guest_range){{base}, {4096}}, 3) == C64_OK);
		c64_vm_register_thunk_pc(jit->vm, 0x40008, kind, false);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_AUTO;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.jit_stats = false;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		for (unsigned si = 0; si < C64_COUNT(sizes); ++si) {
			size_t n = sizes[si];
			uint8_t page[1024];
			for (size_t i = 0; i < sizeof(page); ++i)
				page[i] = (uint8_t)(0x30u + (i * 13u) % 211u);
			if (kind == C64_LIBC_MEMCMP)
				memcpy(page + 512, page + 64, n);
			C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			if (kind == C64_LIBC_MEMCPY || kind == C64_LIBC_MEMMOVE) {
				/* Also test backward overlap (dst = src - 17) on memmove. */
				uint64_t src = base + 512u;
				uint64_t dst = kind == C64_LIBC_MEMMOVE ? src - 17u : base + 64u;
				jit->context.x[0] = dst;
				jit->context.x[1] = src;
				jit->context.x[2] = n;
				poison_rvv_upper_lanes(si & 1u ? 0xffu : 0xa5u);
				c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == dst);
				uint8_t got[1024];
				C64_REQUIRE(c64_vm_read(jit->vm, base, got, sizeof(got), nullptr) == C64_OK);
				memmove(page + (dst - base), page + (src - base), n);
				C64_CHECK(!memcmp(page, got, sizeof(page)));
			} else if (kind == C64_LIBC_MEMSET || kind == C64_LIBC_BZERO) {
				uint64_t dst = base + 64u;
				uint8_t fill = kind == C64_LIBC_BZERO ? 0u : (uint8_t)(0x5au ^ si);
				jit->context.x[0] = dst;
				if (kind == C64_LIBC_BZERO) {
					jit->context.x[1] = n;
				} else {
					jit->context.x[1] = fill;
					jit->context.x[2] = n;
				}
				poison_rvv_upper_lanes(si & 1u ? 0xffu : 0xa5u);
				c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL);
				if (kind == C64_LIBC_MEMSET)
					C64_CHECK(jit->context.x[0] == dst);
				uint8_t got[1024];
				C64_REQUIRE(c64_vm_read(jit->vm, base, got, sizeof(got), nullptr) == C64_OK);
				memset(page + 64u, fill, n);
				C64_CHECK(!memcmp(page, got, sizeof(page)));
			} else {
				/* MEMCMP: first equal (must ignore poisoned upper mask bits), then diff at end & mid. */
				const size_t diffs[4] = {n, 0, n / 2u, n - 1u};
				for (unsigned di = 0; di < 4u; ++di) {
					memcpy(page + 512, page + 64, n);
					/* Deliberately differ immediately AFTER n to catch VL overrun! */
					page[512 + n] = (uint8_t)(page[64 + n] ^ 0xffu);
					int expected = 0;
					if (diffs[di] < n) {
						uint8_t a = page[64 + diffs[di]];
						uint8_t b = (uint8_t)(a ^ 0x41u);
						page[512 + diffs[di]] = b;
						expected = (int)a - (int)b;
					}
					C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
					jit->context = (c64_guest_context){.pc = {0x40000}};
					jit->context.x[0] = base + 64u;
					jit->context.x[1] = base + 512u;
					jit->context.x[2] = n;
					poison_rvv_upper_lanes(di & 1u ? 0xffu : 0xa5u);
					c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
					C64_CHECK(rv.kind == C64_EXIT_SYSCALL);
					int got = (int)(int64_t)jit->context.x[0];
					C64_CHECK((expected == 0 && got == 0) ||
								(expected < 0 && got < 0) ||
								(expected > 0 && got > 0));
				}
			}
		}
		c64_engine_destroy(jit);
	}
	printf("RVV VLEN=%u wide-VLEN poison & e8/m4 small-mem probe passed\n", vlenb * 8u);
}

static void wide_vlen_inline_str(unsigned vlenb) {
	c64_test_begin("wide-VLEN inline RVV e8/m4 string ops (strncmp/strchr/memchr)");
	const uint32_t prog[] = {
		0x94000002u, /* 0x40000: bl 0x40008 (thunk target) */
		0xd4000001u, /* 0x40004: svc #0 */
		0xd65f03c0u, /* 0x40008: ret */
	};
	const uint64_t base = 0x60000;
	const uint16_t kinds[] = {C64_LIBC_STRNCMP, C64_LIBC_STRCHR, C64_LIBC_MEMCHR};
	const size_t lens[] = {0, 1, 7, 15, 16, 31, 32, 63, 64, 129, 256};
	for (unsigned ki = 0; ki < C64_COUNT(kinds); ++ki) {
		uint16_t kind = kinds[ki];
		c64_engine *jit = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
		C64_REQUIRE(jit);
		jit->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(jit->vm, (c64_guest_range){{base}, {4096}}, 3) == C64_OK);
		c64_vm_register_thunk_pc(jit->vm, 0x40008, kind, false);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_AUTO;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.jit_stats = false;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		uint8_t page[1024];
		for (unsigned li = 0; li < C64_COUNT(lens); ++li) {
			size_t n = lens[li];
			memset(page, 'a', sizeof(page));
			if (kind == C64_LIBC_STRNCMP) {
				page[64 + n] = '\0';
				page[512 + n] = '\0';
				/* Case 1: equal up to n (with diff at n+1 when n>0). */
				page[64 + n + 1] = 'x';
				page[512 + n + 1] = 'y';
				C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + 64u;
				jit->context.x[1] = base + 512u;
				jit->context.x[2] = n;
				poison_rvv_upper_lanes(li & 1u ? 0xffu : 0xa5u);
				c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && (int)(int64_t)jit->context.x[0] == 0);
				if (n > 0) {
					/* Case 2: differ at last byte n-1. */
					page[64 + n - 1] = 'b';
					page[512 + n - 1] = 'e';
					C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
					jit->context = (c64_guest_context){.pc = {0x40000}};
					jit->context.x[0] = base + 64u;
					jit->context.x[1] = base + 512u;
					jit->context.x[2] = n;
					poison_rvv_upper_lanes(0x5au);
					rv = c64_engine_run(jit, (c64_budget){false, 0});
					C64_CHECK(rv.kind == C64_EXIT_SYSCALL && (int)(int64_t)jit->context.x[0] < 0);
					/* Case 3: NUL stops before diff at n-1. */
					if (n >= 2) {
						page[64 + n / 2u] = '\0';
						page[512 + n / 2u] = '\0';
						C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) ==
									C64_OK);
						jit->context = (c64_guest_context){.pc = {0x40000}};
						jit->context.x[0] = base + 64u;
						jit->context.x[1] = base + 512u;
						jit->context.x[2] = n;
						poison_rvv_upper_lanes(0xffu);
						rv = c64_engine_run(jit, (c64_budget){false, 0});
						C64_CHECK(rv.kind == C64_EXIT_SYSCALL &&
									(int)(int64_t)jit->context.x[0] == 0);
					}
				}
			} else if (kind == C64_LIBC_STRCHR) {
				page[64 + n] = '\0';
				page[64 + n + 1] = 'Z';
				if (n > 0)
					page[64 + n - 1] = 'Z';
				C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
				/* Search for 'Z' with upper garbage bits (0x15a -> 'Z'). */
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + 64u;
				jit->context.x[1] = 0x100u | (uint64_t)'Z';
				poison_rvv_upper_lanes(0xffu);
				c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
				uint64_t want = n > 0 ? base + 64u + n - 1u : 0u;
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == want);
				/* Search for '\0' (must return pointer to NUL terminator). */
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + 64u;
				jit->context.x[1] = 0u;
				poison_rvv_upper_lanes(0xa5u);
				rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == base + 64u + n);
				/* Search for absent char 'Q' (must return NULL, ignoring post-NUL). */
				page[64 + n + 2] = 'Q';
				C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + 64u;
				jit->context.x[1] = (uint64_t)'Q';
				poison_rvv_upper_lanes(0x5au);
				rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == 0u);
			} else {
				/* MEMCHR: embedded NUL before target, target at n-1, absent target after n. */
				if (n > 1)
					page[64 + n / 2u] = '\0';
				if (n > 0)
					page[64 + n - 1] = 'Z';
				page[64 + n] = 'Q';
				C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + 64u;
				jit->context.x[1] = 0x200u | (uint64_t)'Z';
				jit->context.x[2] = n;
				poison_rvv_upper_lanes(0xffu);
				c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
				uint64_t want = n > 0 ? base + 64u + n - 1u : 0u;
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == want);
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + 64u;
				jit->context.x[1] = (uint64_t)'Q';
				jit->context.x[2] = n;
				poison_rvv_upper_lanes(0xa5u);
				rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == 0u);
			}
		}
		c64_engine_destroy(jit);
	}
	printf("RVV VLEN=%u wide-VLEN inline string probe passed\n", vlenb * 8u);
}

static void wide_vlen_bulk_thunk_mem(unsigned vlenb) {
	c64_test_begin("wide-VLEN bulk RVV e8/m8 C thunks (memcpy/memmove/memset/bzero/memcmp)");
	const uint32_t prog[] = {
		0x94000002u, /* 0x40000: bl 0x40008 (thunk target) */
		0xd4000001u, /* 0x40004: svc #0 */
		0xd65f03c0u, /* 0x40008: ret */
	};
	const uint16_t kinds[] = {C64_LIBC_MEMCPY, C64_LIBC_MEMMOVE, C64_LIBC_MEMSET,
								C64_LIBC_BZERO, C64_LIBC_MEMCMP};
	const size_t sizes[] = {64, 65, 255, 256, 257, 4096, 5123, 12289};
	const uint64_t base = 0x60000;
	const size_t buf_len = 32768u;
	uint8_t *ref = malloc(buf_len);
	uint8_t *got = malloc(buf_len);
	C64_REQUIRE(ref && got);
	for (unsigned ki = 0; ki < C64_COUNT(kinds); ++ki) {
		uint16_t kind = kinds[ki];
		c64_engine *jit = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
		C64_REQUIRE(jit);
		jit->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(jit->vm, (c64_guest_range){{base}, {buf_len}}, 3) == C64_OK);
		c64_vm_register_thunk_pc(jit->vm, 0x40008, kind, false);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_AUTO;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.jit_stats = false;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		for (unsigned si = 0; si < C64_COUNT(sizes); ++si) {
			size_t n = sizes[si];
			for (size_t i = 0; i < buf_len; ++i)
				ref[i] = (uint8_t)(0x21u + (i * 29u + si * 7u) % 223u);
			if (kind == C64_LIBC_MEMCPY) {
				/* Force cross-page copy (offset 4093 -> spans page boundary for all n >= 64). */
				size_t src_off = 4093u;
				size_t dst_off = 16387u;
				C64_REQUIRE(c64_vm_write(jit->vm, base, ref, buf_len, nullptr) == C64_OK);
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + dst_off;
				jit->context.x[1] = base + src_off;
				jit->context.x[2] = n;
				poison_rvv_upper_lanes(si & 1u ? 0xffu : 0xa5u);
				c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == base + dst_off);
				C64_REQUIRE(c64_vm_read(jit->vm, base, got, buf_len, nullptr) == C64_OK);
				memcpy(ref + dst_off, ref + src_off, n);
				C64_CHECK(!memcmp(ref, got, buf_len));
			} else if (kind == C64_LIBC_MEMMOVE) {
				/* Test backward overlap (+1, +17) and forward overlap (-17) across page boundary. */
				const int deltas[3] = {1, 17, -17};
				for (unsigned di = 0; di < 3u; ++di) {
					for (size_t i = 0; i < buf_len; ++i)
						ref[i] = (uint8_t)(0x11u + (i * 31u + di * 13u) % 229u);
					size_t src_off = 4093u;
					size_t dst_off = (size_t)((ptrdiff_t)src_off + deltas[di]);
					C64_REQUIRE(c64_vm_write(jit->vm, base, ref, buf_len, nullptr) == C64_OK);
					jit->context = (c64_guest_context){.pc = {0x40000}};
					jit->context.x[0] = base + dst_off;
					jit->context.x[1] = base + src_off;
					jit->context.x[2] = n;
					poison_rvv_upper_lanes(di & 1u ? 0x5au : 0xffu);
					c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
					C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == base + dst_off);
					C64_REQUIRE(c64_vm_read(jit->vm, base, got, buf_len, nullptr) == C64_OK);
					memmove(ref + dst_off, ref + src_off, n);
					C64_CHECK(!memcmp(ref, got, buf_len));
				}
			} else if (kind == C64_LIBC_MEMSET || kind == C64_LIBC_BZERO) {
				size_t dst_off = 4093u;
				uint8_t fill = kind == C64_LIBC_BZERO ? 0u : (uint8_t)(0x63u ^ si);
				C64_REQUIRE(c64_vm_write(jit->vm, base, ref, buf_len, nullptr) == C64_OK);
				jit->context = (c64_guest_context){.pc = {0x40000}};
				jit->context.x[0] = base + dst_off;
				if (kind == C64_LIBC_BZERO) {
					jit->context.x[1] = n;
				} else {
					jit->context.x[1] = fill;
					jit->context.x[2] = n;
				}
				poison_rvv_upper_lanes(si & 1u ? 0xffu : 0xa5u);
				c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL);
				if (kind == C64_LIBC_MEMSET)
					C64_CHECK(jit->context.x[0] == base + dst_off);
				C64_REQUIRE(c64_vm_read(jit->vm, base, got, buf_len, nullptr) == C64_OK);
				memset(ref + dst_off, fill, n);
				C64_CHECK(!memcmp(ref, got, buf_len));
			} else {
				size_t a_off = 4093u;
				size_t b_off = 16387u;
				const size_t diffs[4] = {n, 0, n / 2u, n - 1u};
				for (unsigned di = 0; di < 4u; ++di) {
					memcpy(ref + b_off, ref + a_off, n);
					ref[b_off + n] = (uint8_t)(ref[a_off + n] ^ 0xffu);
					int expected = 0;
					if (diffs[di] < n) {
						uint8_t a = ref[a_off + diffs[di]];
						uint8_t b = (uint8_t)(a ^ 0x37u);
						ref[b_off + diffs[di]] = b;
						expected = (int)a - (int)b;
					}
					C64_REQUIRE(c64_vm_write(jit->vm, base, ref, buf_len, nullptr) == C64_OK);
					jit->context = (c64_guest_context){.pc = {0x40000}};
					jit->context.x[0] = base + a_off;
					jit->context.x[1] = base + b_off;
					jit->context.x[2] = n;
					poison_rvv_upper_lanes(di & 1u ? 0xffu : 0xa5u);
					c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
					C64_CHECK(rv.kind == C64_EXIT_SYSCALL);
					int res = (int)(int64_t)jit->context.x[0];
					C64_CHECK((expected == 0 && res == 0) ||
								(expected < 0 && res < 0) ||
								(expected > 0 && res > 0));
				}
			}
		}
		c64_engine_destroy(jit);
	}
	free(ref);
	free(got);
	printf("RVV VLEN=%u wide-VLEN bulk e8/m8 C-thunk probe passed\n", vlenb * 8u);
}

void c64_test_rvv_wide(unsigned vlenb) {
#if defined(__riscv) && __riscv_xlen == 64
	c64_test_begin("wide-VLEN poison fills all bytes after a short vector operation");
	__asm__ volatile(".option push\n.option arch, +v\nvsetivli zero, 1, e32, m1, ta, ma\n.option pop" ::: "memory");
	C64_REQUIRE(poison_rvv_upper_lanes(0xa5u) == vlenb);
#endif
	wide_vlen_poison_int_crypto(vlenb);
	wide_vlen_poison_fp();
	wide_vlen_fault_vstart();
	wide_vlen_small_mem(vlenb);
	wide_vlen_inline_str(vlenb);
	wide_vlen_bulk_thunk_mem(vlenb);
}
