#include "test.h"
#include "aarch64/decode.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* Independent machine words assembled with GNU AArch64 as 2.42. Table
   position pins the numeric ID. Register columns are Rd, Rn, Rm, Ra, Rt2. */
typedef struct {
    uint32_t word;
    c64_opcode opcode;
    const char *registers;
    uint64_t immediate;
} fixture;

static const fixture cases[] = {
    { 0x91400fe5, C64_OP_ADD_IMM, "x5 sp - - -", 0x3000 }, /* add x5, sp, #3, lsl #12 */
    { 0x313ffd9f, C64_OP_ADDS_IMM, "wzr w12 - - -", 4095 }, /* adds wzr, w12, #4095 */
    { 0x510007ff, C64_OP_SUB_IMM, "wsp wsp - - -", 1 }, /* sub wsp, wsp, #1 */
    { 0xf101ffe9, C64_OP_SUBS_IMM, "x9 sp - - -", 127 }, /* subs x9, sp, #127 */
    { 0x17fffffc, C64_OP_B, "- - - - -", UINT64_MAX - 15 }, /* b .-16 */
    { 0x94000007, C64_OP_BL, "- - - - -", 28 }, /* bl .+28 */
    { 0xd5032fff, C64_OP_NOP, "- - - - -", 127 }, /* hint #127 */
    { 0xd41f59c1, C64_OP_SVC, "- - - - -", 0xface }, /* svc #0xface */
    { 0xb94027e7, C64_OP_LDR, "w7 sp - - -", 36 }, /* ldr w7, [sp, #36] */
    { 0x381ffd24, C64_OP_STR, "w4 x9 - - -", UINT64_MAX }, /* strb w4, [x9, #-1]! */
    { 0xd2f7ddf5, C64_OP_MOVZ, "x21 - - - -", UINT64_C(0xbeef000000000000) }, /* movz x21, #0xbeef, lsl #48 */
    { 0x72b579aa, C64_OP_MOVK, "w10 - - - -", 0xabcd0000 }, /* movk w10, #0xabcd, lsl #16 */
    { 0x0b027c3f, C64_OP_ADD_SHIFT, "wzr w1 w2 - -", 0 }, /* add wzr, w1, w2, lsl #31 */
    { 0xab83fd3f, C64_OP_ADDS_SHIFT, "xzr x9 x3 - -", 0 }, /* adds xzr, x9, x3, asr #63 */
    { 0xcb5223ed, C64_OP_SUB_SHIFT, "x13 xzr x18 - -", 0 }, /* sub x13, xzr, x18, lsr #8 */
    { 0x6b1303ee, C64_OP_SUBS_SHIFT, "w14 wzr w19 - -", 0 }, /* subs w14, wzr, w19 */
    { 0x8adf4501, C64_OP_AND_SHIFT, "x1 x8 xzr - -", 0 }, /* and x1, x8, xzr, ror #17 */
    { 0xaa1003e5, C64_OP_ORR_SHIFT, "x5 xzr x16 - -", 0 }, /* orr x5, xzr, x16 */
    { 0x4a8c0d64, C64_OP_EOR_SHIFT, "w4 w11 w12 - -", 0 }, /* eor w4, w11, w12, asr #3 */
    { 0x6ac4047f, C64_OP_ANDS_SHIFT, "wzr w3 w4 - -", 0 }, /* ands wzr, w3, w4, ror #1 */
    { 0xb40000bf, C64_OP_CBZ, "xzr - - - -", 20 }, /* cbz xzr, .+20 */
    { 0x35ffffc4, C64_OP_CBNZ, "w4 - - - -", UINT64_MAX - 7 }, /* cbnz w4, .-8 */
    { 0x54ffffad, C64_OP_B_COND, "- - - - -", UINT64_MAX - 11 }, /* b.le .-12 */
    { 0x9000001b, C64_OP_ADRP, "x27 - - - -", 0 }, /* adrp x27, 0 */
    { 0xd65f0200, C64_OP_RET, "- x16 - - -", 0 }, /* ret x16 */
    { 0x295f9be5, C64_OP_LDP, "w5 sp - - w6", 252 }, /* ldp w5, w6, [sp, #252] */
    { 0xa8a07c49, C64_OP_STP, "x9 x2 - - xzr", UINT64_MAX - 511 }, /* stp x9, xzr, [x2], #-512 */
    { 0x92089d3f, C64_OP_AND_IMM, "sp x9 - - -", UINT64_C(0xff00ff00ff00ff00) }, /* and sp, x9, #0xff00ff00ff00ff00 */
    { 0x3200e7e8, C64_OP_ORR_IMM, "w8 wzr - - -", 0x33333333 }, /* orr w8, wzr, #0x33333333 */
    { 0xd2400c3f, C64_OP_EOR_IMM, "sp x1 - - -", 15 }, /* eor sp, x1, #0xf */
    { 0xf24103ff, C64_OP_ANDS_IMM, "xzr xzr - - -", UINT64_C(0x8000000000000000) }, /* ands xzr, xzr, #0x8000000000000000 */
    { 0x12a00242, C64_OP_MOVN, "w2 - - - -", 0xffedffff }, /* movn w2, #0x12, lsl #16 */
    { 0x8b2353ff, C64_OP_ADD_EXT, "sp sp w3 - -", 0 }, /* add sp, sp, w3, uxtw #4 */
    { 0xab24ebff, C64_OP_ADDS_EXT, "xzr sp x4 - -", 0 }, /* adds xzr, sp, x4, sxtx #2 */
    { 0x4b258fe1, C64_OP_SUB_EXT, "w1 wsp w5 - -", 0 }, /* sub w1, wsp, w5, sxtb #3 */
    { 0x6b2723e6, C64_OP_SUBS_EXT, "w6 wsp w7 - -", 0 }, /* subs w6, wsp, w7, uxth */
    { 0x934ffd43, C64_OP_SBFM, "x3 x10 - - -", 0 }, /* sbfm x3, x10, #15, #63 */
    { 0x33081829, C64_OP_BFM, "w9 w1 - - -", 0 }, /* bfm w9, w1, #8, #6 */
    { 0x53087d07, C64_OP_UBFM, "w7 w8 - - -", 0 }, /* ubfm w7, w8, #8, #31 */
    { 0xb6ffffff, C64_OP_TBZ, "xzr - - - -", UINT64_MAX - 3 }, /* tbz xzr, #63, .-4 */
    { 0x37000062, C64_OP_TBNZ, "w2 - - - -", 12 }, /* tbnz w2, #0, .+12 */
    { 0x1a9f17e4, C64_OP_CSEL, "w4 wzr wzr - -", 0 }, /* csinc w4, wzr, wzr, ne */
    { 0x9b027c20, C64_OP_MADD, "x0 x1 x2 xzr -", 0 }, /* madd x0, x1, x2, xzr */
    { 0x1b0cb56a, C64_OP_MSUB, "w10 w11 w12 w13 -", 0 }, /* msub w10, w11, w12, w13 */
    { 0x9b221023, C64_OP_SMADDL, "x3 w1 w2 x4 -", 0 }, /* smaddl x3, w1, w2, x4 */
    { 0x9b2dfd8b, C64_OP_SMSUBL, "x11 w12 w13 xzr -", 0 }, /* smsubl x11, w12, w13, xzr */
    { 0x9ba87ce6, C64_OP_UMADDL, "x6 w7 w8 xzr -", 0 }, /* umaddl x6, w7, w8, xzr */
    { 0x9ba39041, C64_OP_UMSUBL, "x1 w2 w3 x4 -", 0 }, /* umsubl x1, w2, w3, x4 */
    { 0xfa5fbbed, C64_OP_CCMP, "- xzr - - -", 31 }, /* ccmp xzr, #31, #13, lt */
    { 0xb8bfdbeb, C64_OP_LDR_SIGNED, "x11 sp wzr - -", 0 }, /* ldrsw x11, [sp, wzr, sxtw #2] */
    { 0x1ad722d5, C64_OP_LSLV, "w21 w22 w23 - -", 0 }, /* lslv w21, w22, w23 */
    { 0x9ac32441, C64_OP_LSRV, "x1 x2 x3 - -", 0 }, /* lsrv x1, x2, x3 */
    { 0x1ac52883, C64_OP_ASRV, "w3 w4 w5 - -", 0 }, /* asrv w3, w4, w5 */
    { 0x9ac82ce6, C64_OP_RORV, "x6 x7 x8 - -", 0 }, /* rorv x6, x7, x8 */
    { 0x9adf091f, C64_OP_UDIV, "xzr x8 xzr - -", 0 }, /* udiv xzr, x8, xzr */
    { 0x1aca0d2c, C64_OP_SDIV, "w12 w9 w10 - -", 0 }, /* sdiv w12, w9, w10 */
    { 0xdac00083, C64_OP_RBIT, "x3 x4 - - -", 0 }, /* rbit x3, x4 */
    { 0x5ac004a4, C64_OP_REV16, "w4 w5 - - -", 0 }, /* rev16 w4, w5 */
    { 0xdac008e6, C64_OP_REV32, "x6 x7 - - -", 0 }, /* rev32 x6, x7 */
    { 0xdac00d28, C64_OP_REV64, "x8 x9 - - -", 0 }, /* rev x8, x9 */
    { 0x5ac013ff, C64_OP_CLZ, "wzr wzr - - -", 0 }, /* clz wzr, wzr */
    { 0xd61f01c0, C64_OP_BR, "- x14 - - -", 0 }, /* br x14 */
    { 0xd63f03c0, C64_OP_BLR, "- x30 - - -", 0 }, /* blr x30 */
    { 0x9bc77cc5, C64_OP_UMULH, "x5 x6 x7 - -", 0 }, /* umulh x5, x6, x7 */
    { 0x9b4a7d28, C64_OP_SMULH, "x8 x9 x10 - -", 0 }, /* smulh x8, x9, x10 */
    { 0x0ae32c41, C64_OP_BIC_SHIFT, "w1 w2 w3 - -", 0 }, /* bic w1, w2, w3, ror #11 */
    { 0xaa231be1, C64_OP_ORN_SHIFT, "x1 xzr x3 - -", 0 }, /* orn x1, xzr, x3, lsl #6 */
    { 0xca661ca4, C64_OP_EON_SHIFT, "x4 x5 x6 - -", 0 }, /* eon x4, x5, x6, lsr #7 */
    { 0x6aa824ff, C64_OP_BICS_SHIFT, "wzr w7 w8 - -", 0 }, /* bics wzr, w7, w8, asr #9 */
    { 0x93cbfd6a, C64_OP_EXTR, "x10 x11 x11 - -", 63 }, /* extr x10, x11, x11, #63 */
    { 0x30ffffd4, C64_OP_ADR, "x20 - - - -", UINT64_MAX - 6 }, /* adr x20, .-7 */
    { 0x69e07ff7, C64_OP_LDPSW, "x23 sp - - xzr", UINT64_MAX - 255 }, /* ldpsw x23, xzr, [sp, #-256]! */
    { 0xf980c060, C64_OP_PRFM, "- x3 - - -", 384 }, /* prfm pldl1keep, [x3, #384] */
};
static_assert(C64_COUNT(cases) == C64_OPCODE_COUNT);

