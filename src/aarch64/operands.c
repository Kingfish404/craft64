#include "aarch64/decode.h"

static c64_register reg(uint32_t field, uint8_t width, bool permit_sp) {
    const uint8_t index = (uint8_t)(field & 31);
    const c64_register_role role = index < 31 ? C64_REG_GPR : (permit_sp ? C64_REG_SP : C64_REG_ZR);
    return (c64_register){ role, index, width };
}

static c64_immediate immediate(uint32_t raw, uint8_t bits, uint8_t shift, bool is_signed) {
    uint64_t value = raw;
    if (is_signed) {
        const uint64_t sign = UINT64_C(1) << (bits - 1);
        value = (value ^ sign) - sign;
    }
    return (c64_immediate){ .raw = raw, .bits = bits, .shift = shift,
                            .is_signed = is_signed, .value = value << shift };
}

static bool logical_mask(c64_decoded *d, uint8_t width) {
    const uint32_t field = (d->word >> 10) & 0x1fff;
    const unsigned n = field >> 12;
    d->immr = (uint8_t)((field >> 6) & 63);
    d->imms = (uint8_t)(field & 63);
    if (width == 32 && n != 0) return false;

    /* Highest set bit of N:NOT(imms) chooses the element width. Rotate a
       run of ones within one element, then double it up to the result width. */
    const unsigned pattern = (n << 6) | (~(unsigned)d->imms & 63);
    if (pattern < 2) return false;
    unsigned element = 64;
    while ((pattern & element) == 0) element >>= 1;
    const unsigned levels = element - 1;
    const unsigned count = (d->imms & levels) + 1u;
    if (count == element) return false;
    const uint64_t ones = (UINT64_C(1) << count) - 1;
    const uint64_t element_mask = UINT64_MAX >> (64 - element);
    const unsigned rotation = d->immr & levels;
    uint64_t value = ((ones >> rotation) | (ones << ((element - rotation) & levels))) & element_mask;
    for (unsigned filled = element; filled < width; filled *= 2) value |= value << filled;
    d->imm = (c64_immediate){ .raw = field, .bits = 13, .value = value };
    return true;
}

static bool fits_move_wide(uint64_t mask, uint8_t width) {
    const uint64_t all = UINT64_MAX >> (64 - width);
    for (unsigned pos = 0; pos < width; pos += 16) {
        const uint64_t outside = all ^ (UINT64_C(0xffff) << pos);
        if ((mask & outside) == 0 || (mask & outside) == outside) return true;
    }
    return false;
}

static void arithmetic_alias(c64_decoded *d) {
    switch (d->info->opcode) {
    case C64_OP_SUBS_IMM: case C64_OP_SUBS_EXT: case C64_OP_SUBS_SHIFT:
        if (d->rd.role == C64_REG_ZR) d->alias = C64_ALIAS_CMP;
        else if (d->rn.role == C64_REG_ZR) d->alias = C64_ALIAS_NEGS;
        break;
    case C64_OP_ADDS_IMM: case C64_OP_ADDS_EXT: case C64_OP_ADDS_SHIFT:
        if (d->rd.role == C64_REG_ZR) d->alias = C64_ALIAS_CMN;
        break;
    case C64_OP_SUB_SHIFT:
        if (d->rn.role == C64_REG_ZR) d->alias = C64_ALIAS_NEG;
        break;
    case C64_OP_ADD_IMM:
        if ((d->rd.role == C64_REG_SP || d->rn.role == C64_REG_SP) &&
            d->imm.raw == 0 && d->imm.shift == 0) d->alias = C64_ALIAS_MOV;
        break;
    default: break;
    }
}

static bool bitfield(c64_decoded *d, uint8_t width) {
    const c64_opcode op = d->info->opcode;
    const uint8_t r = (uint8_t)((d->word >> 16) & 63);
    const uint8_t s = (uint8_t)((d->word >> 10) & 63);
    if (((d->word >> 22) & 1) != d->word >> 31 || r >= width || s >= width) return false;
    d->immr = r;
    d->imms = s;
    if (op == C64_OP_BFM) {
        if (s >= r) d->alias = C64_ALIAS_BFXIL;
        else d->alias = d->rn.role == C64_REG_ZR ? C64_ALIAS_BFC : C64_ALIAS_BFI;
    } else if (s == width - 1) {
        d->alias = op == C64_OP_SBFM ? C64_ALIAS_ASR : C64_ALIAS_LSR;
    } else if (op == C64_OP_UBFM && s + 1 == r) {
        d->alias = C64_ALIAS_LSL;
    } else if (s < r) {
        d->alias = op == C64_OP_SBFM ? C64_ALIAS_SBFIZ : C64_ALIAS_UBFIZ;
    } else if (op == C64_OP_SBFM) {
        d->alias = C64_ALIAS_SBFX;
        if (r == 0 && s == 7) d->alias = C64_ALIAS_SXTB;
        if (r == 0 && s == 15) d->alias = C64_ALIAS_SXTH;
        if (r == 0 && s == 31) d->alias = C64_ALIAS_SXTW;
    } else {
        d->alias = C64_ALIAS_UBFX;
        if (width == 32 && r == 0 && s == 7) d->alias = C64_ALIAS_UXTB;
        if (width == 32 && r == 0 && s == 15) d->alias = C64_ALIAS_UXTH;
    }
    return true;
}

