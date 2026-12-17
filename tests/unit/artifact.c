#include "test.h"
#include "compile/cache/storage.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/rv64.h"
#include "core/base/endian.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void fork_arena(const c64_artifact *a, c64_frozen request) {
	c64_test_begin("fork child cannot recycle an inherited worker arena over parent code");
	c64_jit worker = {.is_worker = true, .arena_limit = C64_THREAD_ARENA_LIMIT};
	c64_executable rx;
	C64_REQUIRE(c64_publish_links(a, &worker, true, &rx) == C64_OK);
	uint8_t saved[256];
	size_t n = rx.size < sizeof(saved) ? rx.size : sizeof(saved);
	memcpy(saved, rx.base, n);
	request.key.source[0] = 0x91000800; /* add x0, x0, #2 */
	c64_artifact replacement;
	c64_guest_pc targets[2];
	unsigned count;
	C64_REQUIRE(c64_jit_compile(&request, &replacement, targets, &count) == C64_OK);
	c64_jit_pool_prefork();
	pid_t pid = fork();
	c64_jit_pool_postfork(pid == 0);
	C64_REQUIRE(pid >= 0);
	if (!pid) {
		c64_unpublish(&rx);
		c64_jit_detach_arena(&worker);
		c64_jit next = {.is_worker = true, .arena_limit = C64_THREAD_ARENA_LIMIT};
		_exit(c64_publish_links(&replacement, &next, true, &rx) == C64_OK ? 0 : 1);
	}
	int status;
	C64_REQUIRE(waitpid(pid, &status, 0) == pid);
	C64_CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
	C64_CHECK(!memcmp(saved, rx.base, n));
	c64_unpublish(&rx);
	c64_jit_detach_arena(&worker);
}

