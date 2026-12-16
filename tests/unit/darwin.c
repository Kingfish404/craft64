#define _GNU_SOURCE
#include "test.h"
#include "core/base/endian.h"
#include "craft64/craft64.h"
#include "os/darwin/libsystem.h"
#include "os/format/elf/elf.h"
#include "os/linux/calls.h"
#include "os/format/macho/macho.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static void store_be32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static size_t build_minimal_macho(uint8_t *buf, size_t cap, uint32_t cpusubtype, uint32_t platform,
								const uint32_t *code, size_t nwords, uint32_t extra_cmd,
								uint32_t extra_val) {
	const uint32_t text_off = 0x400u;
	const uint32_t seg_sz = 0x4000u;
	if (cap < seg_sz)
		return 0;
	memset(buf, 0, seg_sz);
	uint32_t ncmds = 4u + (extra_cmd ? 1u : 0u);
	uint32_t sizeofcmds = 72u + 72u + 24u + 24u;
	if (extra_cmd == C64_LC_ENCRYPTION_INFO_64)
		sizeofcmds += 24u;
	else if (extra_cmd == C64_LC_DYLD_INFO_ONLY)
		sizeofcmds += 48u;
	else if (extra_cmd == C64_LC_LOAD_DYLIB || extra_cmd == (C64_LC_REQ_DYLD | 0x7fu))
		sizeofcmds += 24u;

	c64_store_le32(buf + 0, C64_MH_MAGIC_64);
	c64_store_le32(buf + 4, C64_CPU_TYPE_ARM64);
	c64_store_le32(buf + 8, cpusubtype);
	c64_store_le32(buf + 12, C64_MH_EXECUTE);
	c64_store_le32(buf + 16, ncmds);
	c64_store_le32(buf + 20, sizeofcmds);

	size_t off = 32u;
	/* LC_SEGMENT_64 __PAGEZERO */
	c64_store_le32(buf + off + 0, C64_LC_SEGMENT_64);
	c64_store_le32(buf + off + 4, 72u);
	memcpy(buf + off + 8, "__PAGEZERO", 10);
	c64_store_le64(buf + off + 24, 0);
	c64_store_le64(buf + off + 32, UINT64_C(0x100000000));
	off += 72u;

	/* LC_SEGMENT_64 __TEXT */
	c64_store_le32(buf + off + 0, C64_LC_SEGMENT_64);
	c64_store_le32(buf + off + 4, 72u);
	memcpy(buf + off + 8, "__TEXT", 6);
	c64_store_le64(buf + off + 24, UINT64_C(0x100000000));
	c64_store_le64(buf + off + 32, seg_sz);
	c64_store_le64(buf + off + 40, 0);
	c64_store_le64(buf + off + 48, seg_sz);
	c64_store_le32(buf + off + 56, 5u);
	c64_store_le32(buf + off + 60, 5u);
	off += 72u;

	/* LC_MAIN */
	c64_store_le32(buf + off + 0, C64_LC_MAIN);
	c64_store_le32(buf + off + 4, 24u);
	c64_store_le64(buf + off + 8, text_off);
	off += 24u;

	/* LC_BUILD_VERSION */
	c64_store_le32(buf + off + 0, C64_LC_BUILD_VERSION);
	c64_store_le32(buf + off + 4, 24u);
	c64_store_le32(buf + off + 8, platform);
	c64_store_le32(buf + off + 12, 0x000e0000u);
	c64_store_le32(buf + off + 16, 0x000e0000u);
	off += 24u;

	if (extra_cmd == C64_LC_ENCRYPTION_INFO_64) {
		c64_store_le32(buf + off + 0, C64_LC_ENCRYPTION_INFO_64);
		c64_store_le32(buf + off + 4, 24u);
		c64_store_le32(buf + off + 16, extra_val); /* cryptid */
	} else if (extra_cmd == C64_LC_DYLD_INFO_ONLY) {
		c64_store_le32(buf + off + 0, C64_LC_DYLD_INFO_ONLY);
		c64_store_le32(buf + off + 4, 48u);
		c64_store_le32(buf + off + 12, extra_val); /* rebase_size */
	} else if (extra_cmd == C64_LC_LOAD_DYLIB || extra_cmd == (C64_LC_REQ_DYLD | 0x7fu)) {
		c64_store_le32(buf + off + 0, extra_cmd);
		c64_store_le32(buf + off + 4, 24u);
	}

	for (size_t i = 0; i < nwords; ++i)
		c64_store_le32(buf + text_off + i * 4u, code[i]);
	return seg_sz;
}

typedef struct {
	char buf[256];
	size_t len;
} capture_sink;

static size_t capture_cb(void *opaque, unsigned fd, c64_byte_span bytes) {
	(void)fd;
	capture_sink *s = opaque;
	size_t avail = sizeof(s->buf) - 1u - s->len;
	size_t take = bytes.size < avail ? bytes.size : avail;
	if (take) {
		memcpy(s->buf + s->len, bytes.data, take);
		s->len += take;
		s->buf[s->len] = '\0';
	}
	return bytes.size;
}