uint32_t c64_scalar_fixture(unsigned id) { return cases[id-1].word; }

static c64_decode_status decode(uint32_t word, c64_decoded *out) {
    const c64_guest_profile profile = c64_profile_default();
    return c64_decode((c64_guest_pc){0x12345ffc}, word, &profile, out);
}

static void register_name(c64_register r, char out[static 8]) {
    switch (r.role) {
    case C64_REG_NONE: strcpy(out, "-"); break;
    case C64_REG_GPR: (void)snprintf(out, 8, "%c%u", r.width == 64 ? 'x' : 'w', (unsigned)r.index); break;
    case C64_REG_SP: strcpy(out, r.width == 64 ? "sp" : "wsp"); break;
    case C64_REG_ZR: strcpy(out, r.width == 64 ? "xzr" : "wzr"); break;
    }
}

static void register_list(const c64_decoded *d, char out[static 48]) {
    char names[5][8];
    const c64_register regs[] = {d->rd, d->rn, d->rm, d->ra, d->rt2};
    for (size_t i = 0; i < C64_COUNT(regs); ++i) register_name(regs[i], names[i]);
    (void)snprintf(out, 48, "%s %s %s %s %s", names[0], names[1], names[2], names[3], names[4]);
}

int c64_dump_registry(void) {
    for (size_t i = 0; i < C64_COUNT(cases); ++i) {
        c64_decoded d;
        if (decode(cases[i].word, &d) != C64_DECODED) return 1;
        char registers[48];
        register_list(&d, registers);
        /* Spell out the fields so neither host pointers nor ABI padding enter the comparison. */
        printf("%u\t%s\t%u\t%" PRIx32 "\t%" PRIx32 "\t%u\t%u\t%u\t%u\t%08" PRIx32
               "\t%s\t%016" PRIx64 "\t%u/%u/%u/%u\t%u/%u/%u/%u/%u/%u/%u/%u/%u/%u/%u/%u/%u/%u\n",
               (unsigned)d.info->opcode, d.info->name, (unsigned)d.info->form, d.info->mask, d.info->value,
               d.info->effects, d.info->features, (unsigned)d.schema, (unsigned)d.form_id, d.word,
               registers, d.imm.value, d.imm.raw, (unsigned)d.imm.bits, (unsigned)d.imm.shift,
               (unsigned)d.imm.is_signed, (unsigned)d.alias, (unsigned)d.condition, (unsigned)d.select_kind,
               (unsigned)d.address_mode, (unsigned)d.shift, (unsigned)d.extend, (unsigned)d.amount,
               (unsigned)d.access_bytes, (unsigned)d.immr, (unsigned)d.imms, (unsigned)d.bit_index,
               (unsigned)d.fallback_nzcv, (unsigned)d.inverted | ((unsigned)d.subtract << 1),
               (unsigned)d.overlaps);
    }
    return 0;
}