static void codec(void) {
	c64_test_begin("bounded artifact wire and domain-separated identity");
	c64_frozen request = {.profile = c64_profile_default(),
							.key = {.abi = C64_NATIVE_ABI,
									.pc = {0x1000},
									.generation = 8,
									.mapping_epoch = 2,
									.count = 2,
									.source = {0x91000400, 0xa9000440}}}; /* ADD; STP X0,X1,[X2] */
	C64_REQUIRE(c64_profile_identity(&request.profile, &request.key.profile) == C64_OK);
	c64_artifact a, b;
	unsigned count;
	c64_guest_pc successors[2];
	C64_REQUIRE(c64_jit_compile(&request, &a, successors, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK && a.deopt_count == 4 && a.reloc_count > 2);
	uint8_t bytes[C64_ART_WIRE_MAX], again[C64_ART_WIRE_MAX];
	size_t n = 0, m = 0;
	C64_REQUIRE(c64_artifact_encode(&a, bytes, sizeof(bytes), &n) == C64_OK);
	C64_CHECK(!memcmp(bytes, "C64ART\0", 8));
	C64_CHECK(c64_artifact_encode(&a, again, n - 1, &m) == C64_ERR_CAPACITY && m == 0);
	C64_REQUIRE(c64_artifact_decode((c64_byte_span){bytes, n}, &b) == C64_OK);
	C64_CHECK(c64_artifact_encode(&b, again, sizeof(again), &m) == C64_OK && n == m &&
				!memcmp(bytes, again, n));
	C64_CHECK(memcmp(a.digest.bytes, a.identity.bytes, 32) != 0);
	b.identity = b.digest = (c64_digest){0};
	uint8_t *fresh = nullptr;
	C64_REQUIRE(c64_artifact_encode_local(&b, &fresh, &m) == C64_OK);
	C64_CHECK(m == n && !memcmp(fresh, bytes, n) && c64_artifact_validate(&b) == C64_OK);
	free(fresh);
	b.relocs[0].offset++;
	C64_CHECK(c64_artifact_encode_local(&b, &fresh, &m) == C64_ERR_FORMAT && !fresh && !m);
	for (size_t i = 0; i < n; ++i)
		C64_CHECK(c64_artifact_decode((c64_byte_span){bytes, i}, &b) == C64_ERR_FORMAT);
	C64_CHECK(c64_artifact_decode((c64_byte_span){bytes, n + 1}, &b) == C64_ERR_FORMAT);
	size_t offsets[] = {0, 8, 12, 16, 20, 24, 28, 32, 36, 40, 64, 96, 128, n - 1};
	for (size_t i = 0; i < C64_COUNT(offsets); ++i) {
		bytes[offsets[i]] ^= 0x80;
		C64_CHECK(c64_artifact_decode((c64_byte_span){bytes, n}, &b) == C64_ERR_FORMAT);
		bytes[offsets[i]] ^= 0x80;
	}
	c64_test_begin("pre-publication rejection after recomputing artifact digest");
#define INVALID(change)                                                                                \
	do {                                                                                               \
		b = a;                                                                                         \
		change;                                                                                        \
		C64_REQUIRE(c64_artifact_seal(&b) == C64_OK);                                                  \
		C64_CHECK(c64_artifact_validate(&b) == C64_ERR_FORMAT);                                        \
	} while (0)
	INVALID(b.key.abi++);
	INVALID(b.key.abi = 10); /* Native code predating the replay marker contract. */
	INVALID(b.key.pc.value += 2);
	INVALID(b.key.exact = 2);
	INVALID(b.relocs[0].offset++);
	INVALID(b.relocs[0].target += 2);
	INVALID(b.relocs[0].target = b.word_count * 4);
	INVALID(b.relocs[0].kind = 7);
	INVALID(b.relocs[1].offset = b.relocs[0].offset);
	INVALID(b.reloc_count--);
	INVALID(b.deopts[2].offset = b.deopts[0].offset);
	INVALID(b.deopts[2].recovery = b.word_count * 4);
	INVALID(b.deopts[2].instruction = 0);
	INVALID(b.deopts[2].element = 0);
	INVALID(b.deopts[2].size = 4);
	INVALID(b.deopts[2].access = C64_ACCESS_READ);
	INVALID(b.deopts[2].frontier = C64_BEFORE_INSTRUCTION);
	INVALID(b.deopts[2].recovery += 4);
	INVALID(b.deopts[0].resume = C64_RESUME_GUEST_FAULT);
	INVALID(b.deopts[3].reason = C64_DEOPT_BUDGET);
	INVALID(b.deopt_count--);
	INVALID(b.words[0] = 0x40007033); /* andn belongs to an optional extension */
#undef INVALID
	b = a;
	b.digest.bytes[4] ^= 1;
	c64_executable rx;
	C64_CHECK(c64_publish(&b, &rx) == C64_ERR_FORMAT && !rx.base);
	for (unsigned i = 0; i < 6; ++i) {
		b = a;
		switch (i) {
		case 0:
			b.key.source[0] ^= 1;
			break;
		case 1:
			++b.key.generation;
			break;
		case 2:
			++b.key.mapping_epoch;
			break;
		case 3:
			b.key.image.bytes[1] ^= 1;
			break;
		case 4:
			b.key.profile.bytes[1] ^= 1;
			break;
		default:
			b.key.exact ^= 1;
			break;
		}
		c64_digest id;
		C64_CHECK(c64_block_identity(&b.key, &id) == C64_OK && memcmp(a.identity.bytes, id.bytes, 32));
	}
	c64_test_begin("rebased exact host fault offsets and active signal-time lookup");
	c64_fault_map map;
	C64_CHECK(c64_fault_map_build(&a, UINTPTR_MAX - 3, &map) == C64_ERR_FORMAT && !map.count);
	C64_REQUIRE(c64_fault_map_build(&a, 0x40000, &map) == C64_OK && map.count == 2);
	c64_fault_register(&map);
	for (uint32_t i = 0; i < map.count; ++i) {
		const c64_fault_state *s = c64_fault_lookup(0x40000 + a.deopts[i + 1].offset);
		C64_REQUIRE(s && s->guest_pc.value == 0x1004 && s->encoding == request.key.source[1]);
		C64_CHECK(s->element == i && s->instruction == 1 &&
					c64_fault_recovery_pc(&map, s) == 0x40000 + a.deopts[i + 1].recovery);
		C64_CHECK(!c64_fault_lookup(c64_fault_host_pc(&map, s) + 1));
	}
	c64_fault_register(nullptr);
	C64_CHECK(!c64_fault_lookup(c64_fault_host_pc(&map, &map.table->points[0])));
	c64_fault_map_destroy(&map);
	if (!c64_native_available()) {
		c64_test_begin("portable publisher returns a typed unavailable result");
		C64_CHECK(c64_publish(&a, &rx) == C64_ERR_ENGINE_UNAVAILABLE && !rx.base);
		return;
	}
	c64_test_begin("published native slab is read-execute in the Linux process map");
	b = a;
	b.words[1] = rv_i(RV_IMM, 0, 0, 0, 0);
	C64_REQUIRE(c64_artifact_seal(&b) == C64_OK);
	C64_CHECK(c64_publish(&b, &rx) == C64_ERR_FORMAT && !rx.base);
	C64_REQUIRE(c64_publish(&a, &rx) == C64_OK);
	FILE *maps = fopen("/proc/self/maps", "r");
	C64_REQUIRE(maps != nullptr);
	char line[512], perms[5];
	bool found = false;
	while (fgets(line, sizeof(line), maps)) {
		uintptr_t lo, hi;
		if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s", &lo, &hi, perms) == 3 &&
			lo <= (uintptr_t)rx.base && (uintptr_t)rx.base + rx.size <= hi) {
			found = true;
			C64_CHECK(!strcmp(perms, "r-xp"));
			break;
		}
	}
	fclose(maps);
	C64_CHECK(found);
	c64_unpublish(&rx);
	C64_CHECK(!rx.base && !rx.size);
	fork_arena(&a, request);
}