static bool wide_move(c64_decoded *d, uint8_t width) {
    const uint8_t shift = (uint8_t)(((d->word >> 21) & 3) * 16);
    if (shift >= width) return false;
    d->imm = immediate((d->word >> 5) & 0xffff, 16, shift, false);
    if (d->info->opcode == C64_OP_MOVN) d->imm.value = ~d->imm.value & (UINT64_MAX >> (64 - width));
    if (d->info->opcode != C64_OP_MOVK && (shift == 0 || d->imm.raw != 0) &&
        !(d->info->opcode == C64_OP_MOVN && width == 32 && d->imm.raw == 0xffff))
        d->alias = C64_ALIAS_MOV;
    return true;
}

static bool shifted_register(c64_decoded *d, uint8_t width) {
    d->shift = (c64_shift)((d->word >> 22) & 3);
    d->amount = (uint8_t)((d->word >> 10) & 63);
    if (d->amount >= width) return false;
    if (d->info->form == C64_FORM_ARITH_SHIFT) {
        if (d->shift == C64_SHIFT_ROR) return false;
        arithmetic_alias(d);
    } else {
        d->inverted = (d->word & 0x00200000) != 0;
        if (d->info->opcode == C64_OP_ANDS_SHIFT && d->rd.role == C64_REG_ZR) d->alias = C64_ALIAS_TST;
        if (d->rn.role == C64_REG_ZR && d->info->opcode == C64_OP_ORN_SHIFT) d->alias = C64_ALIAS_MVN;
        if (d->rn.role == C64_REG_ZR && d->info->opcode == C64_OP_ORR_SHIFT &&
            d->shift == C64_SHIFT_LSL && d->amount == 0) d->alias = C64_ALIAS_MOV;
    }
    return true;
}

static bool extended_register(c64_decoded *d, uint8_t width) {
    d->extend = (c64_extend)((d->word >> 13) & 7);
    d->amount = (uint8_t)((d->word >> 10) & 7);
    const bool x_source = d->extend == C64_UXTX || d->extend == C64_SXTX;
    if (d->amount > 4 || (width == 32 && x_source)) return false;
    d->rm = reg(d->word >> 16, x_source ? 64 : 32, false);
    arithmetic_alias(d);
    return true;
}

static void select_operands(c64_decoded *d) {
    d->condition = (c64_condition)((d->word >> 12) & 15);
    d->select_kind = (c64_select_kind)(((d->word >> 29) & 2) | ((d->word >> 10) & 1));
    if (d->rn.index != d->rm.index || d->condition >= C64_AL) return;
    /* Conditional aliases display the inverse condition. Retain the encoded
       condition for execution and keep the preferred mnemonic separately. */
    switch (d->select_kind) {
    case C64_INCREMENT: d->alias = d->rn.role == C64_REG_ZR ? C64_ALIAS_CSET : C64_ALIAS_CINC; break;
    case C64_INVERT: d->alias = d->rn.role == C64_REG_ZR ? C64_ALIAS_CSETM : C64_ALIAS_CINV; break;
    case C64_NEGATE: d->alias = C64_ALIAS_CNEG; break;
    case C64_SELECT: break;
    }
}

static void multiply_operands(c64_decoded *d, uint8_t width) {
    static const c64_alias aliases[] = {
        C64_ALIAS_MUL, C64_ALIAS_MNEG, C64_ALIAS_SMULL, C64_ALIAS_SMNEGL,
        C64_ALIAS_UMULL, C64_ALIAS_UMNEGL
    };
    const uint8_t source_width = d->info->form == C64_FORM_LONG_MUL ? 32 : width;
    d->rn = reg(d->word >> 5, source_width, false);
    d->rm = reg(d->word >> 16, source_width, false);
    d->ra = reg(d->word >> 10, width, false);
    if (d->ra.role == C64_REG_ZR) d->alias = aliases[d->info->opcode - C64_OP_MADD];
}