static void test_macho_parse_positive_and_negative(void) {
	c64_test_begin("macho-parse-positive-negative");
	uint8_t *img = malloc(0x4000u);
	C64_REQUIRE(img != nullptr);
	const uint32_t exit0[] = {
		0xd2800000u, /* mov x0, #0 */
		0xd2800030u, /* mov x16, #1 (exit) */
		0xd4001001u, /* svc #0x80 */
	};
	size_t sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 1u, exit0, 3, 0, 0);
	C64_REQUIRE(sz == 0x4000u);
	C64_CHECK(c64_macho_is_file((c64_byte_span){img, sz}));

	c64_macho_plan plan;
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_OK);
	C64_CHECK(plan.platform == C64_DARWIN_PLATFORM_MACOS);
	C64_CHECK(!plan.is_arm64e);

	/* iOS platform + arm64e + empty LC_DYLD_INFO_ONLY */
	sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64E, 2u, exit0, 3,
							C64_LC_DYLD_INFO_ONLY, 0u);
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_OK);
	C64_CHECK(plan.platform == C64_DARWIN_PLATFORM_IOS);
	C64_CHECK(plan.is_arm64e);

	/* Negative: non-empty LC_DYLD_INFO_ONLY */
	sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64E, 1u, exit0, 3,
							C64_LC_DYLD_INFO_ONLY, 16u);
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_ERR_UNSUPPORTED);

	/* Negative: cryptid != 0 */
	sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 2u, exit0, 3,
							C64_LC_ENCRYPTION_INFO_64, 1u);
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_ERR_UNSUPPORTED);

	/* Negative: LC_LOAD_DYLIB */
	sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 1u, exit0, 3,
							C64_LC_LOAD_DYLIB, 0u);
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_ERR_UNSUPPORTED);

	/* Negative: unknown LC_REQ_DYLD */
	sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 1u, exit0, 3,
							C64_LC_REQ_DYLD | 0x7fu, 0u);
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_ERR_UNSUPPORTED);

	/* Negative: truncated / corrupt cmdsize */
	sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 1u, exit0, 3, 0, 0);
	c64_store_le32(img + 36, 73u); /* unaligned cmdsize */
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_ERR_FORMAT);

	/* Negative: overlapping segments */
	sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 1u, exit0, 3, 0, 0);
	c64_store_le64(img + 32 + 72 + 24, UINT64_C(0x80000000)); /* __TEXT overlaps __PAGEZERO */
	C64_CHECK(c64_macho_parse((c64_byte_span){img, sz}, &plan) == C64_ERR_FORMAT);

	/* Fat/Universal Mach-O preferring ARM64_ALL over x86_64 and ARM64E */
	size_t fat_sz = 0x1000u + 2u * 0x4000u;
	uint8_t *fat = calloc(1, fat_sz);
	C64_REQUIRE(fat != nullptr);
	store_be32(fat + 0, C64_FAT_MAGIC);
	store_be32(fat + 4, 2u);
	/* Slice 0: ARM64E at 0x1000 */
	store_be32(fat + 8, C64_CPU_TYPE_ARM64);
	store_be32(fat + 12, C64_CPU_SUBTYPE_ARM64E);
	store_be32(fat + 16, 0x1000u);
	store_be32(fat + 20, 0x4000u);
	build_minimal_macho(fat + 0x1000u, 0x4000u, C64_CPU_SUBTYPE_ARM64E, 1u, exit0, 3, 0, 0);
	/* Slice 1: ARM64_ALL at 0x5000 */
	store_be32(fat + 28, C64_CPU_TYPE_ARM64);
	store_be32(fat + 32, C64_CPU_SUBTYPE_ARM64_ALL);
	store_be32(fat + 36, 0x5000u);
	store_be32(fat + 40, 0x4000u);
	build_minimal_macho(fat + 0x5000u, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 2u, exit0, 3, 0, 0);
	C64_CHECK(c64_macho_is_file((c64_byte_span){fat, fat_sz}));
	C64_CHECK(c64_macho_parse((c64_byte_span){fat, fat_sz}, &plan) == C64_OK);
	C64_CHECK(!plan.is_arm64e);
	C64_CHECK(plan.platform == C64_DARWIN_PLATFORM_IOS);

	/* Fat with no ARM64 slice -> unsupported */
	store_be32(fat + 8, 0x01000007u); /* x86_64 */
	store_be32(fat + 28, 0x01000007u);
	C64_CHECK(c64_macho_parse((c64_byte_span){fat, fat_sz}, &plan) == C64_ERR_UNSUPPORTED);

	free(fat);
	free(img);
}