static void jump_table_loads(void) {
	c64_test_begin("unsigned jump table loads followed by a separate signed add survive publication");
	const uint32_t loads[] = {0x38604821, 0x78604821, 0xb8604821}; /* ldr{b,h,} w1,[x1,w0,uxtw] */
	const uint32_t adds[] = {0x8b218801, 0x8b21a801, 0x8b21c801}; /* add x1,x0,w1,sxt{b,h,w} #2 */
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.abi = C64_NATIVE_ABI, .pc = {0x1000}, .generation = 1, .mapping_epoch = 1,
							.count = 6, .source = {0x90000121, 0x9107e021, 0, 0x10000060, 0, 0xd61f0020}}};
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	for (unsigned chain = 0; chain < 2; ++chain) {
		r.key.flags = chain ? C64_CHAIN | C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD |
								C64_INDEX_GUARD | C64_FAST_STORES : 0;
		for (unsigned i = 0; i < C64_COUNT(loads); ++i) {
			r.key.source[2] = loads[i];
			r.key.source[4] = adds[i];
			c64_artifact a, decoded;
			c64_guest_pc successors[2];
			unsigned count;
			uint8_t wire[C64_ART_WIRE_MAX];
			size_t used;
			C64_REQUIRE(c64_jit_compile(&r, &a, successors, &count) == C64_OK);
			C64_REQUIRE(c64_artifact_encode(&a, wire, sizeof(wire), &used) == C64_OK);
			C64_REQUIRE(c64_artifact_decode((c64_byte_span){wire, used}, &decoded) == C64_OK);
			unsigned d = 0;
			while (d < decoded.deopt_count && decoded.deopts[d].reason != C64_DEOPT_MEMORY)
				++d;
			C64_REQUIRE(d < decoded.deopt_count && decoded.deopts[d].instruction == 2);
			uint32_t *load = &decoded.words[decoded.deopts[d].offset / 4];
			C64_CHECK(((*load >> 12) & 7) == 4 + i);
			if (c64_native_available()) {
				c64_executable rx;
				C64_REQUIRE(c64_publish(&decoded, &rx) == C64_OK);
				c64_unpublish(&rx);
			}
			if (!chain || i != 2) {
				*load &= ~(UINT32_C(4) << 12);
				C64_REQUIRE(c64_artifact_seal(&decoded) == C64_OK);
				C64_CHECK(c64_artifact_validate(&decoded) == C64_ERR_FORMAT);
			}
		}
	}
}