static bool memory_single(c64_decoded *d) {
    const uint32_t w = d->word;
    const unsigned operation = (w >> 22) & 3;
    const uint8_t scale = (uint8_t)(w >> 30);
    if ((operation == 2 && scale == 3) || (operation == 3 && scale >= 2)) return false;
    d->access_bytes = (uint8_t)(1u << scale);
    d->rd = reg(w, scale == 3 || operation == 2 ? 64 : 32, false);
    d->rn = reg(w >> 5, 64, true);
    d->form_id = (uint16_t)(d->form_id + 100 * d->access_bytes);
    if ((w & 0x01000000) != 0) {
        d->address_mode = C64_ADDR_SCALED;
        d->imm = immediate((w >> 10) & 4095, 12, scale, false);
        return true;
    }

    const unsigned mode = (w >> 10) & 3;
    if ((w & 0x00200000) != 0) {
        const unsigned option = (w >> 13) & 7;
        if (mode != 2 || (option & 2) == 0) return false;
        d->address_mode = C64_ADDR_REGISTER;
        d->extend = (c64_extend)option;
        d->amount = (w & 0x1000) != 0 ? scale : 0;
        d->rm = reg(w >> 16, (option & 1) != 0 ? 64 : 32, false);
        d->form_id = (uint16_t)(d->info->opcode + 1000);
        return true;
    }
    if (mode == 2) return false;  /* Unprivileged access has a different contract. */
    static const c64_address_mode modes[] = {
        C64_ADDR_UNSCALED, C64_ADDR_POST, C64_ADDR_NONE, C64_ADDR_PRE
    };
    d->address_mode = modes[mode];
    d->imm = immediate((w >> 12) & 511, 9, 0, true);
    if (mode != 0 && d->rn.role == C64_REG_GPR && d->rn.index == d->rd.index)
        d->overlaps = C64_OVERLAP_WRITEBACK;
    return true;
}

static bool memory_pair(c64_decoded *d) {
    const uint32_t w = d->word;
    const unsigned mode = (w >> 23) & 3;
    if (mode == 0 && d->info->opcode == C64_OP_LDPSW)
        return false; /* LDPSW has no non-temporal encoding. */
    const uint8_t scale = w >> 31 ? 3 : 2;
    const uint8_t width = scale == 3 || d->info->opcode == C64_OP_LDPSW ? 64 : 32;
    static const c64_address_mode modes[] = { C64_ADDR_OFFSET, C64_ADDR_POST, C64_ADDR_OFFSET, C64_ADDR_PRE };
    d->access_bytes = (uint8_t)(1u << scale);
    d->address_mode = modes[mode];
    d->rd = reg(w, width, false);
    d->rt2 = reg(w >> 10, width, false);
    d->rn = reg(w >> 5, 64, true);
    d->imm = immediate((w >> 15) & 127, 7, scale, true);
    if ((mode == 1 || mode == 3) && d->rn.role == C64_REG_GPR &&
        (d->rn.index == d->rd.index || d->rn.index == d->rt2.index))
        d->overlaps = C64_OVERLAP_WRITEBACK;
    if (d->info->opcode != C64_OP_STP && d->rd.index == d->rt2.index)
        d->overlaps |= C64_OVERLAP_LOAD_PAIR;
    d->form_id = (uint16_t)(d->form_id + 100 * d->access_bytes);
    return true;
}