static void registry(void) {
    const c64_guest_profile profile = c64_profile_default();
    for (size_t i = 0; i < C64_COUNT(cases); ++i) {
        const fixture *f = &cases[i];
        const c64_opcode_info *info = c64_opcode_metadata(f->opcode);
        c64_test_begin(info != nullptr ? info->name : "missing opcode");
        C64_REQUIRE(info != nullptr);
        c64_decoded d;
        C64_REQUIRE(decode(f->word, &d) == C64_DECODED);
        C64_CHECK((size_t)f->opcode == i + 1 && d.info == info && d.info->opcode == f->opcode);
        C64_CHECK(d.schema == 2 && d.form_id != 0 && d.pc.value == 0x12345ffc && d.word == f->word);
        C64_CHECK(info->features == C64_FEATURE_BASE && d.imm.value == f->immediate);
        char registers[48];
        register_list(&d, registers);
        C64_CHECK(strcmp(registers, f->registers) == 0);
        C64_CHECK((d.word & info->mask) == info->value && d.encoding_class != C64_CLASS_UNKNOWN);

        c64_guest_profile missing = profile;
        missing.features = C64_FEATURE_FP | C64_FEATURE_NEON;
        C64_CHECK(c64_decode(d.pc, f->word, &missing, &d) == C64_DECODE_UNSUPPORTED_FEATURE && d.info == info);
        for (unsigned bit = 0; bit < 32; ++bit) {
            const uint32_t toggle = UINT32_C(1) << bit;
            if ((info->mask & toggle) != 0)
                C64_CHECK(decode(f->word ^ toggle, &d) == C64_DECODE_UNALLOCATED || d.info != info);
        }
    }
    c64_test_begin("registry bounds and decoder invariants");
    C64_CHECK(c64_opcode_metadata(C64_OP_INVALID) == nullptr && c64_opcode_metadata((c64_opcode)(C64_OPCODE_COUNT + 1)) == nullptr);
    c64_decoded d;
    for (unsigned unaligned = 1; unaligned <= 3; ++unaligned) {
        C64_CHECK(c64_decode((c64_guest_pc){unaligned}, 0xffffffff, &profile, &d) == C64_DECODE_INVARIANT);
        C64_CHECK(d.pc.value == unaligned && d.word == UINT32_MAX && d.info == nullptr);
    }
    C64_CHECK(c64_decode((c64_guest_pc){0}, 0, nullptr, &d) == C64_DECODE_INVARIANT);
    C64_CHECK(c64_decode((c64_guest_pc){0}, 0, &profile, nullptr) == C64_DECODE_INVARIANT);
    C64_CHECK(decode(0, &d) == C64_DECODE_UNALLOCATED && d.info == nullptr && d.pc.value == 0x12345ffc);
}

/* Independent bit-by-bit definition: choose the longest admissible element
   by its size prefix, then ask whether each result bit is in the rotated run. */
static bool expected_mask(unsigned width, unsigned n, unsigned r, unsigned s, uint64_t *out) {
    for (unsigned element = width; element >= 2; element /= 2) {
        const unsigned prefix = (0u - 2 * element) & 63;
        if (n != (unsigned)(element == 64) || (s & ~(element - 1u)) != prefix) continue;
        const unsigned last_one = s % element;
        if (last_one == element - 1) return false;
        uint64_t value = 0;
        for (unsigned bit = 0; bit < width; ++bit)
            if ((bit + r) % element <= last_one) value |= UINT64_C(1) << bit;
        *out = value;
        return true;
    }
    return false;
}