static void test_darwin_vm_commpage_and_syscalls(void) {
	c64_test_begin("darwin-vm-commpage-syscalls");
	uint8_t *img = malloc(0x4000u);
	C64_REQUIRE(img != nullptr);
	/* Program:
		- EBADF check: write(99, sp, 1) -> carry=1, x0=9
		- MD trap thread_set_tsd_base(0x1ff400083) -> mrs x20, tpidrro_el0 == 0x1ff400080
		- Commpage read at 0xfffffc01e -> version >= 13
		- Mach task_self_trap (-28) -> x0 != 0
		- SYS_syscall=0 indirect getpid (20) -> x0 == 4242
		- exit(0)
	*/
	const uint32_t code[] = {
		/* write(99, sp, 1) -> expect C=1, x0=9 */
		0xd2800c60u, /* mov x0, #99 */
		0x910003e1u, /* mov x1, sp */
		0xd2800022u, /* mov x2, #1 */
		0xd2800090u, /* mov x16, #4 */
		0xd4001001u, /* svc #0x80 */
		0x540004c3u, /* b.cc fail (+38 insns) */
		0xf100241fu, /* cmp x0, #9 */
		0x54000481u, /* b.ne fail */
		/* thread_set_tsd_base(0x1ff400083) -> masked to 8-byte alignment */
		0xd2801060u, /* mov x0, #0x83 */
		0xf2a80000u, /* movk x0, #0x4000, lsl #16 */
		0xf2c03fe0u, /* movk x0, #0x1ff, lsl #32 */
		0xd2a00010u, /* mov x16, #0x00000000 (placeholder overwritten below) */
		0xd2c00010u, /* mov x16, #0 */
		0xf2a00010u, /* movk x16, #0, lsl #16 */
		0xd4001001u, /* svc #0x80 */
		0xd53bd074u, /* mrs x20, tpidrro_el0 */
		0x91000280u, /* mov x0, x20 */
		0xd1020281u, /* sub x1, x20, #0x80 */
		0x92400a82u, /* and x2, x20, #7 */
		0xb5000302u, /* cbnz x2, fail */
		/* commpage read at 0x0000000fffffc01e */
		0xd29803c3u, /* mov x3, #0xc01e */
		0xf2bfffe3u, /* movk x3, #0xffff, lsl #16 */
		0xf2c001e3u, /* movk x3, #0x000f, lsl #32 */
		0x79400064u, /* ldrh w4, [x3] */
		0x7100349fu, /* cmp w4, #13 */
		0x5400024bu, /* b.lt fail */
		/* Mach trap task_self_trap (-28 = ~27) */
		0x92800370u, /* mov x16, #-28 */
		0xd4001001u, /* svc #0x80 */
		0xb40001e0u, /* cbz x0, fail */
		/* SYS_syscall=0 indirect getpid (20) */
		0xd2800280u, /* mov x0, #20 */
		0xd2800010u, /* mov x16, #0 */
		0xd4001001u, /* svc #0x80 */
		0x54000162u, /* b.cs fail */
		0xd2821245u, /* mov x5, #4242 */
		0xeb05001fu, /* cmp x0, x5 */
		0x54000101u, /* b.ne fail */
		/* write(1, "OK", 2) from stack */
		0xd28969e6u, /* mov x6, #0x4b4f ("OK") */
		0xf90003e6u, /* str x6, [sp] */
		0xd2800020u, /* mov x0, #1 */
		0x910003e1u, /* mov x1, sp */
		0xd2800042u, /* mov x2, #2 */
		0xd2800090u, /* mov x16, #4 */
		0xd4001001u, /* svc #0x80 */
		/* exit(0) */
		0xd2800000u, /* mov x0, #0 */
		0xd2800030u, /* mov x16, #1 */
		0xd4001001u, /* svc #0x80 */
		/* fail: exit(77) */
		0xd28009a0u, /* mov x0, #77 */
		0xd2800030u, /* mov x16, #1 */
		0xd4001001u, /* svc #0x80 */
	};
	/* Patch x16 = 0x80000000 at indices 11..13: mov x16, #0x8000, lsl #16 */
	uint32_t patched[C64_COUNT(code)];
	memcpy(patched, code, sizeof(code));
	patched[11] = 0xd2b00010u; /* mov x16, #0x8000, lsl #16 -> 0x80000000 */
	patched[12] = 0xd503201fu; /* nop */
	patched[13] = 0xd503201fu; /* nop */
	/* Recompute fail label branches cleanly to index 46 */
	size_t fail_idx = 46u;
	size_t br_idx[] = {5u, 7u, 19u, 25u, 28u, 32u, 35u};
	for (size_t i = 0; i < C64_COUNT(br_idx); ++i) {
		int32_t delta = (int32_t)(fail_idx - br_idx[i]);
		patched[br_idx[i]] =
			(patched[br_idx[i]] & ~0x00ffffe0u) | (((uint32_t)delta & 0x7ffffu) << 5);
	}

	size_t sz = build_minimal_macho(img, 0x4000u, C64_CPU_SUBTYPE_ARM64_ALL, 1u, patched,
									C64_COUNT(patched), 0, 0);
	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;

	for (int mode = 0; mode < 2; ++mode) {
		c64_engine *eng = nullptr;
		C64_REQUIRE(c64_engine_create(&profile, &eng) == C64_OK);
		if (mode == 1) {
			c64_run_config rc = c64_run_config_default();
			rc.engine = C64_ENGINE_AUTO;
			C64_REQUIRE(c64_engine_configure(eng, &rc) == C64_OK);
		}
		c64_macho_info info = {0};
		c64_darwin_register_macho_hooks();
		C64_REQUIRE(c64_macho_load(c64_engine_memory(eng), (c64_byte_span){img, sz}, &info) ==
					C64_OK);

		/* Verify 16 KiB logical Darwin page boundary */
		c64_vm *vm = c64_engine_memory(eng);
		C64_CHECK(c64_darwin_vm_map(vm, UINT64_C(0x130000000), C64_DARWIN_PAGE_SIZE,
									C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		uint8_t byte = 0x5au;
		C64_CHECK(c64_vm_write(vm, UINT64_C(0x130003fff), &byte, 1, nullptr) == C64_OK);
		C64_CHECK(c64_vm_read(vm, UINT64_C(0x130004000), &byte, 1, nullptr) != C64_OK);
		C64_CHECK(c64_darwin_vm_unmap(vm, UINT64_C(0x130000000), C64_DARWIN_PAGE_SIZE) == C64_OK);

		capture_sink sink = {0};
		c64_darwin_config dcfg = {
			.pid = 4242u,
			.services = {.output = capture_cb, .opaque = &sink},
		};
		c64_report_view view = {0};
		C64_CHECK(c64_darwin_run(eng, &info, &dcfg, &view) == C64_OK);
		C64_CHECK(view.kind == C64_EXIT_PROCESS);
		C64_CHECK(view.process_status == 0);
		C64_CHECK(sink.len == 2 && memcmp(sink.buf, "OK", 2) == 0);
		c64_engine_destroy(eng);
	}
	free(img);
}

static void test_arm64e_pac_stripping_differential(void) {
	c64_test_begin("arm64e-pac-stripping-differential");
	/* Program tests:
		- xpacd / xpaci / pacia / autia / pacda / autda / pacga
		- ldraa (non-writeback & pre-index writeback + negative offset)
		- blraaz + retab
	*/
	const uint64_t code_base = 0x10000u;
	const uint64_t data_base = 0x20000u;
	const uint32_t prog[] = {
		/* x0 = data_base | (0x2a << 48) */
		0xd2800000u, /* mov x0, #0 */
		0xf2a00040u, /* movk x0, #2, lsl #16 -> 0x20000 */
		0xf2e00540u, /* movk x0, #0x2a, lsl #48 */
		/* ldraa x1, [x0, #16]! -> strips PAC, loads [0x20010], writes back x0=0x20010 */
		0xf8202c01u, /* ldraa x1, [x0, #0x10]! */
		/* ldrab x2, [x0, #-16] -> loads [0x20000] */
		0xf8ffe402u, /* ldrab x2, [x0, #-0x10] */
		/* x3 = 0x10028 | (0x1f << 48) -> tagged callee PC */
		0xd2900503u, /* mov x3, #0x8028 (overwritten below) */
		0xf2a00023u, /* movk x3, #1, lsl #16 */
		0xf2e003e3u, /* movk x3, #0x1f, lsl #48 */
		/* blraaz x3 -> strips PAC, sets x30 = next, jumps to callee */
		0xd63f087fu, /* blraaz x3 */
		/* brk #0 */
		0xd4200000u,
		/* callee at +0x28: pacibsp, add x4, x1, x2, orr x30 tag, retab */
		0xd503237fu, /* pacibsp */
		0x8b020024u, /* add x4, x1, x2 */
		0xf2e007deu, /* movk x30, #0x3e, lsl #48 */
		0xd65f0fffu, /* retab */
	};
	uint32_t patched[C64_COUNT(prog)];
	memcpy(patched, prog, sizeof(prog));
	patched[5] = 0xd2800503u; /* mov x3, #0x28 -> with movk #1,lsl#16 => 0x10028 */

	c64_guest_context results[2];
	c64_guest_profile profile = c64_profile_default();
	for (int mode = 0; mode < 2; ++mode) {
		c64_engine *eng = nullptr;
		C64_REQUIRE(c64_engine_create(&profile, &eng) == C64_OK);
		if (mode == 1) {
			c64_run_config rc = c64_run_config_default();
			rc.engine = C64_ENGINE_AUTO;
			C64_REQUIRE(c64_engine_configure(eng, &rc) == C64_OK);
		}
		c64_vm *vm = c64_engine_memory(eng);
		C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_REQUIRE(c64_vm_write(vm, code_base, patched, sizeof(patched), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_protect(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
									C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
		C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{data_base}, {C64_PAGE_SIZE}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		uint64_t v0 = 0x1000u, v1 = 0x2345u;
		C64_REQUIRE(c64_vm_write(vm, data_base + 0, &v0, 8, nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_write(vm, data_base + 16, &v1, 8, nullptr) == C64_OK);

		c64_guest_context *ctx = c64_engine_context(eng);
		C64_REQUIRE(c64_context_init(ctx, (c64_guest_pc){code_base}) == C64_OK);
		c64_report_view rv = c64_engine_run(eng, (c64_budget){.present = true, .instructions = 100});
		C64_CHECK(rv.kind == C64_EXIT_BREAKPOINT);
		results[mode] = *ctx;
		C64_CHECK(ctx->x[0] == data_base + 16u);
		C64_CHECK(ctx->x[1] == v1);
		C64_CHECK(ctx->x[2] == v0);
		C64_CHECK(ctx->x[4] == v0 + v1);
		c64_engine_destroy(eng);
	}
	C64_CHECK(results[0].x[0] == results[1].x[0]);
	C64_CHECK(results[0].x[1] == results[1].x[1]);
	C64_CHECK(results[0].x[2] == results[1].x[2]);
	C64_CHECK(results[0].x[4] == results[1].x[4]);
}

typedef struct {
	c64_engine *eng;
	uint64_t inner_pc;
	uint64_t sentinel_pc;
	unsigned nested_calls;
} reentrant_state;

static bool reentrant_on_exit(void *opaque, c64_engine *eng, const c64_report_view *ev) {
	reentrant_state *rs = opaque;
	if (ev->kind != C64_EXIT_SYSCALL || ev->svc_immediate != 7u)
		return false;
	++rs->nested_calls;
	c64_guest_context *c = c64_engine_context(eng);
	c64_call_frame inner = {.sentinel_pc = rs->sentinel_pc};
	inner.x[0] = c->x[0];
	inner.x[1] = 100u;
	c64_report_view out = {0};
	if (c64_engine_call(eng, (c64_guest_pc){rs->inner_pc}, &inner, &out) != C64_OK ||
		out.kind != C64_EXIT_BLOCK)
		return false;
	c->x[0] = inner.x[0];
	return true;
}

static void test_engine_call_reentrant(void) {
	c64_test_begin("engine-call-reentrant");
	const uint64_t code_base = 0x10000u;
	const uint64_t stack_base = 0x30000u;
	const uint64_t sentinel = code_base + 0x100u;
	/* outer(x0, x1, stack[0]): x0 = x0 + x1 + stack[0]; svc #7 (re-enters inner(x0, 100)); ret */
	const uint32_t outer[] = {
		0x8b010000u, /* add x0, x0, x1 */
		0xf94003e2u, /* ldr x2, [sp] */
		0x8b020000u, /* add x0, x0, x2 */
		0xd40000e1u, /* svc #7 */
		0xd65f03c0u, /* ret */
	};
	/* inner(x0, x1): x0 = x0 + x1; ret */
	const uint32_t inner[] = {
		0x8b010000u, /* add x0, x0, x1 */
		0xd65f03c0u, /* ret */
	};
	c64_guest_profile profile = c64_profile_default();
	c64_engine *eng = nullptr;
	C64_REQUIRE(c64_engine_create(&profile, &eng) == C64_OK);
	c64_vm *vm = c64_engine_memory(eng);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, code_base, outer, sizeof(outer), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, code_base + 0x40u, inner, sizeof(inner), nullptr) == C64_OK);
	uint32_t brk0 = 0xd4200000u;
	C64_REQUIRE(c64_vm_write(vm, sentinel, &brk0, 4, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
								C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{stack_base}, {C64_PAGE_SIZE}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);

	c64_guest_context *ctx = c64_engine_context(eng);
	C64_REQUIRE(c64_context_init(ctx, (c64_guest_pc){code_base}) == C64_OK);
	ctx->sp = stack_base + C64_PAGE_SIZE - 16u;
	ctx->x[19] = UINT64_C(0xdeadbeefcafebabe);

	uint64_t stack_arg = 50u;
	reentrant_state rs = {eng, code_base + 0x40u, sentinel, 0};
	c64_call_frame frame = {
		.stack_args = &stack_arg,
		.stack_bytes = sizeof(stack_arg),
		.sentinel_pc = sentinel,
		.on_exit = reentrant_on_exit,
		.opaque = &rs,
	};
	frame.x[0] = 10u;
	frame.x[1] = 20u;
	c64_report_view out = {0};
	C64_CHECK(c64_engine_call(eng, (c64_guest_pc){code_base}, &frame, &out) == C64_OK);
	C64_CHECK(out.kind == C64_EXIT_BLOCK);
	C64_CHECK(rs.nested_calls == 1u);
	C64_CHECK(frame.x[0] == 180u); /* (10 + 20 + 50) + 100 */
	C64_CHECK(ctx->x[19] == UINT64_C(0xdeadbeefcafebabe));
	C64_CHECK(ctx->sp == stack_base + C64_PAGE_SIZE - 16u);
	c64_engine_destroy(eng);
}

typedef struct {
	c64_engine *parent;
	uint64_t code_base;
	uint64_t data_base;
	uint64_t tls_val;
	uint64_t observed_tls;
	bool ok;
} attach_worker_arg;

static void *attach_worker(void *arg) {
	attach_worker_arg *a = arg;
	c64_engine *child = nullptr;
	if (c64_engine_attach_thread(a->parent, &child) != C64_OK)
		return nullptr;
	c64_guest_context *ctx = c64_engine_context(child);
	if (c64_context_init(ctx, (c64_guest_pc){a->code_base}) == C64_OK) {
		ctx->x[0] = a->data_base;
		ctx->x[1] = 200u;
		ctx->tpidrro_el0 = a->tls_val;
		c64_report_view rv = c64_engine_run(child, (c64_budget){.present = true, .instructions = 5000});
		a->observed_tls = ctx->x[3];
		a->ok = rv.kind == C64_EXIT_BREAKPOINT && a->observed_tls == a->tls_val;
	}
	c64_engine_destroy(child);
	return nullptr;
}

static void test_engine_attach_thread_mt(void) {
	c64_test_begin("engine-attach-thread-mt");
	const uint64_t code_base = 0x10000u;
	const uint64_t data_base = 0x20000u;
	/* Loop x1 times: ldaddal x2, xzr, [x0]; sub x1, x1, #1; cbnz x1, -8; mrs x3, tpidrro_el0; brk #0 */
	const uint32_t prog[] = {
		0xd2800022u, /* mov x2, #1 */
		0xf8e2001fu, /* ldaddal x2, xzr, [x0] */
		0xd1000421u, /* sub x1, x1, #1 */
		0xb5ffffc1u, /* cbnz x1, -8 */
		0xd53bd063u, /* mrs x3, tpidrro_el0 */
		0xd4200000u, /* brk #0 */
	};
	c64_guest_profile profile = c64_profile_default();
	c64_engine *parent = nullptr;
	C64_REQUIRE(c64_engine_create(&profile, &parent) == C64_OK);
	c64_vm *vm = c64_engine_memory(parent);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, code_base, prog, sizeof(prog), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
								C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{data_base}, {C64_PAGE_SIZE}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);

	pthread_t tids[2];
	attach_worker_arg args[2] = {
		{parent, code_base, data_base, UINT64_C(0x11110000), 0, false},
		{parent, code_base, data_base, UINT64_C(0x22220000), 0, false},
	};
	C64_REQUIRE(pthread_create(&tids[0], nullptr, attach_worker, &args[0]) == 0);
	C64_REQUIRE(pthread_create(&tids[1], nullptr, attach_worker, &args[1]) == 0);
	pthread_join(tids[0], nullptr);
	pthread_join(tids[1], nullptr);

	uint64_t total = 0;
	C64_CHECK(c64_vm_read(vm, data_base, &total, sizeof(total), nullptr) == C64_OK);
	C64_CHECK(args[0].ok && args[1].ok);
	C64_CHECK(total == 400u);
	c64_engine_destroy(parent);
}

static void test_hwcap_baseline_cpuid(void) {
	c64_test_begin("hwcap-baseline-cpuid");
	const uint64_t code_base = 0x10000u;
	/* mrs x0, ID_AA64PFR0_EL1 (S3_0_C0_C4_0 = 0xd5380400); mrs x1, ID_AA64ISAR2_EL1 (0xd5380641); brk #0 */
	const uint32_t prog[] = {
		0xd5380400u, /* mrs x0, id_aa64pfr0_el1 */
		0xd5380641u, /* mrs x1, id_aa64isar2_el1 */
		0xd4200000u, /* brk #0 */
	};
	c64_guest_profile profile = c64_profile_default();
	c64_engine *eng = nullptr;
	C64_REQUIRE(c64_engine_create(&profile, &eng) == C64_OK);
	c64_vm *vm = c64_engine_memory(eng);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, code_base, prog, sizeof(prog), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(vm, (c64_guest_range){{code_base}, {C64_PAGE_SIZE}},
								C64_PERM_READ | C64_PERM_EXEC) == C64_OK);

	unsetenv("CRAFT64_HWCAP_BASELINE");
	c64_guest_context *ctx = c64_engine_context(eng);
	C64_REQUIRE(c64_context_init(ctx, (c64_guest_pc){code_base}) == C64_OK);
	(void)c64_engine_run(eng, (c64_budget){.present = true, .instructions = 16});
	uint64_t full_pfr0 = ctx->x[0];
	uint64_t full_isar2 = ctx->x[1];
	C64_CHECK(full_pfr0 != 0 && full_isar2 != 0);

	setenv("CRAFT64_HWCAP_BASELINE", "1", 1);
	C64_REQUIRE(c64_context_init(ctx, (c64_guest_pc){code_base}) == C64_OK);
	(void)c64_engine_run(eng, (c64_budget){.present = true, .instructions = 16});
	C64_CHECK(ctx->x[0] == 0);
	C64_CHECK(ctx->x[1] == 0);
	unsetenv("CRAFT64_HWCAP_BASELINE");
	c64_engine_destroy(eng);
}

static void test_darwin_chained_fixups_libsystem(void) {
	c64_test_begin("darwin-chained-fixups-libsystem");
	uint8_t *img = calloc(1u, 0xc000u);
	C64_REQUIRE(img != nullptr);

	/* Synthetic arm64 Mach-O with __TEXT, __DATA (3 binds + 1 rebase), and __LINKEDIT. */
	const uint32_t code_off = 0x1000u;
	const uint32_t fmt_off = 0x2000u;
	const uint32_t str_off = 0x2010u;
	memcpy(img + fmt_off, "N=%d S=%s\n", 11u);
	memcpy(img + str_off, "Hi", 3u);

	/* Load commands: 3 segments + LC_MAIN + LC_LOAD_DYLIB + LC_DYLD_CHAINED_FIXUPS = 6 */
	const uint32_t dylib_cmdsize = 56u; /* 24 header + 27 string + pad -> 56 */
	const uint32_t sizeofcmds = 72u * 3u + 24u + dylib_cmdsize + 16u;
	c64_store_le32(img + 0u, C64_MH_MAGIC_64);
	c64_store_le32(img + 4u, C64_CPU_TYPE_ARM64);
	c64_store_le32(img + 8u, C64_CPU_SUBTYPE_ARM64_ALL);
	c64_store_le32(img + 12u, C64_MH_EXECUTE);
	c64_store_le32(img + 16u, 6u);
	c64_store_le32(img + 20u, sizeofcmds);

	size_t lc = 32u;
	/* __TEXT */
	c64_store_le32(img + lc + 0u, C64_LC_SEGMENT_64);
	c64_store_le32(img + lc + 4u, 72u);
	memcpy(img + lc + 8u, "__TEXT", 6u);
	c64_store_le64(img + lc + 24u, UINT64_C(0x100000000));
	c64_store_le64(img + lc + 32u, 0x4000u);
	c64_store_le64(img + lc + 40u, 0u);
	c64_store_le64(img + lc + 48u, 0x4000u);
	c64_store_le32(img + lc + 56u, 5u);
	c64_store_le32(img + lc + 60u, 5u);
	lc += 72u;
	/* __DATA */
	c64_store_le32(img + lc + 0u, C64_LC_SEGMENT_64);
	c64_store_le32(img + lc + 4u, 72u);
	memcpy(img + lc + 8u, "__DATA", 6u);
	c64_store_le64(img + lc + 24u, UINT64_C(0x100004000));
	c64_store_le64(img + lc + 32u, 0x4000u);
	c64_store_le64(img + lc + 40u, 0x4000u);
	c64_store_le64(img + lc + 48u, 0x4000u);
	c64_store_le32(img + lc + 56u, 3u);
	c64_store_le32(img + lc + 60u, 3u);
	lc += 72u;
	/* __LINKEDIT */
	c64_store_le32(img + lc + 0u, C64_LC_SEGMENT_64);
	c64_store_le32(img + lc + 4u, 72u);
	memcpy(img + lc + 8u, "__LINKEDIT", 10u);
	c64_store_le64(img + lc + 24u, UINT64_C(0x100008000));
	c64_store_le64(img + lc + 32u, 0x4000u);
	c64_store_le64(img + lc + 40u, 0x8000u);
	c64_store_le64(img + lc + 48u, 0x4000u);
	c64_store_le32(img + lc + 56u, 1u);
	c64_store_le32(img + lc + 60u, 1u);
	lc += 72u;
	/* LC_MAIN */
	c64_store_le32(img + lc + 0u, C64_LC_MAIN);
	c64_store_le32(img + lc + 4u, 24u);
	c64_store_le64(img + lc + 8u, code_off);
	lc += 24u;
	/* LC_LOAD_DYLIB /usr/lib/libSystem.B.dylib */
	c64_store_le32(img + lc + 0u, C64_LC_LOAD_DYLIB);
	c64_store_le32(img + lc + 4u, dylib_cmdsize);
	c64_store_le32(img + lc + 8u, 24u);
	memcpy(img + lc + 24u, "/usr/lib/libSystem.B.dylib", 27u);
	lc += dylib_cmdsize;
	/* LC_DYLD_CHAINED_FIXUPS at fileoff 0x8000 */
	c64_store_le32(img + lc + 0u, C64_LC_DYLD_CHAINED_FIXUPS);
	c64_store_le32(img + lc + 4u, 16u);
	c64_store_le32(img + lc + 8u, 0x8000u);
	c64_store_le32(img + lc + 12u, 256u);

	/* Build chained fixups chain in __DATA[0x00..0x18] (stride=4, next=2 -> +8 bytes). */
	uint64_t next2 = UINT64_C(2) << 51;
	c64_store_le64(img + 0x4000u + 0x00u, (UINT64_C(1) << 63) | next2 | 0u); /* bind 0: _malloc */
	c64_store_le64(img + 0x4000u + 0x08u, (UINT64_C(1) << 63) | next2 | 1u); /* bind 1: _printf */
	c64_store_le64(img + 0x4000u + 0x10u, (UINT64_C(1) << 63) | next2 | 2u); /* bind 2: _free */
	c64_store_le64(img + 0x4000u + 0x18u, str_off); /* rebase -> text_base + str_off, next=0 */

	/* Build dyld_chained_fixups_header at 0x8000. */
	uint8_t *fx = img + 0x8000u;
	c64_store_le32(fx + 0u, 0u); /* fixups_version */
	c64_store_le32(fx + 4u, 32u); /* starts_offset */
	c64_store_le32(fx + 8u, 96u); /* imports_offset */
	c64_store_le32(fx + 12u, 128u); /* symbols_offset */
	c64_store_le32(fx + 16u, 3u); /* imports_count */
	c64_store_le32(fx + 20u, 1u); /* imports_format = DYLD_CHAINED_IMPORT */
	c64_store_le32(fx + 24u, 0u); /* symbols_format */
	/* dyld_chained_starts_in_image at fx+32: 3 segments, seg 1 (__DATA) at offset 20 */
	c64_store_le32(fx + 32u, 3u);
	c64_store_le32(fx + 36u, 0u);
	c64_store_le32(fx + 40u, 20u); /* starts_in_segment for __DATA at fx+52 */
	c64_store_le32(fx + 44u, 0u);
	/* dyld_chained_starts_in_segment at fx+52 */
	c64_store_le32(fx + 52u + 0u, 24u); /* size */
	c64_store_le16(fx + 52u + 4u, 0x4000u); /* page_size */
	c64_store_le16(fx + 52u + 6u, 6u); /* DYLD_CHAINED_PTR_64_OFFSET */
	c64_store_le64(fx + 52u + 8u, 0x4000u); /* segment_offset */
	c64_store_le32(fx + 52u + 16u, 0u);
	c64_store_le16(fx + 52u + 20u, 1u); /* page_count */
	c64_store_le16(fx + 52u + 22u, 0u); /* page_start[0] = 0 */
	/* symbols at fx+128: "_malloc\0_printf\0_free\0" */
	memcpy(fx + 128u + 0u, "_malloc", 8u);
	memcpy(fx + 128u + 8u, "_printf", 8u);
	memcpy(fx + 128u + 16u, "_free", 6u);
	/* imports at fx+96: lib_ordinal=1 | name_offset<<9 */
	c64_store_le32(fx + 96u + 0u, 1u | (0u << 9));
	c64_store_le32(fx + 96u + 4u, 1u | (8u << 9));
	c64_store_le32(fx + 96u + 8u, 1u | (16u << 9));

	/* Guest main() calls _malloc(32), _printf("N=%d S=%s\n", 42, "Hi") via Darwin stack varargs, _free, and returns 0. */
	const uint32_t prog[] = {
		0xd100c3ffu, /* sub sp, sp, #48 */
		0xa9027bfdu, /* stp x29, x30, [sp, #32] */
		0xd2880013u, /* mov x19, #0x4000 */
		0xf2c00033u, /* movk x19, #1, lsl #32 */
		0xd2800400u, /* mov x0, #32 */
		0xf9400268u, /* ldr x8, [x19, #0] (_malloc) */
		0xd63f0100u, /* blr x8 */
		0xaa0003f4u, /* mov x20, x0 */
		0xb40001d4u, /* cbz x20, +14 insns (fail) */
		0xd2800549u, /* mov x9, #42 */
		0xf9400e6au, /* ldr x10, [x19, #24] (rebased "Hi") */
		0xa9002be9u, /* stp x9, x10, [sp] */
		0xd2840000u, /* mov x0, #0x2000 */
		0xf2c00020u, /* movk x0, #1, lsl #32 */
		0xf9400668u, /* ldr x8, [x19, #8] (_printf) */
		0xd63f0100u, /* blr x8 */
		0xaa1403e0u, /* mov x0, x20 */
		0xf9400a68u, /* ldr x8, [x19, #16] (_free) */
		0xd63f0100u, /* blr x8 */
		0xd2800000u, /* mov x0, #0 */
		0xa9427bfdu, /* ldp x29, x30, [sp, #32] */
		0x9100c3ffu, /* add sp, sp, #48 */
		0xd65f03c0u, /* ret (to exit trampoline) */
		/* fail (index 23, offset from index 8 = +15): wait, cbz above is +14 -> let's patch cleanly */
		0xd2800120u, /* mov x0, #9 */
		0xa9427bfdu, /* ldp x29, x30, [sp, #32] */
		0x9100c3ffu, /* add sp, sp, #48 */
		0xd65f03c0u, /* ret */
	};
	uint32_t code[C64_COUNT(prog)];
	memcpy(code, prog, sizeof(prog));
	code[8] = (code[8] & ~0x00ffffe0u) | (15u << 5); /* cbz x20, +15 -> index 23 */
	for (size_t i = 0; i < C64_COUNT(code); ++i)
		c64_store_le32(img + code_off + i * 4u, code[i]);

	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_engine *eng = nullptr;
	C64_REQUIRE(c64_engine_create(&profile, &eng) == C64_OK);
	c64_macho_info info = {0};
	c64_darwin_register_macho_hooks();
	C64_REQUIRE(c64_macho_load(c64_engine_memory(eng), (c64_byte_span){img, 0xc000u}, &info) ==
				C64_OK);
	C64_CHECK(info.has_chained_fixups);

	capture_sink sink = {0};
	c64_darwin_config dcfg = {
		.pid = 7777u,
		.services = {.output = capture_cb, .opaque = &sink},
	};
	c64_report_view view = {0};
	C64_CHECK(c64_darwin_run(eng, &info, &dcfg, &view) == C64_OK);
	C64_CHECK(view.kind == C64_EXIT_PROCESS);
	C64_CHECK(view.process_status == 0);
	C64_CHECK(sink.len == 10 && memcmp(sink.buf, "N=42 S=Hi\n", 10) == 0);
	c64_engine_destroy(eng);
	free(img);
}

static void test_darwin_ncurses60_symbol_binding(void) {
	c64_test_begin("darwin-ncurses60-symbol-binding");
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48u, &vm) == C64_OK);
	C64_REQUIRE(c64_darwin_prepare_runtime_pages(vm) == C64_OK);
	const uint64_t unimpl_va = C64_DARWIN_STUB_BASE + (uint64_t)DSYM_UNIMPL * 16u;
	const char *const syms[] = {
		"_initscr$NCURSES60",
		"_endwin$NCURSES60",
		"_scrollok$NCURSES60",
		"_mvcur$NCURSES60",
		"_wrefresh$NCURSES60",
		"_wnoutrefresh$NCURSES60",
		"_doupdate$NCURSES60",
		"_waddch$NCURSES60",
		"_wgetch$NCURSES60",
		"_beep",
		"_echo",
		"_intrflush",
		"_has_key",
		"_wclrtoeol",
	};
	for (size_t i = 0; i < C64_COUNT(syms); ++i) {
		uint64_t va = 0;
		C64_CHECK(c64_darwin_bind_symbol(vm, syms[i], &va) == C64_OK);
		C64_CHECK(va != 0u && va != unimpl_va);
	}
	uint64_t unk_va = 0;
	C64_CHECK(c64_darwin_bind_symbol(vm, "_nonexistent_symbol_xyz", &unk_va) == C64_OK);
	C64_CHECK(unk_va == unimpl_va);
	c64_vm_destroy(vm);
}

static void test_linux_stack_mremap_probe(void) {
	c64_test_begin("linux-initial-stack-mremap-probe");
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48u, &vm) == C64_OK);
	c64_image_info info = {
		.entry = 0x400000u,
		.pc = 0x400000u,
		.base = 0x400000u,
		.phdr = 0x400040u,
		.phnum = 1u,
		.heap = 0x410000u,
	};
	const c64_byte_span args[] = {{(const uint8_t *)"guest", 5u}};
	uint8_t rnd[16] = {1};
	uint64_t sp = 0, rnd_va = 0;
	C64_REQUIRE(c64_elf_stack(vm, &info, args, 1u, nullptr, 0u, rnd, &sp, &rnd_va) == C64_OK);
	c64_process proc = {.vm = vm, .mmap_cursor = 0x10000000u};
	uint64_t sp_page = sp & ~(uint64_t)(C64_PAGE_SIZE - 1u);
	uint64_t stack_bottom = C64_STACK_TOP - C64_STACK_SIZE;
	/* Probing inside the mapped main stack must return -ENOMEM (musl pthread_getattr_np). */
	uint64_t inside[6] = {sp_page - C64_PAGE_SIZE, C64_PAGE_SIZE, 2u * C64_PAGE_SIZE, 0u, 0u, 0u};
	C64_CHECK(c64_mremap(&proc, inside) == -C64_ENOMEM);
	uint64_t at_bottom[6] = {stack_bottom, C64_PAGE_SIZE, 2u * C64_PAGE_SIZE, 0u, 0u, 0u};
	C64_CHECK(c64_mremap(&proc, at_bottom) == -C64_ENOMEM);
	/* Probing one page below the stack bottom must return -EFAULT. */
	uint64_t below[6] = {stack_bottom - C64_PAGE_SIZE, C64_PAGE_SIZE, 2u * C64_PAGE_SIZE, 0u, 0u, 0u};
	C64_CHECK(c64_mremap(&proc, below) == -C64_EFAULT);
	c64_vm_destroy(vm);
}

