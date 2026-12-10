#include "jit/frontend.h"
#include "jit/rv64/rv64.h"
#include "loader/host_thunk.h"
#include "test.h"
#include "vm/vm.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <unistd.h>
#endif

void c64_test_vm(void) {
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
}