static void logical_immediates(void) {
    c64_test_begin("all 16384 logical-immediate width/N/immr/imms combinations");
    for (unsigned sf = 0; sf <= 1; ++sf) {
        size_t admitted = 0;
        for (uint32_t field = 0; field < 8192; ++field) {
            uint64_t expected = 0;
            const unsigned r = (field >> 6) & 63, s = field & 63;
            const bool valid = expected_mask(sf == 0 ? 32 : 64, field >> 12, r, s, &expected);
            c64_decoded d;
            const c64_decode_status status = decode(0x120003ff | (sf << 31) | (field << 10), &d);
            C64_REQUIRE(status == (valid ? C64_DECODED : C64_DECODE_UNALLOCATED));
            if (!valid) continue;
            ++admitted;
            C64_CHECK(d.imm.raw == field && d.imm.bits == 13 && d.imm.value == expected);
            C64_CHECK(d.immr == r && d.imms == s && d.rd.role == C64_REG_SP && d.rn.role == C64_REG_ZR);
        }
        C64_CHECK(admitted == (sf == 0 ? 3648u : 7680u));
    }
}

static void arithmetic(void) {
    c64_test_begin("W/X shifts and inverted-register forms at every shift count");
    for (unsigned sf = 0; sf <= 1; ++sf) {
        const unsigned width = sf == 0 ? 32 : 64;
        for (unsigned family = 0; family < 3; ++family) {
            static const uint32_t bases[] = {0x0b1f03ff, 0x0a1f03ff, 0x0a3f03ff};
            for (unsigned kind = 0; kind < 4; ++kind) {
                for (unsigned amount = 0; amount < 64; ++amount) {
                    const bool valid = amount < width && (family != 0 || kind != 3);
                    c64_decoded d;
                    const uint32_t w = bases[family] | (sf << 31) | (kind << 22) | (amount << 10);
                    C64_REQUIRE(decode(w, &d) == (valid ? C64_DECODED : C64_DECODE_UNALLOCATED));
                    if (!valid) continue;
                    C64_CHECK((unsigned)d.shift == kind && d.amount == amount && d.inverted == (family == 2));
                    C64_CHECK(d.rd.role == C64_REG_ZR && d.rn.role == C64_REG_ZR && d.rm.role == C64_REG_ZR);
                    C64_CHECK(d.rd.width == width && d.rn.width == width && d.rm.width == width);
                }
            }
        }
    }

    c64_test_begin("extended-register options and shift limits in flag and nonflag forms");
    for (unsigned sf = 0; sf <= 1; ++sf) {
        for (unsigned option = 0; option < 8; ++option) {
            for (unsigned amount = 0; amount < 8; ++amount) {
                for (unsigned op = 0; op < 4; ++op) {
                    const uint32_t w = 0x0b3f03ff | (sf << 31) | (op << 29) | (option << 13) | (amount << 10);
                    const bool x_source = option == 3 || option == 7;
                    const bool valid = amount <= 4 && (sf != 0 || !x_source);
                    c64_decoded d;
                    C64_REQUIRE(decode(w, &d) == (valid ? C64_DECODED : C64_DECODE_UNALLOCATED));
                    if (!valid) continue;
                    C64_CHECK((unsigned)d.extend == option && d.amount == amount &&
                              d.rm.width == (x_source ? 64 : 32) && d.rm.role == C64_REG_ZR);
                    C64_CHECK(d.rn.role == C64_REG_SP && d.rd.role == ((op & 1) ? C64_REG_ZR : C64_REG_SP));
                }
            }
        }
    }

    c64_test_begin("add/sub immediates and all encoded register numbers");
    for (unsigned i = 0; i < 32; ++i) {
        c64_decoded d;
        const uint32_t w = 0x917ffc00 | (i << 5) | i;
        C64_REQUIRE(decode(w, &d) == C64_DECODED);
        C64_CHECK(d.imm.bits == 12 && d.imm.shift == 12 && d.imm.raw == 4095 && d.imm.value == 0xfff000);
        C64_CHECK(d.rd.index == i && d.rn.index == i && d.rd.role == (i == 31 ? C64_REG_SP : C64_REG_GPR));
        C64_REQUIRE(decode(w | 0x20000000, &d) == C64_DECODED);
        C64_CHECK(d.rd.role == (i == 31 ? C64_REG_ZR : C64_REG_GPR));
        C64_CHECK(d.rn.role == (i == 31 ? C64_REG_SP : C64_REG_GPR));
    }

    c64_test_begin("move-wide halfwords, W truncation, extract width and bitfield restrictions");
    for (unsigned sf = 0; sf <= 1; ++sf) {
        const unsigned width = sf ? 64 : 32;
        for (unsigned half = 0; half < 4; ++half) {
            const uint32_t w = 0x129fffe0 | (sf << 31) | (half << 21);
            c64_decoded d;
            C64_REQUIRE(decode(w, &d) == (half * 16 < width ? C64_DECODED : C64_DECODE_UNALLOCATED));
            if (half * 16 < width) {
                const uint64_t field = UINT64_C(0xffff) << (half * 16);
                C64_CHECK(d.imm.raw == 65535 && d.imm.shift == half * 16 &&
                          d.imm.value == (~field & (UINT64_MAX >> (64 - width))));
                C64_REQUIRE(decode(w | 0x60000000, &d) == C64_DECODED);
                C64_CHECK(d.info->opcode == C64_OP_MOVK && d.imm.value == field);
            }
        }
        for (unsigned n = 0; n <= 1; ++n) {
            for (unsigned amount = 0; amount < 64; ++amount) {
                c64_decoded d;
                const bool valid = n == sf && amount < width;
                const uint32_t w = 0x13800000 | (sf << 31) | (n << 22) | (amount << 10);
                C64_REQUIRE(decode(w, &d) == (valid ? C64_DECODED : C64_DECODE_UNALLOCATED));
                if (valid) C64_CHECK(d.imm.value == amount && d.alias == C64_ALIAS_ROR);
                for (unsigned high = 0; high <= 1; ++high) {
                    const uint32_t bf = 0x53000000 | (sf << 31) | (n << 22) | (amount << 16) | (high << 15);
                    C64_CHECK(decode(bf, &d) == ((valid && (sf || !high)) ? C64_DECODED : C64_DECODE_UNALLOCATED));
                }
            }
        }
    }
}

