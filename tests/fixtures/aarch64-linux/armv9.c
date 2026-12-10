#include <arm_sve.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>

#ifndef PR_SVE_SET_VL
#define PR_SVE_SET_VL 50
#endif
#ifndef PR_SVE_GET_VL
#define PR_SVE_GET_VL 51
#endif

static int test_sve2_loop(void) {
    int32_t a[10] = {1, -2, 3, -4, 5, -6, 7, -8, 9, -10};
    int32_t b[10] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
    int32_t c[10] = {0};
    uint64_t vl = svcntw();
    if (vl != 4u)
        return 1;
    for (uint64_t i = 0; i < 10u; i += vl) {
        svbool_t pg = svwhilelt_b32(i, (uint64_t)10);
        svint32_t va = svld1_s32(pg, a + i);
        svint32_t vb = svld1_s32(pg, b + i);
        svint32_t vr = svmla_n_s32_m(pg, vb, va, 3);
        svst1_s32(pg, c + i, vr);
    }
    int64_t sum = 0;
    for (uint64_t i = 0; i < 10u; i += vl) {
        svbool_t pg = svwhilelt_b32(i, (uint64_t)10);
        sum += svaddv_s32(pg, svld1_s32(pg, c + i));
    }
    int64_t expected = 0;
    for (int i = 0; i < 10; ++i) {
        int32_t exp_i = b[i] + a[i] * 3;
        if (c[i] != exp_i)
            return 2;
        expected += exp_i;
    }
    return sum == expected ? 0 : 3;
}

static int test_sve2_fp_and_dot(void) {
    float x[6] = {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f};
    float y[6] = {0.5f, 1.5f, 2.5f, 3.5f, 4.5f, 5.5f};
    float acc = 0.0f;
    for (uint64_t i = 0; i < 6u; i += svcntw()) {
        svbool_t pg = svwhilelt_b32(i, (uint64_t)6);
        svfloat32_t vx = svld1_f32(pg, x + i);
        svfloat32_t vy = svld1_f32(pg, y + i);
        svfloat32_t prod = svmul_f32_z(pg, vx, vy);
        acc += svaddv_f32(pg, prod);
    }
    if (acc != 80.5f)
        return 4;
    uint64_t k0[2] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL};
    uint64_t k1[2] = {0x1111222233334444ULL, 0x5555666677778888ULL};
    uint64_t k2[2] = {0xa5a5a5a55a5a5a5aULL, 0x0f0f0f0ff0f0f0f0ULL};
    uint64_t out[2] = {0};
    svbool_t p64 = svptrue_b64();
    svuint64_t r = sveor3_u64(svld1_u64(p64, k0), svld1_u64(p64, k1), svld1_u64(p64, k2));
    svst1_u64(p64, out, r);
    if (out[0] != (k0[0] ^ k1[0] ^ k2[0]) || out[1] != (k0[1] ^ k1[1] ^ k2[1]))
        return 5;
    return 0;
}

static int test_armv9_asm(void) {
    /* MOPS copy + set */
    uint8_t src[32], dst[32];
    for (unsigned i = 0; i < 32; ++i)
        src[i] = (uint8_t)(i * 7u + 3u);
    uint8_t *d = dst, *s = src;
    uint64_t n = 32;
    __asm__ volatile(
        "cpyp [%0]!, [%1]!, %2!\n"
        "cpym [%0]!, [%1]!, %2!\n"
        "cpye [%0]!, [%1]!, %2!\n"
        : "+r"(d), "+r"(s), "+r"(n)
        :
        : "cc", "memory");
    if (n != 0 || memcmp(src, dst, 32) != 0)
        return 6;
    d = dst;
    n = 16;
    uint64_t fill = 0x5au;
    __asm__ volatile(
        "setp [%0]!, %1!, %2\n"
        "setm [%0]!, %1!, %2\n"
        "sete [%0]!, %1!, %2\n"
        : "+r"(d), "+r"(n)
        : "r"(fill)
        : "cc", "memory");
    for (unsigned i = 0; i < 16; ++i)
        if (dst[i] != 0x5au)
            return 7;

    /* DIT + LRCPC2 */
    uint64_t dit1 = 0, dit0 = 1, word = 0, store_val = 0x1122334455667788ULL;
    uint64_t slot[2] = {0, 0};
    __asm__ volatile(
        "msr dit, #1\n"
        "mrs %0, dit\n"
        "msr dit, #0\n"
        "mrs %1, dit\n"
        "stlur %3, [%4, #8]\n"
        "ldapur %2, [%4, #8]\n"
        : "=&r"(dit1), "=&r"(dit0), "=&r"(word)
        : "r"(store_val), "r"(slot)
        : "memory");
    if (dit1 != (1ULL << 24) || dit0 != 0 || word != store_val)
        return 8;

    /* HBC (bc.eq) */
    uint64_t branch_res = 0;
    __asm__ volatile(
        "cmp xzr, xzr\n"
        ".inst 0x54000050\n" /* bc.eq .+8 */
        "mov %0, #99\n"
        "add %0, %0, #42\n"
        : "+r"(branch_res)
        :
        : "cc");
    if (branch_res != 42)
        return 9;

    /* SHA3 EOR3 + BF16 BFCVT + I8MM SMMLA */
    uint32_t mmla_out[4] = {0};
    uint8_t ma[16] = {1, 2, 3, 4, 5, 6, 7, 8, 2, 1, 2, 1, 2, 1, 2, 1};
    uint8_t mb[16] = {1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2};
    __asm__ volatile(
        "ld1 {v1.16b}, [%0]\n"
        "ld1 {v2.16b}, [%1]\n"
        "movi v0.4s, #0\n"
        "smmla v0.4s, v1.16b, v2.16b\n"
        "st1 {v0.4s}, [%2]\n"
        :
        : "r"(ma), "r"(mb), "r"(mmla_out)
        : "v0", "v1", "v2", "memory");
    if (mmla_out[0] != 36u || mmla_out[1] != 72u || mmla_out[2] != 12u || mmla_out[3] != 24u)
        return 10;

    return 0;
}

int main(void) {
    if (prctl(PR_SVE_SET_VL, 16, 0, 0, 0) != 16 || prctl(PR_SVE_GET_VL, 0, 0, 0, 0) != 16)
        return 20;
    unsigned long hw = getauxval(AT_HWCAP);
    unsigned long hw2 = getauxval(AT_HWCAP2);
    if (!(hw & (1UL << 22)) || !(hw2 & (1UL << 1))) /* HWCAP_SVE | HWCAP2_SVE2 */
        return 21;
    int rc = test_sve2_loop();
    if (rc)
        return rc;
    rc = test_sve2_fp_and_dot();
    if (rc)
        return rc;
    rc = test_armv9_asm();
    if (rc)
        return rc;
    puts("armv9 ok");
    return 0;
}