static void test_darwin_homebrew_prefix_mapping(void) {
	c64_test_begin("darwin-homebrew-prefix-mapping");
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48u, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{0x100000u}, {0x4000u}}, C64_PERM_READ | C64_PERM_WRITE) ==
				C64_OK);
	const char *old_prefix = getenv("CRAFT64_DARWIN_PREFIX");
	char *saved_prefix = old_prefix ? strdup(old_prefix) : nullptr;
	C64_REQUIRE(setenv("CRAFT64_DARWIN_PREFIX", "/tmp/custom-darwin-brew/", 1) == 0);

	const char *p1 = "/opt/homebrew/share/figlet/fonts";
	const char *p2 = "/opt/homebrew";
	const char *p3 = "/opt/homebrew-other/file";
	const char *p4 = "/usr/lib/libSystem.B.dylib";
	C64_REQUIRE(c64_vm_write(vm, 0x100000u, p1, strlen(p1) + 1u, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, 0x100100u, p2, strlen(p2) + 1u, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, 0x100200u, p3, strlen(p3) + 1u, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, 0x100300u, p4, strlen(p4) + 1u, nullptr) == C64_OK);

	char *m1 = c64_darwin_read_path(vm, 0x100000u);
	char *m2 = c64_darwin_read_path(vm, 0x100100u);
	char *m3 = c64_darwin_read_path(vm, 0x100200u);
	char *m4 = c64_darwin_read_path(vm, 0x100300u);
	C64_CHECK(m1 && strcmp(m1, "/tmp/custom-darwin-brew/share/figlet/fonts") == 0);
	C64_CHECK(m2 && strcmp(m2, "/tmp/custom-darwin-brew") == 0);
	C64_CHECK(m3 && strcmp(m3, "/opt/homebrew-other/file") == 0);
	C64_CHECK(m4 && strcmp(m4, "/usr/lib/libSystem.B.dylib") == 0);
	free(m1);
	free(m2);
	free(m3);
	free(m4);

	if (saved_prefix) {
		(void)setenv("CRAFT64_DARWIN_PREFIX", saved_prefix, 1);
		free(saved_prefix);
	} else {
		(void)unsetenv("CRAFT64_DARWIN_PREFIX");
	}
	c64_vm_destroy(vm);
}

void c64_test_darwin(void) {
	test_macho_parse_positive_and_negative();
	test_darwin_vm_commpage_and_syscalls();
	test_arm64e_pac_stripping_differential();
	test_engine_call_reentrant();
	test_engine_attach_thread_mt();
	test_hwcap_baseline_cpuid();
	test_darwin_chained_fixups_libsystem();
	test_darwin_ncurses60_symbol_binding();
	test_linux_stack_mremap_probe();
	test_darwin_homebrew_prefix_mapping();
}