static void control_flow(void) {
    c64_test_begin("signed branch extrema and modulo-64-bit target calculation");
    static const struct { uint32_t base; unsigned bits, lsb; } branches[] = {
        {0x14000000, 26, 0}, {0x94000000, 26, 0}, {0xb400001f, 19, 5}, {0x35000001, 19, 5},
        {0x5400000e, 19, 5}, {0xb6f8001f, 14, 5}, {0x3700001f, 14, 5}
    };
    const c64_guest_profile p = c64_profile_default();
    for (size_t i = 0; i < C64_COUNT(branches); ++i) {
        const unsigned bits = branches[i].bits;
        const uint32_t half = UINT32_C(1) << (bits - 1);
        const uint32_t raw[] = {0, half - 1, half, 2 * half - 1};
        const int64_t expected[] = {0, ((int64_t)half - 1) * 4, -(int64_t)half * 4, -4};
        for (size_t j = 0; j < C64_COUNT(raw); ++j) {
            c64_decoded d;
            const uint32_t w = branches[i].base | (raw[j] << branches[i].lsb);
            C64_REQUIRE(c64_decode((c64_guest_pc){UINT64_MAX - 3}, w, &p, &d) == C64_DECODED);
            C64_CHECK(d.imm.raw == raw[j] && d.imm.bits == bits && d.imm.shift == 2 && d.imm.is_signed);
            C64_CHECK(c64_displacement(&d.imm) == expected[j]);
            C64_CHECK(c64_pc_target(&d).value == (UINT64_MAX - 3) + (uint64_t)expected[j]);
        }
    }
    c64_test_begin("ADR and ADRP split immediates, page boundary and signed limits");
    for (unsigned page = 0; page <= 1; ++page) {
        static const int32_t disps[] = {-1048576, -5, -1, 0, 1, 2, 3, 1048575};
        for (size_t i = 0; i < C64_COUNT(disps); ++i) {
            const uint32_t field = (uint32_t)disps[i] & 0x1fffff;
            const uint32_t w = 0x1000001f | (page << 31) | ((field & 3) << 29) | ((field >> 2) << 5);
            c64_decoded d;
            C64_REQUIRE(decode(w, &d) == C64_DECODED);
            const int64_t offset = (int64_t)disps[i] * (page ? 4096 : 1);
            C64_CHECK(d.imm.bits == 21 && d.imm.shift == (page ? 12 : 0) && c64_displacement(&d.imm) == offset);
            C64_CHECK(c64_pc_target(&d).value == (page ? UINT64_C(0x12345000) : d.pc.value) + (uint64_t)offset);
            C64_CHECK(d.rd.role == C64_REG_ZR && d.rd.width == 64);
        }
    }
    c64_test_begin("TBZ/TBNZ bit indices, BLR X30 and explicit RET registers");
    for (unsigned bit = 0; bit < 64; ++bit) {
        c64_decoded d;
        C64_REQUIRE(decode(0x3700001f | ((bit >> 5) << 31) | ((bit & 31) << 19), &d) == C64_DECODED);
        C64_CHECK(d.bit_index == bit && d.rd.width == (bit < 32 ? 32 : 64) && d.rd.role == C64_REG_ZR);
    }
    for (unsigned i = 0; i < 32; ++i) {
        c64_decoded d;
        C64_REQUIRE(decode(0xd63f0000 | (i << 5), &d) == C64_DECODED);
        C64_CHECK(d.rn.index == i && d.rn.role == (i == 31 ? C64_REG_ZR : C64_REG_GPR));
        C64_CHECK(d.info->effects == (C64_EFFECT_LINK | C64_EFFECT_FLOW));
        C64_REQUIRE(decode(0xd65f0000 | (i << 5), &d) == C64_DECODED);
        C64_CHECK(d.rn.index == i && d.info->effects == C64_EFFECT_FLOW);
    }
}

static void check_single(const c64_decoded *d, unsigned operation, unsigned scale) {
    const uint8_t width = operation == 2 || scale == 3 ? 64 : 32;
    C64_CHECK(d->access_bytes == 1u << scale && d->rd.width == width && d->rd.role == C64_REG_ZR);
    C64_CHECK(d->rn.width == 64 && d->rn.role == C64_REG_SP);
    C64_CHECK(d->info->effects == (operation == 0 ? C64_EFFECT_WRITE : C64_EFFECT_READ));
    C64_CHECK(d->info->opcode == (operation >= 2 ? C64_OP_LDR_SIGNED : operation ? C64_OP_LDR : C64_OP_STR));
}

