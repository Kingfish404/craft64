#include "isa/aarch64/exec/exec.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/rv64.h"
#include "bridge/thunk/host_thunk.h"
#include "test.h"
#include "core/vm/vm.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include "os/linux/desktop/internal.h"
#include <unistd.h>
#endif

typedef struct {
	c64_vm *vm;
	uint64_t address;
	uint8_t *ptr;
} first_access;

static void *first_write(void *opaque) {
	first_access *a = opaque;
	a->ptr = c64_vm_host_ptr(a->vm, a->address, 1, C64_ACCESS_WRITE);
	if (a->ptr)
		*a->ptr = (uint8_t)a->address;
	return nullptr;
}

static void lazy_pages(void) {
	c64_test_begin("lazy pages have stable backing across first write and concurrent access");
	c64_guest_profile profile = c64_profile_default();
	c64_engine *e;
	C64_REQUIRE(c64_engine_create(&profile, &e) == C64_OK);
	c64_vm *vm = e->vm;
	const uint64_t base = C64_APERTURE + 0x18000;
	c64_guest_range range = {{base}, {5 * C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_map_zero_slim(vm, range, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	c64_jit jit = {.flags = C64_FAST_STORES};
	c64_native_frame frame = {.vm = vm, .jit = &jit};
	C64_CHECK(c64_native_memory(&frame, base, 0, (1u << 8) | 8u) == 0);
	C64_CHECK(!vm->pages[0]->shared_host && !jit.hi_tlb);
	C64_CHECK(vm->tlb[(base >> 12) % 64].epoch != vm->mapping_epoch);
	(void)c64_native_memory(&frame, base, 0x1234, (1u << 16) | (1u << 8) | 8u);
	C64_CHECK(frame.status == C64_OK && vm->pages[0]->heap_data);
	C64_CHECK(c64_native_memory(&frame, base, 0, (1u << 8) | 8u) == 0x1234 && jit.hi_tlb);
	uint8_t *vec = c64_native_vector_address(&frame, base + C64_PAGE_SIZE, 256 | 16);
	C64_REQUIRE(vec && vec != c64_zero_page && vm->pages[1]->heap_data);
	memset(vec, 0x42, 16);
	C64_CHECK(c64_native_memory(&frame, base + C64_PAGE_SIZE, 0, (1u << 8) | 1u) == 0x42);
	free(jit.hi_tlb);

	__atomic_store_n(&vm->threaded, true, __ATOMIC_RELEASE);
	pthread_t threads[8];
	first_access accesses[8];
	for (unsigned i = 0; i < 8; ++i) {
		accesses[i] = (first_access){vm, base + 2 * C64_PAGE_SIZE + i + 1, nullptr};
		C64_REQUIRE(!pthread_create(&threads[i], nullptr, first_write, &accesses[i]));
	}
	for (unsigned i = 0; i < 8; ++i) {
		C64_REQUIRE(!pthread_join(threads[i], nullptr));
		C64_REQUIRE(accesses[i].ptr);
		C64_CHECK(accesses[i].ptr == accesses[0].ptr + i && *accesses[i].ptr == i + 1);
	}
#ifdef __linux__
	c64_page *p = c64_futex_page(vm, (base >> 12) + 3, C64_PERM_READ);
	c64_page *q = c64_futex_page(vm, (base >> 12) + 4, C64_PERM_READ);
	C64_REQUIRE(p && q && c64_page_data(vm, p) != c64_page_data(vm, q));
	C64_CHECK(c64_page_data(vm, p) ==
				c64_vm_host_ptr(vm, base + 3 * C64_PAGE_SIZE, 4, C64_ACCESS_WRITE));
#endif
	C64_CHECK(!c64_page_shared(vm->pages[0]));
	C64_REQUIRE(c64_vm_protect(vm, range, C64_PERM_READ) == C64_OK);
	C64_REQUIRE(c64_vm_protect(vm, range, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	C64_REQUIRE(c64_vm_unmap(vm, range) == C64_OK);

	c64_test_begin("multi-page writes validate sparse ranges before touching lazy storage");
	range.size.value = 3 * C64_PAGE_SIZE;
	C64_REQUIRE(c64_vm_map_zero_slim(vm, range, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	uint8_t in[C64_PAGE_SIZE + 2], out[sizeof(in)];
	memset(in, 0x57, sizeof(in));
	uint64_t start = base + C64_PAGE_SIZE - 1;
	c64_guest_range last = {{base + 2 * C64_PAGE_SIZE}, {C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_protect(vm, last, C64_PERM_READ) == C64_OK);
	c64_fault fault;
	uint64_t version = vm->mutation;
	C64_CHECK(c64_vm_write(vm, start, in, sizeof(in), &fault) == C64_ERR_PERMISSION);
	C64_CHECK(fault.address.value == last.start.value && version == vm->mutation);
	C64_CHECK(!vm->pages[0]->shared_host && !vm->pages[1]->shared_host);
	C64_REQUIRE(c64_vm_protect(vm, last, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, start, in, sizeof(in), &fault) == C64_OK);
	C64_CHECK(c64_vm_read(vm, start, out, sizeof(out), &fault) == C64_OK && !memcmp(in, out, sizeof(in)));
	for (size_t i = 0; i < 3; ++i)
		vm->pages[i]->anon_id = 1;
	uint8_t *saved = c64_page_data(vm, vm->pages[1]);
	C64_REQUIRE(c64_vm_zero_anonymous(vm, range) == C64_OK);
	C64_CHECK(saved == c64_page_data(vm, vm->pages[1]));
	memset(in, 0, sizeof(in));
	C64_CHECK(c64_vm_read(vm, start, out, sizeof(out), &fault) == C64_OK && !memcmp(in, out, sizeof(in)));
	C64_REQUIRE(c64_vm_unmap(vm, (c64_guest_range){{base + C64_PAGE_SIZE}, {C64_PAGE_SIZE}}) == C64_OK);
	C64_CHECK(c64_vm_read(vm, start, out, sizeof(out), &fault) == C64_ERR_NOT_FOUND);
	C64_CHECK(fault.address.value == base + C64_PAGE_SIZE);
	C64_REQUIRE(c64_vm_unmap(vm, range) == C64_OK);

	c64_test_begin("threaded atomic store on a lazy page survives cloning and Direct-VA promotion");
	range = (c64_guest_range){{0x24000}, {C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_map_zero_slim(vm, range, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	e->context.x[0] = range.start.value;
	e->context.x[1] = UINT64_C(0x123456789abcdef0);
	c64_helper h;
	C64_REQUIRE(c64_helper_classify(0xc89ffc01, &h)); /* stlr x1, [x0] */
	C64_REQUIRE(c64_atomic(&e->exec, &h, &fault) == C64_EXIT_BLOCK);
	c64_vm *copy;
	C64_REQUIRE(c64_vm_clone(vm, &copy) == C64_OK);
	c64_page *pinned = vm->pages[0];
	__atomic_add_fetch(&pinned->refs, 1, __ATOMIC_RELAXED);
	c64_direct_open(vm, C64_VA_AUTO);
	C64_CHECK(!vm->direct.mapping && vm->pages[0] == pinned);
	c64_page_free(pinned);
	c64_direct_open(vm, C64_VA_AUTO);
	uint64_t value = 0;
	C64_CHECK(c64_vm_read(vm, e->context.x[0], &value, sizeof(value), &fault) == C64_OK && value == e->context.x[1]);
	value = 0;
	C64_REQUIRE(c64_vm_write(vm, e->context.x[0], &value, sizeof(value), &fault) == C64_OK);
	C64_CHECK(c64_vm_read(copy, e->context.x[0], &value, sizeof(value), &fault) == C64_OK && value == e->context.x[1]);
	c64_vm_destroy(copy);
	c64_engine_destroy(e);
}

void c64_test_vm(void) {
	lazy_pages();
	c64_test_begin("sparse mapping transactions, permissions, page generations and TLB invalidation");
	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	c64_guest_range first = {{0}, {4096}}, both = {{0}, {8192}}, second = {{4096}, {4096}},
					hole = {{8192}, {4096}};
	C64_CHECK(c64_vm_map(vm, first, 8) == C64_ERR_ARGUMENT);
	C64_CHECK(c64_vm_map(vm, (c64_guest_range){{1}, {4096}}, 3) == C64_ERR_ALIGNMENT);
	C64_CHECK(c64_vm_map(vm, (c64_guest_range){{UINT64_MAX - 4095}, {8192}}, 3) == C64_ERR_OVERFLOW);
	C64_REQUIRE(c64_vm_map(vm, second, 3) == C64_OK);
	uint64_t old = c64_vm_mapping_epoch(vm), gen = c64_vm_page_generation(vm, 4096);
	C64_CHECK(c64_vm_map(vm, both, 7) == C64_ERR_ARGUMENT && c64_vm_mapping_epoch(vm) == old);
	C64_CHECK(c64_vm_protect(vm, both, 0) == C64_ERR_NOT_FOUND &&
				c64_vm_page_generation(vm, 4096) == gen);
	C64_REQUIRE(c64_vm_map(vm, first, 3) == C64_OK);
	uint8_t bytes[8] = {1, 2, 3, 4, 5, 6, 7, 8}, out[8] = {0};
	c64_fault fault;
	old = c64_vm_mapping_epoch(vm);
	C64_CHECK(c64_vm_write(vm, 4093, bytes, 8, &fault) == C64_OK && c64_vm_mapping_epoch(vm) == old);
	C64_CHECK(c64_vm_page_generation(vm, 4093) == c64_vm_page_generation(vm, 4096) &&
				c64_vm_page_generation(vm, 4096) > gen);
	C64_CHECK(c64_vm_read(vm, 4093, out, 8, &fault) == C64_OK && !memcmp(out, bytes, 8));
	c64_test_begin("cross-page faults preserve output bytes and writes, including X-only fetch");
	C64_REQUIRE(c64_vm_protect(vm, second, C64_PERM_EXEC) == C64_OK);
	gen = c64_vm_page_generation(vm, 0);
	uint8_t poison[8];
	memset(poison, 0xef, sizeof(poison));
	memcpy(out, poison, 8);
	C64_CHECK(c64_vm_read(vm, 4093, out, 8, &fault) == C64_ERR_PERMISSION && !memcmp(out, poison, 8));
	C64_CHECK(fault.address.value == 4096 && fault.access == C64_ACCESS_READ && fault.size.value == 8);
	C64_CHECK(c64_vm_write(vm, 4093, poison, 8, &fault) == C64_ERR_PERMISSION &&
				fault.access == C64_ACCESS_WRITE);
	C64_CHECK(c64_vm_page_generation(vm, 0) == gen);
	uint32_t word = 0;
	C64_CHECK(c64_vm_fetch(vm, 4096, &word, &fault) == C64_OK && word == 0x07060504);
	C64_CHECK(c64_vm_fetch(vm, 4097, &word, &fault) == C64_ERR_ALIGNMENT &&
				fault.kind == C64_FAULT_ALIGNMENT);
	C64_CHECK(c64_vm_fetch(vm, 0, &word, &fault) == C64_ERR_PERMISSION &&
				fault.access == C64_ACCESS_FETCH);
	C64_REQUIRE(c64_vm_protect(vm, second, 3) == C64_OK);
	C64_CHECK(c64_vm_read(vm, 4093, out, 8, nullptr) == C64_OK && !memcmp(bytes, out, 8));
	C64_CHECK(c64_vm_write(vm, UINT64_MAX - 2, bytes, 8, &fault) == C64_ERR_NOT_FOUND);
	C64_CHECK(c64_vm_read(vm, 0, nullptr, 0, nullptr) == C64_OK);
	c64_test_begin("snapshot pages and epochs survive independent protect, unmap, remap and writes");
	c64_vm *copy;
	C64_REQUIRE(c64_vm_clone(vm, &copy) == C64_OK);
	C64_CHECK(c64_vm_page_generation(copy, 4096) == c64_vm_page_generation(vm, 4096));
	C64_CHECK(c64_vm_unmap(vm, hole) == C64_OK);
	C64_CHECK(c64_vm_unmap(vm, (c64_guest_range){{4096}, {8192}}) == C64_OK);
	C64_CHECK(c64_vm_read(vm, 4096, out, 1, &fault) == C64_ERR_NOT_FOUND);
	C64_CHECK(c64_vm_read(copy, 4093, out, 8, nullptr) == C64_OK && !memcmp(bytes, out, 8));
	C64_CHECK(c64_vm_map(vm, second, 3) == C64_OK);
	C64_CHECK(c64_vm_read(vm, 4096, out, 1, nullptr) == C64_OK && out[0] == 0);
	c64_guest_range sparse = {{(UINT64_C(1) << 48) - 4096}, {4096}};
	C64_CHECK(c64_vm_map(vm, sparse, 3) == C64_OK);
	C64_CHECK(c64_vm_write(vm, (UINT64_C(1) << 48) - 4, bytes, 8, &fault) == C64_ERR_NOT_FOUND &&
				fault.address.value == (UINT64_C(1) << 48));
	c64_vm_destroy(copy);
	c64_vm_destroy(vm);

	c64_test_begin("hybrid direct-VA aperture stays open across high-address mappings");
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	c64_guest_range low = {{0x100000}, {4096}};
	c64_guest_range high = {{C64_APERTURE + 0x10000}, {4096}};
	C64_REQUIRE(c64_vm_map(vm, low, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	c64_direct_open(vm, C64_VA_AUTO);
	bool had_direct = vm->direct.mapping != nullptr;
	C64_REQUIRE(c64_vm_map(vm, high, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	C64_CHECK(!had_direct || vm->direct.mapping != nullptr);
	C64_CHECK(c64_vm_write(vm, low.start.value, bytes, 8, nullptr) == C64_OK);
	C64_CHECK(c64_vm_write(vm, high.start.value, bytes, 8, nullptr) == C64_OK);
	memset(out, 0, sizeof(out));
	C64_CHECK(c64_vm_read(vm, low.start.value, out, 8, nullptr) == C64_OK && !memcmp(out, bytes, 8));
	memset(out, 0, sizeof(out));
	C64_CHECK(c64_vm_read(vm, high.start.value, out, 8, nullptr) == C64_OK && !memcmp(out, bytes, 8));
	C64_REQUIRE(c64_vm_protect(vm, high, C64_PERM_READ) == C64_OK);
	C64_CHECK(!had_direct || vm->direct.mapping != nullptr);
	C64_REQUIRE(c64_vm_unmap(vm, high) == C64_OK);
	C64_CHECK(!had_direct || vm->direct.mapping != nullptr);
	C64_CHECK(c64_vm_read(vm, low.start.value, out, 8, nullptr) == C64_OK && !memcmp(out, bytes, 8));

	c64_test_begin("external host-buffer mapping preserves host memory on unmap");
	alignas(4096) uint8_t host_buf[8192];
	memset(host_buf, 0x5a, sizeof(host_buf));
	uint64_t gva = 0;
	size_t mapped_sz = 0;
	C64_REQUIRE(c64_vm_map_host_buffer(vm, host_buf + 37, 4100, C64_PERM_READ | C64_PERM_WRITE,
										&gva, &mapped_sz) == C64_OK);
	C64_CHECK((gva & 4095u) == 37u && mapped_sz == 8192u);
	C64_CHECK(c64_vm_write(vm, gva, bytes, 8, nullptr) == C64_OK);
	C64_CHECK(!memcmp(host_buf + 37, bytes, 8));
	memset(out, 0, sizeof(out));
	C64_CHECK(c64_vm_read(vm, gva, out, 8, nullptr) == C64_OK && !memcmp(out, bytes, 8));
	c64_guest_range host_r = {{gva & ~UINT64_C(4095)}, {mapped_sz}};
	C64_REQUIRE(c64_vm_unmap(vm, host_r) == C64_OK);
	C64_CHECK(c64_vm_read(vm, gva, out, 1, &fault) == C64_ERR_NOT_FOUND);
	/* External backing must remain intact and un-munmapped after guest unmap. */
	C64_CHECK(!memcmp(host_buf + 37, bytes, 8) && host_buf[0] == 0x5a);

	c64_test_begin("write-only direct-VA pages clear direct.permissions and reject libc thunks safely");
	c64_guest_range wo = {{0x200000}, {4096}};
	C64_REQUIRE(c64_vm_map(vm, wo, C64_PERM_WRITE) == C64_OK);
	C64_CHECK(!had_direct || vm->direct.mapping != nullptr);
	if (vm->direct.permissions)
		C64_CHECK(vm->direct.permissions[wo.start.value >> 12] == 0);
	C64_CHECK(c64_vm_write(vm, wo.start.value, bytes, 8, &fault) == C64_OK);
	C64_CHECK(c64_vm_read(vm, wo.start.value, out, 8, &fault) == C64_ERR_PERMISSION);
	c64_native_frame fake = {.vm = vm, .bias = vm->direct.bias};
	C64_CHECK(c64_native_libc_thunk(&fake, wo.start.value, low.start.value, 8, C64_LIBC_MEMMOVE) == 0);
	C64_CHECK(c64_native_libc_thunk(&fake, wo.start.value, 0x33, 8, C64_LIBC_MEMSET) == 0);
	C64_REQUIRE(c64_vm_protect(vm, wo, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	if (vm->direct.permissions)
		C64_CHECK(vm->direct.permissions[wo.start.value >> 12] == (C64_PERM_READ | C64_PERM_WRITE));
	memset(out, 0, sizeof(out));
	C64_CHECK(c64_vm_read(vm, wo.start.value, out, 8, &fault) == C64_OK && !memcmp(out, bytes, 8));
#ifdef __linux__
	{
		char tmpl[] = "/tmp/c64-wo-XXXXXX";
		int fd = mkstemp(tmpl);
		C64_REQUIRE(fd >= 0);
		unlink(tmpl);
		C64_REQUIRE(ftruncate(fd, 4096) == 0);
		c64_guest_range wo_sh = {{0x210000}, {4096}};
		C64_REQUIRE(c64_vm_map_shared(vm, wo_sh, C64_PERM_WRITE, fd, 0, true) == C64_OK);
		C64_CHECK(!had_direct || vm->direct.mapping != nullptr);
		if (vm->direct.permissions)
			C64_CHECK(vm->direct.permissions[wo_sh.start.value >> 12] == 0);
		C64_CHECK(c64_native_libc_thunk(&fake, wo_sh.start.value, low.start.value, 8,
										C64_LIBC_MEMMOVE) == 0);
		C64_CHECK(c64_vm_write(vm, wo_sh.start.value, bytes, 8, &fault) == C64_OK);
		C64_CHECK(c64_vm_read(vm, wo_sh.start.value, out, 8, &fault) == C64_ERR_PERMISSION);
		uint8_t file_bytes[8] = {0};
		C64_CHECK(pread(fd, file_bytes, 8, 0) == 8 && !memcmp(file_bytes, bytes, 8));
		C64_REQUIRE(c64_vm_unmap(vm, wo_sh) == C64_OK);
		/* Hold the middle page across a batched unmap, as a futex waiter can. */
		C64_REQUIRE(ftruncate(fd, 5 * C64_PAGE_SIZE) == 0);
		C64_REQUIRE(pwrite(fd, bytes, 8, 2 * C64_PAGE_SIZE) == 8);
		c64_guest_range file = {{0x300000}, {5 * C64_PAGE_SIZE}};
		C64_REQUIRE(c64_vm_map_private_file(vm, file, C64_PERM_READ, fd, 0, true) == C64_OK);
		c64_page *held = c64_translate_page(vm, (file.start.value >> 12) + 2);
		C64_REQUIRE(held && held->private_file);
		__atomic_add_fetch(&held->refs, 1, __ATOMIC_RELAXED);
		C64_REQUIRE(c64_vm_unmap(vm, file) == C64_OK);
		C64_CHECK(held->refs == 1 && !memcmp(held->shared_host, bytes, 8));
		c64_page_free(held);
		/* PE-style RW->RX private_file admits static_code; RX->RW->RX taints it. */
		c64_guest_range pe_code = {{0x320000}, {C64_PAGE_SIZE}};
		C64_REQUIRE(c64_vm_map_private_file(vm, pe_code, C64_PERM_READ | C64_PERM_WRITE, fd, 0,
											true) == C64_OK);
		c64_page *pp = c64_translate_page(vm, pe_code.start.value >> 12);
		C64_REQUIRE(pp && pp->private_file && !pp->static_code && !pp->smc_tainted);
		C64_REQUIRE(c64_vm_protect(vm, pe_code, C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
		C64_CHECK(pp->static_code && !pp->smc_tainted);
		C64_REQUIRE(c64_vm_protect(vm, pe_code, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_CHECK(!pp->static_code && pp->smc_tainted);
		C64_REQUIRE(c64_vm_protect(vm, pe_code, C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
		C64_CHECK(!pp->static_code && pp->smc_tainted);
		C64_REQUIRE(c64_vm_unmap(vm, pe_code) == C64_OK);
		close(fd);
	}
#endif
	c64_test_begin("fortified libc, wide-char, sincos, libm and host library thunk coverage");
	if (vm->direct.permissions) {
		c64_guest_context tctx = {0};
		c64_native_frame tf = {.ctx = &tctx, .vm = vm, .bias = vm->direct.bias};
		uint64_t dst = wo.start.value, src = low.start.value;
		/* __memcpy_chk: valid copy succeeds; overflow defers to guest __chk_fail. */
		tctx.x[3] = 8;
		C64_CHECK(c64_native_libc_thunk(&tf, dst, src, 8, C64_LIBC_MEMCPY_CHK) == 1 &&
					tf.thunk_ret == dst);
		tctx.x[3] = 4;
		C64_CHECK(c64_native_libc_thunk(&tf, dst, src, 8, C64_LIBC_MEMCPY_CHK) == 0);
		/* __memset_chk and bzero */
		tctx.x[3] = 16;
		C64_CHECK(c64_native_libc_thunk(&tf, dst, 0x7au, 16, C64_LIBC_MEMSET_CHK) == 1);
		tctx.x[3] = 8;
		C64_CHECK(c64_native_libc_thunk(&tf, dst, 0x7au, 16, C64_LIBC_MEMSET_CHK) == 0);
		C64_CHECK(c64_native_libc_thunk(&tf, dst, 16, 0, C64_LIBC_BZERO) == 1);
		uint8_t zbuf[16] = {1};
		C64_CHECK(c64_vm_read(vm, dst, zbuf, 16, nullptr) == C64_OK && zbuf[0] == 0 && zbuf[15] == 0);
		/* __strcpy_chk and strcasecmp / strncasecmp (ASCII + non-ASCII fallback) */
		const char s1[] = "HelloWorld", s2[] = "helloworld", s_utf8[] = "\xc3\xa9";
		C64_REQUIRE(c64_vm_write(vm, src, s1, sizeof(s1), nullptr) == C64_OK);
		C64_CHECK(c64_native_libc_thunk(&tf, dst, src, sizeof(s1) - 1, C64_LIBC_STRCPY_CHK) == 0);
		C64_CHECK(c64_native_libc_thunk(&tf, dst, src, sizeof(s1), C64_LIBC_STRCPY_CHK) == 1);
		C64_REQUIRE(c64_vm_write(vm, src + 64, s2, sizeof(s2), nullptr) == C64_OK);
		C64_CHECK(c64_native_libc_thunk(&tf, dst, src + 64, 0, C64_LIBC_STRCASECMP) == 1 &&
					tf.thunk_ret == 0);
		C64_CHECK(c64_native_libc_thunk(&tf, dst, src + 64, 5, C64_LIBC_STRNCASECMP) == 1 &&
					tf.thunk_ret == 0);
		C64_REQUIRE(c64_vm_write(vm, src + 128, s_utf8, sizeof(s_utf8), nullptr) == C64_OK);
		C64_CHECK(c64_native_libc_thunk(&tf, dst, src + 128, 0, C64_LIBC_STRCASECMP) == 0);
		/* Wide-char memory and string thunks */
		uint32_t wdata[4] = {0x41, 0x42, 0x43, 0};
		C64_REQUIRE(c64_vm_write(vm, src + 256, wdata, sizeof(wdata), nullptr) == C64_OK);
		C64_CHECK(c64_native_libc_thunk(&tf, dst + 256, src + 256, 4, C64_LIBC_WMEMCPY) == 1);
		C64_CHECK(c64_native_libc_thunk(&tf, dst + 256, 0, 0, C64_LIBC_WCSLEN) == 1 &&
					tf.thunk_ret == 3);
		C64_CHECK(c64_native_libc_thunk(&tf, dst + 256, src + 256, 4, C64_LIBC_WMEMCMP) == 1 &&
					tf.thunk_ret == 0);
		C64_CHECK(c64_native_libc_thunk(&tf, dst + 256, 0x55, 3, C64_LIBC_WMEMSET) == 1);
		C64_CHECK(c64_native_libc_thunk(&tf, dst + 256, src + 256, 3, C64_LIBC_WMEMCMP) == 1 &&
					(int64_t)tf.thunk_ret > 0);
		/* sincos / sincosf + extended libm (fma, scalbn, tgamma, remainderf) */
		double angle = 0.5, sv = 0.0, cv = 0.0;
		memcpy(&tctx.v[0], &angle, sizeof(angle));
		C64_CHECK(c64_native_libc_thunk(&tf, dst + 512, dst + 520, 0, C64_LIBC_SINCOS) == 1);
		C64_CHECK(c64_vm_read(vm, dst + 512, &sv, sizeof(sv), nullptr) == C64_OK);
		C64_CHECK(c64_vm_read(vm, dst + 520, &cv, sizeof(cv), nullptr) == C64_OK);
		C64_CHECK(fabs(sv - sin(angle)) < 1e-12 && fabs(cv - cos(angle)) < 1e-12);
		double fa = 2.0, fb = 3.0, fc = 4.5, fout = 0.0;
		memcpy(&tctx.v[0], &fa, sizeof(fa));
		memcpy(&tctx.v[1], &fb, sizeof(fb));
		memcpy(&tctx.v[2], &fc, sizeof(fc));
		C64_CHECK(c64_native_libc_thunk(&tf, 0, 0, 0, C64_LIBM_FMA) == 1);
		memcpy(&fout, &tctx.v[0], sizeof(fout));
		C64_CHECK(fabs(fout - 10.5) < 1e-12);
		C64_CHECK(c64_native_libc_thunk(&tf, 2, 0, 0, C64_LIBM_SCALBN) == 1);
		memcpy(&fout, &tctx.v[0], sizeof(fout));
		C64_CHECK(fabs(fout - 42.0) < 1e-12);
		C64_CHECK(c64_native_libm_table() != nullptr);
	}
	C64_CHECK(c64_host_thunk_matches_soname("liblz4.so.1"));
	C64_CHECK(c64_host_thunk_matches_soname("libbrotlidec.so.1"));
	C64_CHECK(c64_host_thunk_matches_soname("libbrotlienc.so.1"));
	C64_CHECK(c64_host_thunk_matches_soname("liblzma.so.5"));
	C64_CHECK(c64_host_thunk_matches_soname("libbz2.so.1.0"));
	C64_CHECK(c64_host_thunk_matches_soname("libwebp.so.7"));
	C64_CHECK(c64_host_thunk_matches_soname("libxxhash.so.0"));
	c64_vm_destroy(vm);

	c64_test_begin("vm-thunk-lifecycle-isolation");
	/* Repeated create/destroy exceeding CB_SLOT_MAX (64) must reclaim slots on c64_vm_destroy. */
	for (unsigned i = 0; i < 80; ++i) {
		c64_vm *v = nullptr;
		C64_REQUIRE(c64_vm_create(48, &v) == C64_OK);
		c64_vm_register_thunk_pc(v, 0x10000u + (uint64_t)i * 4u, C64_LIBC_MEMCPY, false);
		void *cb = c64_thunk_callback_alloc(v, 0x20000u + (uint64_t)i * 4u);
		C64_CHECK(cb != nullptr);
		c64_vm_destroy(v);
	}
	/* Two live VMs with the same guest callback PC must stay isolated by vm->id. */
	c64_vm *va = nullptr, *vb = nullptr;
	C64_REQUIRE(c64_vm_create(48, &va) == C64_OK);
	C64_REQUIRE(c64_vm_create(48, &vb) == C64_OK);
	C64_CHECK(va->id != vb->id);
	c64_vm_register_thunk_pc(va, 0x10000u, C64_LIBC_MEMCPY, false);
	c64_vm_register_thunk_pc(vb, 0x10000u, C64_LIBC_MEMCPY, false);
	void *cba = c64_thunk_callback_alloc(va, 0x30000u);
	void *cbb = c64_thunk_callback_alloc(vb, 0x30000u);
	C64_CHECK(cba != nullptr && cbb != nullptr && cba != cbb);
	c64_vm_destroy(va);
	c64_vm_destroy(vb);

	c64_test_begin("vm-tbi0-top-byte-ignore");
	c64_vm *tv = nullptr;
	C64_REQUIRE(c64_vm_create(48, &tv) == C64_OK);
	C64_REQUIRE(c64_vm_map(tv, (c64_guest_range){{0x20000u}, {4096u}},
							C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC) == C64_OK);
	uint64_t tagged_scudo = (UINT64_C(0x02) << 56) | 0x20040u;
	uint64_t tagged_bionic = (UINT64_C(0xb4) << 56) | 0x20040u;
	uint64_t kernel_addr = (UINT64_C(0xff) << 56) | (UINT64_C(1) << 55) | 0x20040u;
	uint32_t insn_in = 0xd503201fu, insn_out = 0;
	C64_CHECK(c64_vm_write(tv, tagged_scudo, &insn_in, sizeof(insn_in), nullptr) == C64_OK);
	C64_CHECK(c64_vm_read(tv, tagged_bionic, &insn_out, sizeof(insn_out), nullptr) == C64_OK &&
				insn_out == insn_in);
	insn_out = 0;
	C64_CHECK(c64_vm_read(tv, 0x20040u, &insn_out, sizeof(insn_out), nullptr) == C64_OK &&
				insn_out == insn_in);
	insn_out = 0;
	C64_CHECK(c64_vm_fetch(tv, tagged_scudo, &insn_out, nullptr) == C64_OK &&
				insn_out == insn_in);
	C64_CHECK(c64_vm_probe(tv, tagged_scudo, 4, C64_ACCESS_WRITE, 4, nullptr) == C64_OK);
	C64_CHECK(c64_vm_host_ptr(tv, tagged_bionic, 4, C64_ACCESS_READ) != nullptr);
	/* Bit 55 == 1 (kernel space) must NOT be untagged by TBI0. */
	C64_CHECK(c64_vm_probe(tv, kernel_addr, 4, C64_ACCESS_READ, 4, nullptr) == C64_ERR_NOT_FOUND);
	c64_vm_destroy(tv);

	c64_test_begin("vm-wide-direct-va-lifecycle");
	c64_vm *wv = nullptr;
	C64_REQUIRE(c64_vm_create(48, &wv) == C64_OK);
	wv->prefer_wide_aperture = true;
	c64_guest_range wlo = {{0x100000u}, {4096u}};
	C64_REQUIRE(c64_vm_map(wv, wlo, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	c64_direct_open(wv, C64_VA_EXACT);
	if (wv->direct.mapping && (wv->direct.flags & C64_WIDE_APERTURE)) {
		C64_CHECK(!(wv->direct.flags & C64_INDEX_GUARD));
		C64_CHECK(c64_vm_aperture(wv) == C64_WIDE_APERTURE_SIZE);
		c64_guest_range at_1t = {{UINT64_C(1) << 40}, {4096u}};
		c64_guest_range at_top = {{C64_WIDE_APERTURE_SIZE - 4096u}, {4096u}};
		c64_guest_range above_4t = {{C64_WIDE_APERTURE_SIZE + 0x10000u}, {4096u}};
		C64_REQUIRE(c64_vm_map(wv, at_1t, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_REQUIRE(c64_vm_map(wv, at_top, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_REQUIRE(c64_vm_map(wv, above_4t, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_CHECK(c64_vm_write(wv, at_1t.start.value, bytes, 8, nullptr) == C64_OK);
		C64_CHECK(c64_vm_write(wv, at_top.start.value, bytes, 8, nullptr) == C64_OK);
		C64_CHECK(c64_vm_write(wv, above_4t.start.value, bytes, 8, nullptr) == C64_OK);
		memset(out, 0, sizeof(out));
		C64_CHECK(c64_vm_read(wv, at_1t.start.value, out, 8, nullptr) == C64_OK &&
					!memcmp(out, bytes, 8));
		memset(out, 0, sizeof(out));
		C64_CHECK(c64_vm_read(wv, at_top.start.value, out, 8, nullptr) == C64_OK &&
					!memcmp(out, bytes, 8));
		memset(out, 0, sizeof(out));
		C64_CHECK(c64_vm_read(wv, above_4t.start.value, out, 8, nullptr) == C64_OK &&
					!memcmp(out, bytes, 8));
		/* External host buffers must map above the 4 TiB wide Direct-VA aperture. */
		alignas(4096) uint8_t whost[4096];
		memset(whost, 0x3c, sizeof(whost));
		uint64_t wgva = 0;
		size_t wmsz = 0;
		C64_REQUIRE(c64_vm_map_host_buffer(wv, whost, sizeof(whost), C64_PERM_READ | C64_PERM_WRITE,
											&wgva, &wmsz) == C64_OK);
		C64_CHECK(wgva >= C64_WIDE_APERTURE_SIZE && wmsz == sizeof(whost));
		C64_CHECK(c64_vm_write(wv, wgva, bytes, 8, nullptr) == C64_OK && !memcmp(whost, bytes, 8));
		C64_REQUIRE(c64_vm_unmap(wv, (c64_guest_range){{wgva}, {wmsz}}) == C64_OK);
		/* Fork child must isolate memfd and keep wide Direct-VA intact. */
		c64_fork_copy fcopy = {0};
		C64_REQUIRE(c64_direct_fork_child(wv, &fcopy));
		memset(out, 0, sizeof(out));
		C64_CHECK(c64_vm_read(wv, at_1t.start.value, out, 8, nullptr) == C64_OK &&
					!memcmp(out, bytes, 8));
		C64_REQUIRE(c64_vm_unmap(wv, at_1t) == C64_OK);
		C64_REQUIRE(c64_vm_unmap(wv, at_top) == C64_OK);
		C64_REQUIRE(c64_vm_unmap(wv, above_4t) == C64_OK);
		/* Exec transfer preserves wide Direct-VA when new_vm opts in. */
		c64_vm *wv2 = nullptr;
		C64_REQUIRE(c64_vm_create(48, &wv2) == C64_OK);
		wv2->prefer_wide_aperture = true;
		C64_REQUIRE(c64_vm_map(wv2, wlo, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_REQUIRE(c64_direct_transfer_exec(wv, wv2));
		C64_CHECK((wv2->direct.flags & C64_WIDE_APERTURE) != 0 && !wv->direct.mapping);
		c64_vm_destroy(wv2);
	}
	c64_vm_destroy(wv);

	c64_test_begin("36-bit biased 64 GiB Direct-VA aperture and anon_mmap promotion");
	C64_CHECK(c64_aperture_bits_from_flags(C64_DIRECT_VA) == 35u);
	C64_CHECK(c64_aperture_bits_from_flags(C64_DIRECT_VA | C64_WIDE_APERTURE) == 42u);
	C64_CHECK(c64_aperture_bits_from_flags(C64_DIRECT_VA | C64_BIASED | C64_WIDE_APERTURE) == 36u);
	C64_CHECK(c64_aperture_from_flags(C64_DIRECT_VA | C64_BIASED | C64_WIDE_APERTURE) ==
				C64_MID_APERTURE_SIZE);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define C64_VM_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define C64_VM_TEST_SANITIZED 1
#endif
#endif
#if defined(__linux__) && !defined(C64_VM_TEST_SANITIZED)
	{
		const char *saved_env = getenv("CRAFT64_TEST_WIDE_VA");
		char saved_buf[32] = {0};
		bool had_env = saved_env != nullptr;
		if (had_env)
			snprintf(saved_buf, sizeof(saved_buf), "%s", saved_env);
		setenv("CRAFT64_TEST_WIDE_VA", "36", 1);
		c64_vm *mv = nullptr;
		C64_REQUIRE(c64_vm_create(48, &mv) == C64_OK);
		/* Map a 64 KiB slim anonymous stack right below Darwin commpage (64 GiB - 128 KiB). */
		c64_guest_range dstack = {{UINT64_C(0x0000000ffffe0000)}, {65536}};
		C64_REQUIRE(c64_vm_map_zero_slim(mv, dstack, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_REQUIRE(c64_vm_write(mv, dstack.start.value + 4096, bytes, 8, nullptr) == C64_OK);
		c64_direct_open(mv, C64_VA_AUTO);
		if (mv->direct.mapping && (mv->direct.flags & C64_WIDE_APERTURE) &&
			(mv->direct.flags & C64_BIASED)) {
			C64_CHECK(c64_vm_aperture_bits(mv) == 36u);
			C64_CHECK(!(mv->direct.flags & C64_INDEX_GUARD));
			C64_CHECK(!mv->has_high_va);
			c64_page *dp = c64_translate_page(mv, (dstack.start.value + 4096) >> 12);
			uint8_t *direct_ptr = (uint8_t *)(mv->direct.bias + dstack.start.value + 4096);
			C64_REQUIRE(dp && ((!dp->anon_mmap && !dp->shared_host) ||
								(dp->anon_mmap && dp->direct_borrowed &&
								dp->shared_host == direct_ptr)));
			C64_CHECK(!memcmp(direct_ptr, bytes, 8));
			direct_ptr[0] ^= 0xffu;
			memset(out, 0, sizeof(out));
			C64_CHECK(c64_vm_read(mv, dstack.start.value + 4096, out, 8, nullptr) == C64_OK &&
						out[0] == (uint8_t)(bytes[0] ^ 0xffu));
		}
		c64_vm_destroy(mv);
		if (had_env)
			setenv("CRAFT64_TEST_WIDE_VA", saved_buf, 1);
		else
			unsetenv("CRAFT64_TEST_WIDE_VA");
	}
#endif
	{
		c64_test_begin("Sv39 high-VA 1 GiB windows: lifecycle, mprotect re-adoption, dontneed, and JIT execution");
		c64_vm *hv = nullptr;
		C64_REQUIRE(c64_vm_create(48, &hv) == C64_OK);
		c64_direct_open(hv, C64_VA_AUTO);
		const int64_t *empty_tab = c64_hi_win_empty_table();
		C64_REQUIRE(empty_tab != nullptr);
		const uint64_t hi_slot = 40u; /* 40 GiB: above 32 GiB Sv39 aperture, inside 4 TiB hi_win */
		const uint64_t hi_addr = hi_slot << C64_HI_WIN_SHIFT;
		const uint64_t hi_size = 2u * C64_PAGE_SIZE;
		C64_REQUIRE(c64_vm_map_zero_slim(hv, (c64_guest_range){{hi_addr}, {hi_size}},
										C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_REQUIRE(c64_vm_write(hv, hi_addr + 64, bytes, sizeof(bytes), nullptr) == C64_OK);
		uint8_t *w_host = nullptr;
		const uint8_t *w_perm = nullptr;
		if (c64_hi_win_lookup_slot(hv, hi_slot, &w_host, &w_perm)) {
			C64_CHECK(!memcmp(w_host + 64, bytes, sizeof(bytes)));
			C64_CHECK((w_perm[0] & (C64_PERM_READ | C64_PERM_WRITE)) ==
					(C64_PERM_READ | C64_PERM_WRITE));
			/* PROT_NONE -> RW must re-adopt into hi_win and preserve contents. */
			C64_REQUIRE(c64_vm_protect(hv, (c64_guest_range){{hi_addr}, {hi_size}}, 0) == C64_OK);
			C64_CHECK(w_perm[0] == 0);
			C64_REQUIRE(c64_vm_protect(hv, (c64_guest_range){{hi_addr}, {hi_size}},
									C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			C64_CHECK((w_perm[0] & (C64_PERM_READ | C64_PERM_WRITE)) ==
					(C64_PERM_READ | C64_PERM_WRITE));
			memset(out, 0, sizeof(out));
			C64_REQUIRE(c64_vm_read(hv, hi_addr + 64, out, sizeof(out), nullptr) == C64_OK);
			C64_CHECK(!memcmp(out, bytes, sizeof(bytes)));
			/* PROT_EXEC must reflect C64_PERM_EXEC in win->perm for SMC trapping. */
			C64_REQUIRE(c64_vm_protect(hv, (c64_guest_range){{hi_addr}, {C64_PAGE_SIZE}},
									C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
			C64_CHECK((w_perm[0] & C64_PERM_EXEC) != 0);
			C64_REQUIRE(c64_vm_protect(hv, (c64_guest_range){{hi_addr}, {C64_PAGE_SIZE}},
									C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			/* MADV_DONTNEED zeroes high-VA window pages cleanly. */
			C64_CHECK(c64_hi_win_madvise_dontneed(hv, (c64_guest_range){{hi_addr}, {C64_PAGE_SIZE}}));
			C64_REQUIRE(c64_vm_read(hv, hi_addr + 64, out, sizeof(out), nullptr) == C64_OK);
			uint8_t zero8[8] = {0};
			C64_CHECK(!memcmp(out, zero8, sizeof(zero8)));
			/* Unmap clears win->perm. */
			C64_REQUIRE(c64_vm_unmap(hv, (c64_guest_range){{hi_addr}, {hi_size}}) == C64_OK);
			C64_CHECK(w_perm[0] == 0);
			/* High-VA MAP_PRIVATE file mapping borrows hi_win directly with COW isolation. */
			char ppath[] = "/tmp/craft64-hiwin-pf-XXXXXX";
			int pfd = mkstemp(ppath);
			C64_REQUIRE(pfd >= 0);
			C64_CHECK(unlink(ppath) == 0);
			uint8_t fbuf[C64_PAGE_SIZE];
			memset(fbuf, 0x5a, sizeof(fbuf));
			memcpy(fbuf + 128, bytes, sizeof(bytes));
			C64_REQUIRE(write(pfd, fbuf, sizeof(fbuf)) == (ssize_t)sizeof(fbuf));
			const uint64_t pf_addr = hi_addr + 4u * C64_PAGE_SIZE;
			C64_REQUIRE(c64_vm_map_private_file(hv, (c64_guest_range){{pf_addr}, {C64_PAGE_SIZE}},
												C64_PERM_READ | C64_PERM_WRITE, pfd, 0, true) ==
						C64_OK);
			C64_CHECK(!memcmp(w_host + 4u * C64_PAGE_SIZE + 128, bytes, sizeof(bytes)));
			C64_CHECK((w_perm[4] & (C64_PERM_READ | C64_PERM_WRITE)) ==
					(C64_PERM_READ | C64_PERM_WRITE));
			const uint8_t cow_pat[8] = {0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4};
			C64_REQUIRE(c64_vm_write(hv, pf_addr + 128, cow_pat, sizeof(cow_pat), nullptr) ==
						C64_OK);
			C64_CHECK(!memcmp(w_host + 4u * C64_PAGE_SIZE + 128, cow_pat, sizeof(cow_pat)));
			uint8_t orig_file[8] = {0};
			C64_REQUIRE(pread(pfd, orig_file, sizeof(orig_file), 128) == (ssize_t)sizeof(orig_file));
			C64_CHECK(!memcmp(orig_file, bytes, sizeof(bytes)));
			C64_REQUIRE(c64_vm_protect(hv, (c64_guest_range){{pf_addr}, {C64_PAGE_SIZE}},
									C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
			C64_CHECK((w_perm[4] & (C64_PERM_READ | C64_PERM_EXEC)) ==
					(C64_PERM_READ | C64_PERM_EXEC));
			C64_REQUIRE(c64_vm_unmap(hv, (c64_guest_range){{pf_addr}, {C64_PAGE_SIZE}}) == C64_OK);
			C64_CHECK(w_perm[4] == 0);
			close(pfd);
		}
		c64_vm_destroy(hv);
		/* JIT vs interpreter oracle on high-VA scalar 2-way LRU + NEON ldp/uaddl/uaddw/st1 loop. */
		if (c64_native_available()) {
			const uint64_t hi_src = UINT64_C(40) << C64_HI_WIN_SHIFT;
			const uint64_t hi_dst = UINT64_C(41) << C64_HI_WIN_SHIFT;
			const uint32_t prog[] = {
				0xf9400004u, /* ldr x4, [x0] */
				0xf9000024u, /* str x4, [x1] */
				0xf9400405u, /* ldr x5, [x0, #8] */
				0xf9000425u, /* str x5, [x1, #8] */
				0x2d400400u, /* ldp s0, s1, [x0] */
				0x2e200020u, /* uaddl v0.8h, v1.8b, v0.8b */
				0x2d408801u, /* ldp s1, s2, [x0, #8] */
				0x2e211000u, /* uaddw v0.8h, v0.8h, v1.8b */
				0x2e221000u, /* uaddw v0.8h, v0.8h, v2.8b */
				0x2f1e0400u, /* ushr v0.4h, v0.4h, #2 */
				0x0e001800u, /* uzp1 v0.8b, v0.8b, v0.8b */
				0x0d9f8040u, /* st1 {v0.s}[0], [x2], #4 */
				0xd4000001u, /* svc #0 */
			};
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
			c64_engine *jit = nullptr;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			C64_REQUIRE(c64_vm_map_zero_slim(ref->vm, (c64_guest_range){{hi_src}, {C64_PAGE_SIZE}},
											C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			C64_REQUIRE(c64_vm_map_zero_slim(ref->vm, (c64_guest_range){{hi_dst}, {C64_PAGE_SIZE}},
											C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			uint8_t src_bytes[32];
			for (unsigned i = 0; i < sizeof(src_bytes); ++i)
				src_bytes[i] = (uint8_t)(i * 11u + 7u);
			C64_REQUIRE(c64_vm_write(ref->vm, hi_src, src_bytes, sizeof(src_bytes), nullptr) == C64_OK);
			ref->context.x[0] = hi_src;
			ref->context.x[1] = hi_dst;
			ref->context.x[2] = hi_dst + 32;
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.engine = C64_ENGINE_JIT;
			cfg.va_mode = C64_VA_AUTO;
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.cache_mode = C64_CACHE_OFF;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			/* Run 3 times: pass 0 triggers guard->unguard demotion, passes 1-2 run unguarded hi_win. */
			for (unsigned pass = 0; pass < 3; ++pass) {
				ref->context.pc.value = jit->context.pc.value = 0x40000;
				ref->context.x[0] = jit->context.x[0] = hi_src;
				ref->context.x[1] = jit->context.x[1] = hi_dst;
				ref->context.x[2] = jit->context.x[2] = hi_dst + 32;
				c64_report_view rv = c64_engine_run(ref, (c64_budget){false, 0});
				c64_report_view jv = c64_engine_run(jit, (c64_budget){false, 0});
				C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jv.kind == C64_EXIT_SYSCALL);
				C64_CHECK(ref->context.x[4] == jit->context.x[4] &&
						ref->context.x[5] == jit->context.x[5] &&
						ref->context.x[2] == jit->context.x[2]);
				uint8_t rb[48] = {0}, jb[48] = {0};
				C64_REQUIRE(c64_vm_read(ref->vm, hi_dst, rb, sizeof(rb), nullptr) == C64_OK);
				C64_REQUIRE(c64_vm_read(jit->vm, hi_dst, jb, sizeof(jb), nullptr) == C64_OK);
				C64_CHECK(!memcmp(rb, jb, sizeof(rb)));
			}
			/* Unmapped hi_win slot must cleanly deliver guest fault via hi_win_trap_base. */
			jit->context.pc.value = 0x40000;
			jit->context.x[0] = UINT64_C(42) << C64_HI_WIN_SHIFT;
			c64_report_view fv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(fv.kind == C64_EXIT_FAULT && fv.pc.value == 0x40000);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
}