static void atomic_and_vector_deopts(void) {
	c64_test_begin("atomic, barrier and guarded RVV memory artifacts validate with following scalar faults");
	const uint32_t atomics[] = {
		0xd5033bbf, /* dmb ish */
		0xd5033b9f, /* dsb ish */
		0xd5033fdf, /* isb */
		0x5e024020, /* sha256h q0, q1, v2.4s */
		0x88dffc40, /* ldar w0, [x2] */
		0xc8dffc40, /* ldar x0, [x2] */
		0x889ffc41, /* stlr w1, [x2] */
		0xc89ffc41, /* stlr x1, [x2] */
		0xf8e10040, /* ldaddal x1, x0, [x2] */
		0xb8e11040, /* ldclral w1, w0, [x2] */
		0xf8e12040, /* ldeoral x1, x0, [x2] */
		0xf8e13040, /* ldsetal x1, x0, [x2] */
		0xf8e18040, /* swpal x1, x0, [x2] */
		0x88e0fc41, /* casal w0, w1, [x2] */
		0xc8e0fc41, /* casal x0, x1, [x2] */
	};
	const uint32_t scalar_store = 0xb9000861; /* str w1, [x3, #8] */
	uint8_t wire[C64_ART_WIRE_MAX];
	for (size_t i = 0; i < C64_COUNT(atomics); ++i) {
		c64_frozen r = {.profile = c64_profile_default(),
						.key = {.abi = C64_NATIVE_ABI,
								.pc = {0x2000 + 0x10 * i},
								.generation = 1,
								.mapping_epoch = 1,
								.flags = C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_OPEN_BUDGET,
								.count = 2,
								.source = {atomics[i], scalar_store}}};
		r.profile.features |= C64_FEATURE_NEON;
		C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
		c64_artifact a, decoded;
		c64_guest_pc targets[2];
		unsigned count = 0;
		size_t used = 0;
		C64_REQUIRE(c64_jit_compile(&r, &a, targets, &count) == C64_OK);
		C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
		C64_REQUIRE(c64_artifact_encode(&a, wire, sizeof(wire), &used) == C64_OK);
		C64_REQUIRE(c64_artifact_decode((c64_byte_span){wire, used}, &decoded) == C64_OK);
		if (i >= 4) {
			c64_artifact bad = a;
			bad.deopts[0].access = bad.deopts[0].access == C64_ACCESS_READ ? C64_ACCESS_WRITE : C64_ACCESS_READ;
			C64_REQUIRE(c64_artifact_seal(&bad) == C64_OK);
			C64_CHECK(c64_artifact_validate(&bad) == C64_ERR_FORMAT);
		}
	}
	const uint32_t rvv_seq[] = {
		0x4f000400, /* movi v0.4s, #0 */
		0x3c848000, /* stur q0, [x0, #72] */
		0x4d40cc40, /* ld1r {v0.2d}, [x2] */
		0xb9000861, /* str w1, [x3, #8] */
		0xf9400461, /* ldr x1, [x3, #8] */
	};
	c64_frozen vr = {.profile = c64_profile_default(),
					.key = {.abi = C64_NATIVE_ABI,
							.pc = {0x3000},
							.generation = 1,
							.mapping_epoch = 1,
							.flags = C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_OPEN_BUDGET | C64_RVV,
							.count = C64_COUNT(rvv_seq)}};
	vr.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	memcpy(vr.key.source, rvv_seq, sizeof(rvv_seq));
	C64_REQUIRE(c64_profile_identity(&vr.profile, &vr.key.profile) == C64_OK);
	c64_artifact va, vdec;
	c64_guest_pc targets[2];
	unsigned count = 0;
	size_t used = 0;
	C64_REQUIRE(c64_jit_compile(&vr, &va, targets, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&va) == C64_OK);
	C64_REQUIRE(c64_artifact_encode(&va, wire, sizeof(wire), &used) == C64_OK);
	C64_REQUIRE(c64_artifact_decode((c64_byte_span){wire, used}, &vdec) == C64_OK);

	c64_test_begin("in-process translation memo preserves resident host register map");
	c64_memo_put(&vr.key, &va);
	c64_frozen lookup = vr;
	c64_artifact hit;
	memset(&hit, 0xaa, sizeof(hit));
	C64_REQUIRE(c64_memo_get(&lookup, &hit));
	C64_CHECK(!memcmp(hit.host, va.host, sizeof(va.host)));
}