static void memory_operands(void) {
    c64_test_begin("scalar load/store sizes, signed destinations and every addressing mode");
    for (unsigned scale = 0; scale < 4; ++scale) {
        for (unsigned op = 0; op < 4; ++op) {
            const bool valid = op < 2 || (op == 2 && scale < 3) || (op == 3 && scale < 2);
            const uint32_t base = 0x380003ff | (scale << 30) | (op << 22);
            c64_decoded d;
            for (unsigned raw = 0; raw <= 4095; raw += 4095) {
                if (scale == 3 && op == 2) {
                    C64_REQUIRE(decode(base | 0x01000000 | (raw << 10), &d) == C64_DECODED);
                    C64_CHECK(d.info->opcode == C64_OP_PRFM && d.info->effects == C64_EFFECT_HINT &&
                              d.rn.role == C64_REG_SP && d.imm.value == (raw << 3));
                    continue;
                }
                C64_REQUIRE(decode(base | 0x01000000 | (raw << 10), &d) ==
                            (valid ? C64_DECODED : C64_DECODE_UNALLOCATED));
                if (!valid) continue;
                check_single(&d, op, scale);
                C64_CHECK(d.address_mode == C64_ADDR_SCALED && d.imm.value == (raw << scale));
                C64_CHECK(d.imm.bits == 12 && d.imm.shift == scale && !d.imm.is_signed);
                C64_CHECK(d.form_id == (unsigned)d.info->opcode + 100 * (1u << scale));
            }
            static const int offsets[] = {-256, -1, 0, 255};
            static const c64_address_mode modes[] = {C64_ADDR_UNSCALED, C64_ADDR_POST, C64_ADDR_NONE, C64_ADDR_PRE};
            for (unsigned mode = 0; mode < 4; ++mode) {
                for (size_t i = 0; i < C64_COUNT(offsets); ++i) {
                    uint32_t w = base | (mode << 10) | (((uint32_t)offsets[i] & 511) << 12);
                    C64_REQUIRE(decode(w, &d) == (valid && mode != 2 ? C64_DECODED : C64_DECODE_UNALLOCATED));
                    if (!valid || mode == 2) continue;
                    check_single(&d, op, scale);
                    C64_CHECK(d.address_mode == modes[mode] && c64_displacement(&d.imm) == offsets[i]);
                    C64_CHECK(d.imm.bits == 9 && d.imm.shift == 0 && d.imm.is_signed);
                }
            }
            for (unsigned ext = 0; ext < 8; ++ext) {
                for (unsigned scaled = 0; scaled < 2; ++scaled) {
                    uint32_t w = base | 0x003f0800 | (ext << 13) | (scaled << 12);
                    const bool valid_ext = ext == 2 || ext == 3 || ext == 6 || ext == 7;
                    C64_REQUIRE(decode(w, &d) == (valid && valid_ext ? C64_DECODED : C64_DECODE_UNALLOCATED));
                    if (!valid || !valid_ext) continue;
                    check_single(&d, op, scale);
                    C64_CHECK(d.address_mode == C64_ADDR_REGISTER && d.amount == (scaled ? scale : 0));
                    C64_CHECK((unsigned)d.extend == ext && d.rm.width == ((ext & 1) ? 64 : 32));
                    C64_CHECK(d.rm.role == C64_REG_ZR && d.form_id == (unsigned)d.info->opcode + 1000);
                }
            }
        }
    }

    c64_test_begin("pair mode, element width, signed imm7 extrema and LDPSW destinations");
    for (unsigned opc = 0; opc < 4; ++opc) {
        for (unsigned load = 0; load < 2; ++load) {
            for (unsigned mode = 0; mode < 4; ++mode) {
                const bool valid = opc == 0 || opc == 2 || (opc == 1 && load && mode != 0);
                static const int fields[] = {-64, -1, 0, 63};
                static const c64_address_mode modes[] = {C64_ADDR_OFFSET, C64_ADDR_POST, C64_ADDR_OFFSET, C64_ADDR_PRE};
                for (size_t i = 0; i < C64_COUNT(fields); ++i) {
                    const unsigned raw = (unsigned)fields[i] & 127;
                    const uint32_t w = 0x28007fe9 | (opc << 30) | (load << 22) | (mode << 23) | (raw << 15);
                    c64_decoded d;
                    C64_REQUIRE(decode(w, &d) == (valid ? C64_DECODED : C64_DECODE_UNALLOCATED));
                    if (!valid) continue;
                    const int size = opc == 2 ? 8 : 4;
                    C64_CHECK(d.address_mode == modes[mode] && d.access_bytes == size);
                    C64_CHECK(d.imm.bits == 7 && d.imm.raw == raw && c64_displacement(&d.imm) == fields[i] * size);
                    C64_CHECK(d.rd.index == 9 && d.rt2.role == C64_REG_ZR && d.rn.role == C64_REG_SP);
                    C64_CHECK(d.rd.width == (opc == 0 ? 32 : 64) && d.rt2.width == d.rd.width && d.rn.width == 64);
                    C64_CHECK(d.info->opcode == (opc == 1 ? C64_OP_LDPSW : load ? C64_OP_LDP : C64_OP_STP));
                    C64_CHECK(d.info->effects == (load ? C64_EFFECT_READ : C64_EFFECT_WRITE));
                }
            }
        }
    }
}

static void overlaps(void) {
    c64_test_begin("allocated register overlaps on single and paired transfers");
    static const struct { uint32_t word; unsigned overlaps; } examples[] = {
        {0x68c1f7b8, C64_OVERLAP_WRITEBACK}, /* ldpsw x24, x29, [x29], #12 */
        {0x694360d8, C64_OVERLAP_LOAD_PAIR}, /* ldpsw x24, x24, [x6, #24] */
        {0x69c00000, C64_OVERLAP_LOAD_PAIR | C64_OVERLAP_WRITEBACK},
        {0xa9c003ff, C64_OVERLAP_NONE}, {0xa9c07fff, C64_OVERLAP_LOAD_PAIR},
        {0xa9807fff, C64_OVERLAP_NONE}, {0xf8400421, C64_OVERLAP_WRITEBACK},
        {0xf8000c21, C64_OVERLAP_WRITEBACK}, {0xf8400021, C64_OVERLAP_NONE}
    };
    for (size_t i = 0; i < C64_COUNT(examples); ++i) {
        c64_decoded d;
        C64_REQUIRE(decode(examples[i].word, &d) == C64_DECODED);
        C64_CHECK(d.overlaps == examples[i].overlaps);
    }
}