bool c64_decode_operands(c64_decoded *d) {
    const uint32_t w = d->word;
    const c64_opcode op = d->info->opcode;
    const c64_operand_form form = d->info->form;
    const uint8_t width = w >> 31 ? 64 : 32;
    const bool flags = (d->info->effects & C64_EFFECT_WFLAGS) != 0;

    switch (form) {
    case C64_FORM_HINT:
        if (op == C64_OP_PRFM) {
            d->rn = reg(w >> 5, 64, true);
            d->imm = immediate((w >> 10) & 4095, 12, 3, false);
        } else
            d->imm = immediate((w >> 5) & 127, 7, 0, false);
        return true;
    case C64_FORM_SVC: d->imm = immediate((w >> 5) & 65535, 16, 0, false); return true;
    case C64_FORM_B26: d->imm = immediate(w & 0x03ffffff, 26, 2, true); return true;
    case C64_FORM_CB19: case C64_FORM_COND19:
        if (form == C64_FORM_CB19) d->rd = reg(w, width, false);
        else d->condition = (c64_condition)(w & 15);
        d->imm = immediate((w >> 5) & 0x7ffff, 19, 2, true);
        return true;
    case C64_FORM_TB14:
        d->rd = reg(w, width, false);
        d->bit_index = (uint8_t)(((w >> 26) & 32) | ((w >> 19) & 31));
        d->imm = immediate((w >> 5) & 0x3fff, 14, 2, true);
        return true;
    case C64_FORM_PC21:
        d->rd = reg(w, 64, false);
        d->imm = immediate(((w >> 3) & 0x1ffffc) | ((w >> 29) & 3), 21,
                           op == C64_OP_ADRP ? 12 : 0, true);
        return true;
    case C64_FORM_BR_REG: d->rn = reg(w >> 5, 64, false); return true;
    case C64_FORM_SINGLE: return memory_single(d);
    case C64_FORM_PAIR: return memory_pair(d);
    case C64_FORM_COMPARE:
        d->rn = reg(w >> 5, width, false);
        if ((w & 0x800) != 0) d->imm = immediate((w >> 16) & 31, 5, 0, false);
        else d->rm = reg(w >> 16, width, false);
        d->subtract = (w & 0x40000000) != 0;
        d->condition = (c64_condition)((w >> 12) & 15);
        d->fallback_nzcv = (uint8_t)(w & 15);
        return true;
    default: break;
    }

    /* The remaining forms write Rd. There are three distinct rules for 31
       here: arithmetic source SP, writable destination SP, discarded result. */
    const bool sp_source = form == C64_FORM_ADD_IMM || form == C64_FORM_EXT;
    d->rd = reg(w, width, (sp_source || form == C64_FORM_LOGIC_IMM) && !flags);
    if (form == C64_FORM_WIDE) return wide_move(d, width);
    d->rn = reg(w >> 5, width, sp_source);
    switch (form) {
    case C64_FORM_ADD_IMM:
        d->imm = immediate((w >> 10) & 4095, 12, (w & 0x00400000) != 0 ? 12 : 0, false);
        arithmetic_alias(d);
        return true;
    case C64_FORM_LOGIC_IMM:
        if (!logical_mask(d, width)) return false;
        if (op == C64_OP_ANDS_IMM && d->rd.role == C64_REG_ZR) d->alias = C64_ALIAS_TST;
        if (op == C64_OP_ORR_IMM && d->rn.role == C64_REG_ZR && !fits_move_wide(d->imm.value, width))
            d->alias = C64_ALIAS_MOV;
        return true;
    case C64_FORM_EXT: return extended_register(d, width);
    case C64_FORM_BITFIELD: return bitfield(d, width);
    case C64_FORM_UNARY:
        if (op == C64_OP_REV32 && width == 32) d->alias = C64_ALIAS_REV;
        return true;
    case C64_FORM_MUL: case C64_FORM_LONG_MUL: multiply_operands(d, width); return true;
    default: break;
    }

    d->rm = reg(w >> 16, width, false);
    switch (form) {
    case C64_FORM_LOGIC_SHIFT: case C64_FORM_ARITH_SHIFT: return shifted_register(d, width);
    case C64_FORM_SELECT: select_operands(d); return true;
    case C64_FORM_EXTRACT:
        d->imm = immediate((w >> 10) & 63, 6, 0, false);
        if (d->imm.value >= width || ((w >> 22) & 1) != w >> 31) return false;
        if (d->rn.index == d->rm.index) d->alias = C64_ALIAS_ROR;
        return true;
    case C64_FORM_BINARY:
        switch (op) {
        case C64_OP_LSLV: d->alias = C64_ALIAS_LSL; break;
        case C64_OP_LSRV: d->alias = C64_ALIAS_LSR; break;
        case C64_OP_ASRV: d->alias = C64_ALIAS_ASR; break;
        case C64_OP_RORV: d->alias = C64_ALIAS_ROR; break;
        default: break;
        }
        return true;
    default: return false;
    }
}

bool c64_decode_sysreg(uint32_t word, c64_sysreg_transfer *out) {
    if (out == nullptr) return false;
    const bool write = (word & 0x00200000) == 0;
    c64_sysreg selector;
    switch ((word & 0xffffffe0) | 0x00200000) {
    case 0xd53b00e0:
        if (write) return false;
        selector = C64_SYS_DCZID_EL0;
        break;
    case 0xd53bd040: selector = C64_SYS_TPIDR_EL0; break;
    case 0xd53b4400: selector = C64_SYS_FPCR; break;
    case 0xd53b4420: selector = C64_SYS_FPSR; break;
    default: return false;
    }
    *out = (c64_sysreg_transfer){ selector, write, reg(word, 64, false) };
    return true;
}