void c64_test_artifact(void) {
	codec();
	jump_table_loads();
	atomic_and_vector_deopts();
	c64_test_begin("unbounded branch targets use a validated inline cell until their slab is linked");
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.abi = C64_NATIVE_ABI, .pc = {0x1000}, .generation = 1, .mapping_epoch = 1,
							.flags = C64_CHAIN | C64_OPEN_BUDGET, .count = 1, .source = {0xb4000080}}};
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	c64_artifact a;
	c64_guest_pc targets[2];
	unsigned count;
	C64_REQUIRE(c64_jit_compile(&r, &a, targets, &count) == C64_OK && a.link_count == 2);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	for (unsigned i = 0; i < a.link_count; ++i)
		C64_CHECK(rv_link_inline(&a, a.links[i]));
	a.words[a.links[0].address / 4 + 1] = rv_i(RV_IMM, 0, 0, 0, 0);
	C64_REQUIRE(c64_artifact_seal(&a) == C64_OK);
	C64_CHECK(c64_artifact_validate(&a) == C64_ERR_FORMAT);

	c64_test_begin("hinted conditional branches obey trace side-exit admission");
	r.key.source[0] = 0x54000054; /* bc.mi .+8 */
	r.key.source[1] = 0x91000400; /* add x0, x0, #1 */
	r.key.count = 2;
	C64_REQUIRE(c64_jit_compile(&r, &a, targets, &count) == C64_OK);
	C64_CHECK(c64_artifact_validate(&a) == C64_OK);
	r.key.flags = C64_CHAIN;
	C64_CHECK(c64_jit_compile(&r, &a, targets, &count) == C64_ERR_FORMAT);

	c64_test_begin("wide direct-VA flags validate, reject index-guard, and emit 42-bit checks");
	c64_frozen wr = {.profile = c64_profile_default(),
					.key = {.abi = C64_NATIVE_ABI, .pc = {0x2000}, .generation = 1,
							.mapping_epoch = 1,
							.flags = C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_WIDE_APERTURE,
							.count = 2,
							.source = {0xf9400001, 0xd65f03c0}}}; /* ldr x1, [x0]; ret */
	C64_REQUIRE(c64_profile_identity(&wr.profile, &wr.key.profile) == C64_OK);
	c64_artifact wa, wdec;
	uint8_t wwire[C64_ART_WIRE_MAX];
	size_t wused = 0;
	C64_REQUIRE(c64_jit_compile(&wr, &wa, targets, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&wa) == C64_OK);
	bool saw_srli42 = false, saw_srli35 = false;
	for (uint32_t i = 0; i < wa.word_count; ++i) {
		rv_decoded d;
		if (rv_decode_isa(wa.words[i], wa.key.flags, &d) && d.opcode == RV_IMM && d.f3 == 5 &&
			(d.imm & ~63) == 0) {
			if (d.imm == (int)C64_WIDE_APERTURE_BITS)
				saw_srli42 = true;
			if (d.imm == (int)C64_APERTURE_BITS)
				saw_srli35 = true;
		}
	}
	C64_CHECK(saw_srli42 && !saw_srli35);
	C64_REQUIRE(c64_artifact_encode(&wa, wwire, sizeof(wwire), &wused) == C64_OK);
	C64_REQUIRE(c64_artifact_decode((c64_byte_span){wwire, wused}, &wdec) == C64_OK);
	C64_CHECK(wdec.key.flags == wa.key.flags);
	/* Reject C64_WIDE_APERTURE | C64_INDEX_GUARD and C64_WIDE_APERTURE without C64_DIRECT_VA. */
	c64_artifact bad_idx = wa;
	bad_idx.key.flags |= C64_INDEX_GUARD;
	C64_REQUIRE(c64_artifact_seal(&bad_idx) == C64_OK);
	C64_CHECK(c64_artifact_validate(&bad_idx) == C64_ERR_FORMAT);
	c64_artifact bad_nodir = wa;
	bad_nodir.key.flags = C64_CHAIN | C64_WIDE_APERTURE;
	C64_REQUIRE(c64_artifact_seal(&bad_nodir) == C64_OK);
	C64_CHECK(c64_artifact_validate(&bad_nodir) == C64_ERR_FORMAT);
	/* Memo must isolate 35-bit and 42-bit artifacts at the same PC. */
	c64_memo_put(&wr.key, &wa);
	c64_frozen nr = wr;
	nr.key.flags &= ~(unsigned)C64_WIDE_APERTURE;
	c64_artifact hit;
	C64_CHECK(!c64_memo_get(&nr, &hit));
	C64_CHECK(c64_memo_get(&wr, &hit) && (hit.key.flags & C64_WIDE_APERTURE) != 0);
}