static void conditional(void) {
    c64_test_begin("all conditions and CSEL/CSINC/CSINV/CSNEG variants");
    for (unsigned cond = 0; cond < 16; ++cond) {
        c64_decoded d;
        C64_REQUIRE(decode(0x54000000 | cond, &d) == C64_DECODED);
        C64_CHECK((unsigned)d.condition == cond && d.info->effects == (C64_EFFECT_FLOW | C64_EFFECT_RFLAGS));
        for (unsigned kind = 0; kind < 4; ++kind) {
            const uint32_t w = 0x9a9f03e5 | ((kind >> 1) << 30) | ((kind & 1) << 10) | (cond << 12);
            C64_REQUIRE(decode(w, &d) == C64_DECODED);
            C64_CHECK((unsigned)d.select_kind == kind && (unsigned)d.condition == cond);
            C64_CHECK(d.info->effects == C64_EFFECT_RFLAGS && d.rn.role == C64_REG_ZR && d.rm.role == C64_REG_ZR);
            if (cond >= 14) C64_CHECK(d.alias == C64_ALIAS_NONE);
        }
    }
    c64_test_begin("CCMP/CCMN register and imm5 with all fallback flags");
    for (unsigned sub = 0; sub < 2; ++sub) {
        for (unsigned imm = 0; imm < 2; ++imm) {
            for (unsigned cond = 0; cond < 16; ++cond) {
                for (unsigned nzcv = 0; nzcv < 16; ++nzcv) {
                    const uint32_t w = 0x3a5f03e0 | (sub << 30) | (cond << 12) | (imm << 11) | nzcv;
                    c64_decoded d;
                    C64_REQUIRE(decode(w, &d) == C64_DECODED);
                    C64_CHECK(d.info->opcode == C64_OP_CCMP && d.subtract == (sub != 0) &&
                              (unsigned)d.condition == cond && d.fallback_nzcv == nzcv);
                    C64_CHECK(d.rn.role == C64_REG_ZR && d.rn.width == 32 && d.rd.role == C64_REG_NONE);
                    C64_CHECK(d.info->effects == (C64_EFFECT_RFLAGS | C64_EFFECT_WFLAGS));
                    if (imm) C64_CHECK(d.imm.bits == 5 && d.imm.value == 31 && d.rm.role == C64_REG_NONE);
                    else C64_CHECK(d.rm.role == C64_REG_ZR && d.rm.width == 32 && d.imm.bits == 0);
                }
            }
        }
    }
}

static void aliases(void) {
    c64_test_begin("alias normalization keeps underlying opcode and encoded condition");
    static const struct { uint32_t word; c64_opcode opcode; c64_alias alias; } examples[] = {
        {0x910003e0, C64_OP_ADD_IMM, C64_ALIAS_MOV}, {0x914003e0, C64_OP_ADD_IMM, C64_ALIAS_NONE},
        {0xab02003f, C64_OP_ADDS_SHIFT, C64_ALIAS_CMN}, {0xf100003f, C64_OP_SUBS_IMM, C64_ALIAS_CMP},
        {0x6a02003f, C64_OP_ANDS_SHIFT, C64_ALIAS_TST}, {0x6b0203e1, C64_OP_SUBS_SHIFT, C64_ALIAS_NEGS},
        {0xcb0203e1, C64_OP_SUB_SHIFT, C64_ALIAS_NEG}, {0xaa0203e1, C64_OP_ORR_SHIFT, C64_ALIAS_MOV},
        {0xaa2203e1, C64_OP_ORN_SHIFT, C64_ALIAS_MVN}, {0xb2009fe0, C64_OP_ORR_IMM, C64_ALIAS_MOV},
        {0xb2401fe0, C64_OP_ORR_IMM, C64_ALIAS_NONE}, {0xf2401c3f, C64_OP_ANDS_IMM, C64_ALIAS_TST},
        {0xd2800001, C64_OP_MOVZ, C64_ALIAS_MOV}, {0x92800001, C64_OP_MOVN, C64_ALIAS_MOV},
        {0xd2a00001, C64_OP_MOVZ, C64_ALIAS_NONE}, {0x93c20441, C64_OP_EXTR, C64_ALIAS_ROR},
        {0x13037c21, C64_OP_SBFM, C64_ALIAS_ASR}, {0x53037c21, C64_OP_UBFM, C64_ALIAS_LSR},
        {0x531f7821, C64_OP_UBFM, C64_ALIAS_LSL}, {0x331c1821, C64_OP_BFM, C64_ALIAS_BFI},
        {0x331c1be1, C64_OP_BFM, C64_ALIAS_BFC}, {0x33031821, C64_OP_BFM, C64_ALIAS_BFXIL},
        {0x531c1821, C64_OP_UBFM, C64_ALIAS_UBFIZ}, {0x53031821, C64_OP_UBFM, C64_ALIAS_UBFX},
        {0x131c1821, C64_OP_SBFM, C64_ALIAS_SBFIZ}, {0x13031821, C64_OP_SBFM, C64_ALIAS_SBFX},
        {0x93401c21, C64_OP_SBFM, C64_ALIAS_SXTB}, {0x93403c21, C64_OP_SBFM, C64_ALIAS_SXTH},
        {0x93407c21, C64_OP_SBFM, C64_ALIAS_SXTW}, {0x53001c21, C64_OP_UBFM, C64_ALIAS_UXTB},
        {0x53003c21, C64_OP_UBFM, C64_ALIAS_UXTH}, {0x1a9f17e0, C64_OP_CSEL, C64_ALIAS_CSET},
        {0xda9f13e0, C64_OP_CSEL, C64_ALIAS_CSETM}, {0x1a811420, C64_OP_CSEL, C64_ALIAS_CINC},
        {0xda811020, C64_OP_CSEL, C64_ALIAS_CINV}, {0xda811420, C64_OP_CSEL, C64_ALIAS_CNEG},
        {0x9b027c20, C64_OP_MADD, C64_ALIAS_MUL}, {0x9b02fc20, C64_OP_MSUB, C64_ALIAS_MNEG},
        {0x9b227c20, C64_OP_SMADDL, C64_ALIAS_SMULL}, {0x9b22fc20, C64_OP_SMSUBL, C64_ALIAS_SMNEGL},
        {0x9ba27c20, C64_OP_UMADDL, C64_ALIAS_UMULL}, {0x9ba2fc20, C64_OP_UMSUBL, C64_ALIAS_UMNEGL},
        {0x5ac00820, C64_OP_REV32, C64_ALIAS_REV}
    };
    for (size_t i = 0; i < C64_COUNT(examples); ++i) {
        c64_decoded d;
        C64_REQUIRE(decode(examples[i].word, &d) == C64_DECODED);
        C64_CHECK(d.alias == examples[i].alias && d.info->opcode == examples[i].opcode);
        if (d.info->opcode == C64_OP_CSEL) C64_CHECK(d.condition == C64_NE);
    }
}

static void rejected_words(void) {
    c64_test_begin("reserved fields and encodings outside the scalar profile");
    static const uint32_t words[] = {
        0x11800000, /* Reserved add-immediate bit 23. */
        0xd503301f, 0xd4000000, 0xd4000002, 0x54000010, 0xd61f0001,
        0x32800000, 0x52c00000, 0x12c00000, 0x72c00000,
        0x0bc00000, 0x0b008000, 0x0b600000, 0x0b200000 | (5u << 10),
        0x12400000, 0x9240fc00, 0x1200fc00, 0x73400000, 0x93400000 ^ (1u << 22),
        0x13808000, 0x13a00000, 0x93c00000 ^ (1u << 22),
        0x1a800800, 0x3a800000, 0x1a400000, 0x3a400010, 0x3a400400,
        0x1b200000, 0x1ba00000, 0xbb000000, 0x9b428020, 0x9bc2fc20,
        0x3ac02000, 0x1ac03000, 0x5ac10000, 0x5ac00c00, 0x5ac01400,
        0xf8c00000, 0xf9c00000, 0xb9c00000, 0x38200000, 0x38200400,
        0x38200c00, 0x38200800, 0x38000800, 0x3d400000, 0x2d400000,
        0x68400000, 0x69000000, 0xe9400000, 0x58000000, 0xd5033fbf, 0xffffffff
    };
    for (size_t i = 0; i < C64_COUNT(words); ++i) {
        c64_decoded d;
        C64_CHECK(decode(words[i], &d) == C64_DECODE_UNALLOCATED && d.info == nullptr && d.word == words[i]);
    }
    c64_test_begin("all HINT immediates and maximum SVC immediate");
    for (unsigned imm = 0; imm <= 127; ++imm) {
        c64_decoded d;
        C64_REQUIRE(decode(0xd503201f | (imm << 5), &d) == C64_DECODED);
        C64_CHECK(d.info->opcode == C64_OP_NOP && d.info->effects == C64_EFFECT_HINT && d.imm.value == imm);
    }
    c64_decoded d;
    C64_REQUIRE(decode(0xd41fffe1, &d) == C64_DECODED);
    C64_CHECK(d.info->effects == (C64_EFFECT_BOUNDARY | C64_EFFECT_FLOW) && d.imm.value == 65535);
}

static void system_registers(void) {
    c64_test_begin("four MRS and three MSR selectors, including XZR");
    static const uint32_t reads[] = {0xd53b00e0, 0xd53bd040, 0xd53b4400, 0xd53b4420};
    for (unsigned i = 0; i < C64_COUNT(reads); ++i) {
        for (unsigned rt = 0; rt < 32; ++rt) {
            for (unsigned write = 0; write <= 1; ++write) {
                const uint32_t word = (reads[i] | rt) ^ (write << 21);
                c64_sysreg_transfer t;
                C64_REQUIRE(c64_decode_sysreg(word, &t) == (i != 0 || !write));
                if (i == 0 && write) continue;
                C64_CHECK((unsigned)t.selector == i && t.write == (write != 0));
                C64_CHECK(t.rt.width == 64 && t.rt.index == rt && t.rt.role == (rt == 31 ? C64_REG_ZR : C64_REG_GPR));
                c64_decoded d;
                C64_CHECK(decode(word, &d) == C64_DECODE_UNALLOCATED);
            }
        }
    }
    c64_sysreg_transfer t;
    C64_CHECK(!c64_decode_sysreg(0xd53bd060, &t) && !c64_decode_sysreg(0xd53b4400, nullptr));
}

static void high_products(void) {
    c64_test_begin("high multiply has no accumulator for any encoded Ra");
    for (uint32_t ra = 0; ra < 32; ++ra) {
        for (unsigned u = 0; u <= 1; ++u) {
            c64_decoded d;
            const uint32_t word = 0x9b420020 | (ra << 10) | (u << 23);
            C64_REQUIRE(decode(word, &d) == C64_DECODED);
            C64_CHECK(d.info->opcode == (u ? C64_OP_UMULH : C64_OP_SMULH));
            C64_CHECK(d.rd.index == 0 && d.rn.index == 1 && d.rm.index == 2 && d.ra.role == C64_REG_NONE);
        }
    }
}

void c64_test_decode(void) {
    registry();
    logical_immediates();
    arithmetic();
    control_flow();
    memory_operands();
    overlaps();
    conditional();
    aliases();
    rejected_words();
    system_registers();
    high_products();
}
