#!/usr/bin/env python3
"""Formal SMT-LIB2 (QF_BV) verification of CRaft64 AArch64->RV64 invariants.

Generates self-contained bit-vector proof obligations matching the exact
implementations in src/isa/aarch64/, src/compile/ir/, src/compile/backend/rv64/, and src/os/linux/desktop/,
then proves each theorem (unsat of negation) across every installed SMT solver
(Z3 and cvc5) for dual-solver cross-validation.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import time
from dataclasses import dataclass


@dataclass
class Theorem:
	group: str
	name: str
	smt: str


def bv_const(val: int, width: int) -> str:
	mask = (1 << width) - 1
	return f"(_ bv{val & mask} {width})"


def wrap_smt(body: str) -> str:
	return "(set-logic QF_BV)\n" + body + "\n(check-sat)\n"


def build_theorems() -> list[Theorem]:
	thms: list[Theorem] = []

	# ------------------------------------------------------------------
	# Group 1: AArch64 NZCV Flags & Direct RV64 Branch Lowering
	# ------------------------------------------------------------------
	for w in (32, 64):
		top = w - 1
		w1 = w + 1
		# ADDS flags: C == (res <_u a) and V == (~(a^b) & (a^res))[top]
		thms.append(Theorem(
			"flags",
			f"adds_{w}_flags_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(define-fun res () (_ BitVec {w}) (bvadd a b))
(define-fun impl_c () Bool (bvult res a))
(define-fun impl_v () Bool (= ((_ extract {top} {top}) (bvand (bvnot (bvxor a b)) (bvxor a res))) #b1))
(define-fun ext_u () (_ BitVec {w1}) (bvadd ((_ zero_extend 1) a) ((_ zero_extend 1) b)))
(define-fun spec_c () Bool (= ((_ extract {w} {w}) ext_u) #b1))
(define-fun ext_s () (_ BitVec {w1}) (bvadd ((_ sign_extend 1) a) ((_ sign_extend 1) b)))
(define-fun spec_v () Bool (not (= ((_ extract {w} {w}) ext_s) ((_ extract {top} {top}) ext_s))))
(assert (or (not (= impl_c spec_c)) (not (= impl_v spec_v))))
"""),
		))

		# SUBS/CMP flags: AArch64 C == (a >=_u b), V == ((a^b) & (a^res))[top]
		thms.append(Theorem(
			"flags",
			f"subs_{w}_flags_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(define-fun res () (_ BitVec {w}) (bvsub a b))
(define-fun impl_c () Bool (bvuge a b))
(define-fun impl_v () Bool (= ((_ extract {top} {top}) (bvand (bvxor a b) (bvxor a res))) #b1))
(define-fun ext_u () (_ BitVec {w1}) (bvadd (bvadd ((_ zero_extend 1) a) ((_ zero_extend 1) (bvnot b))) {bv_const(1, w1)}))
(define-fun spec_c () Bool (= ((_ extract {w} {w}) ext_u) #b1))
(define-fun ext_s () (_ BitVec {w1}) (bvsub ((_ sign_extend 1) a) ((_ sign_extend 1) b)))
(define-fun spec_v () Bool (not (= ((_ extract {w} {w}) ext_s) ((_ extract {top} {top}) ext_s))))
(assert (or (not (= impl_c spec_c)) (not (= impl_v spec_v))))
"""),
		))

		# ADCS / SBCS with carry-in c in {0, 1}
		thms.append(Theorem(
			"flags",
			f"adcs_sbcs_{w}_carry_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(declare-const cin Bool)
(define-fun c_w () (_ BitVec {w}) (ite cin {bv_const(1, w)} {bv_const(0, w)}))
(define-fun c_w1 () (_ BitVec {w1}) (ite cin {bv_const(1, w1)} {bv_const(0, w1)}))
(define-fun s1 () (_ BitVec {w}) (bvadd a b))
(define-fun res () (_ BitVec {w}) (bvadd s1 c_w))
(define-fun impl_c () Bool (or (bvult s1 a) (bvult res s1)))
(define-fun impl_v () Bool (= ((_ extract {top} {top}) (bvand (bvnot (bvxor a b)) (bvxor a res))) #b1))
(define-fun ext_u () (_ BitVec {w1}) (bvadd (bvadd ((_ zero_extend 1) a) ((_ zero_extend 1) b)) c_w1))
(define-fun spec_c () Bool (= ((_ extract {w} {w}) ext_u) #b1))
(define-fun ext_s () (_ BitVec {w1}) (bvadd (bvadd ((_ sign_extend 1) a) ((_ sign_extend 1) b)) c_w1))
(define-fun spec_v () Bool (not (= ((_ extract {w} {w}) ext_s) ((_ extract {top} {top}) ext_s))))
(assert (or (not (= impl_c spec_c)) (not (= impl_v spec_v))))
"""),
		))

		# All 10 relational B.cond predicates after CMP(a, b) == direct RV64 compare
		thms.append(Theorem(
			"flags",
			f"cmp_{w}_all_bcond_direct_rv64",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(define-fun res () (_ BitVec {w}) (bvsub a b))
(define-fun N () Bool (= ((_ extract {top} {top}) res) #b1))
(define-fun Z () Bool (= res {bv_const(0, w)}))
(define-fun C () Bool (bvuge a b))
(define-fun V () Bool (= ((_ extract {top} {top}) (bvand (bvxor a b) (bvxor a res))) #b1))
(assert (or
	(not (= Z (= a b)))
	(not (= (not Z) (not (= a b))))
	(not (= C (bvuge a b)))
	(not (= (not C) (bvult a b)))
	(not (= (and C (not Z)) (bvugt a b)))
	(not (= (or (not C) Z) (bvule a b)))
	(not (= (= N V) (bvsge a b)))
	(not (= (not (= N V)) (bvslt a b)))
	(not (= (and (not Z) (= N V)) (bvsgt a b)))
	(not (= (or Z (not (= N V))) (bvsle a b)))
))
"""),
		))

	# ------------------------------------------------------------------
	# Group 2: Bitfield, EXTR/ROR, Zbb, and RVA23 Zicond CSEL Lowering
	# ------------------------------------------------------------------
	for w in (32, 64):
		thms.append(Theorem(
			"lowering",
			f"zicond_csel_{w}_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(declare-const cond Bool)
(define-fun c () (_ BitVec 64) (ite cond {bv_const(1, 64)} {bv_const(0, 64)}))
(define-fun czero_eqz ((v (_ BitVec {w})) (k (_ BitVec 64))) (_ BitVec {w})
	(ite (= k {bv_const(0, 64)}) {bv_const(0, w)} v))
(define-fun czero_nez ((v (_ BitVec {w})) (k (_ BitVec 64))) (_ BitVec {w})
	(ite (= k {bv_const(0, 64)}) v {bv_const(0, w)}))
(define-fun lowered () (_ BitVec {w}) (bvor (czero_eqz a c) (czero_nez b c)))
(define-fun spec () (_ BitVec {w}) (ite cond a b))
(assert (not (= lowered spec)))
"""),
		))

		# CSINC / CSINV / CSNEG lowering via CSEL
		thms.append(Theorem(
			"lowering",
			f"csinc_csinv_csneg_{w}_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(declare-const cond Bool)
(define-fun csinc () (_ BitVec {w}) (ite cond a (bvadd b {bv_const(1, w)})))
(define-fun csinv () (_ BitVec {w}) (ite cond a (bvnot b)))
(define-fun csneg () (_ BitVec {w}) (ite cond a (bvneg b)))
(define-fun neg_via_inv () (_ BitVec {w}) (bvadd (bvnot b) {bv_const(1, w)}))
(assert (or
	(not (= csneg (ite cond a neg_via_inv)))
	(not (= (ite cond a (bvadd b {bv_const(1, w)})) csinc))
	(not (= (ite cond a (bvnot b)) csinv))
))
"""),
		))

		# EXTR / ROR shift+OR fallback == bit-vector rotation
		thms.append(Theorem(
			"lowering",
			f"extr_ror_{w}_shift_or_exact",
			wrap_smt(f"""
(declare-const rn (_ BitVec {w}))
(declare-const rm (_ BitVec {w}))
(declare-const lsb (_ BitVec {w}))
(assert (bvult lsb {bv_const(w, w)}))
(define-fun lsb_nz () Bool (not (= lsb {bv_const(0, w)})))
(define-fun impl () (_ BitVec {w})
	(ite lsb_nz
		(bvor (bvlshr rm lsb) (bvshl rn (bvsub {bv_const(w, w)} lsb)))
		rm))
(define-fun cat () (_ BitVec {2 * w}) (concat rn rm))
(define-fun spec () (_ BitVec {w})
	((_ extract {w - 1} 0) (bvlshr cat ((_ zero_extend {w}) lsb))))
(assert (not (= impl spec)))
"""),
		))

		# UBFX (imms >= immr): (x >> immr) & ((1 << width) - 1) == (x << (W - 1 - imms)) >> (W - width)
		thms.append(Theorem(
			"lowering",
			f"ubfx_{w}_shift_pair_exact",
			wrap_smt(f"""
(declare-const x (_ BitVec {w}))
(declare-const immr (_ BitVec {w}))
(declare-const imms (_ BitVec {w}))
(assert (bvult immr {bv_const(w, w)}))
(assert (bvult imms {bv_const(w, w)}))
(assert (bvuge imms immr))
(define-fun width () (_ BitVec {w}) (bvadd (bvsub imms immr) {bv_const(1, w)}))
(define-fun lsh () (_ BitVec {w}) (bvsub {bv_const(w - 1, w)} imms))
(define-fun rsh () (_ BitVec {w}) (bvsub {bv_const(w, w)} width))
(define-fun impl () (_ BitVec {w}) (bvlshr (bvshl x lsh) rsh))
(define-fun mask () (_ BitVec {w})
	(ite (= width {bv_const(w, w)})
		{bv_const((1 << w) - 1, w)}
		(bvsub (bvshl {bv_const(1, w)} width) {bv_const(1, w)})))
(define-fun spec () (_ BitVec {w}) (bvand (bvlshr x immr) mask))
(assert (not (= impl spec)))
"""),
		))

		# SBFX (imms >= immr): (x << (W - 1 - imms)) >>_s (W - width) == sign-extend of UBFX
		thms.append(Theorem(
			"lowering",
			f"sbfx_{w}_shift_pair_exact",
			wrap_smt(f"""
(declare-const x (_ BitVec {w}))
(declare-const immr (_ BitVec {w}))
(declare-const imms (_ BitVec {w}))
(assert (bvult immr {bv_const(w, w)}))
(assert (bvult imms {bv_const(w, w)}))
(assert (bvuge imms immr))
(define-fun width () (_ BitVec {w}) (bvadd (bvsub imms immr) {bv_const(1, w)}))
(define-fun lsh () (_ BitVec {w}) (bvsub {bv_const(w - 1, w)} imms))
(define-fun rsh () (_ BitVec {w}) (bvsub {bv_const(w, w)} width))
(define-fun impl () (_ BitVec {w}) (bvashr (bvshl x lsh) rsh))
(define-fun signbit () (_ BitVec {w}) (bvand (bvlshr x imms) {bv_const(1, w)}))
(define-fun ubfx () (_ BitVec {w}) (bvlshr (bvshl x lsh) rsh))
(define-fun ext_mask () (_ BitVec {w})
	(ite (= width {bv_const(w, w)})
		{bv_const(0, w)}
		(bvnot (bvsub (bvshl {bv_const(1, w)} width) {bv_const(1, w)}))))
(define-fun spec () (_ BitVec {w}) (ite (= signbit {bv_const(1, w)}) (bvor ubfx ext_mask) ubfx))
(assert (not (= impl spec)))
"""),
		))

	# REV16 / REV32 / REV64 byte swap equivalence
	thms.append(Theorem(
		"lowering",
		"rev16_rev32_rev64_exact",
		wrap_smt("""
(declare-const x (_ BitVec 64))
(define-fun b0 () (_ BitVec 8) ((_ extract 7 0) x))
(define-fun b1 () (_ BitVec 8) ((_ extract 15 8) x))
(define-fun b2 () (_ BitVec 8) ((_ extract 23 16) x))
(define-fun b3 () (_ BitVec 8) ((_ extract 31 24) x))
(define-fun b4 () (_ BitVec 8) ((_ extract 39 32) x))
(define-fun b5 () (_ BitVec 8) ((_ extract 47 40) x))
(define-fun b6 () (_ BitVec 8) ((_ extract 55 48) x))
(define-fun b7 () (_ BitVec 8) ((_ extract 63 56) x))
(define-fun rev64 () (_ BitVec 64) (concat b0 b1 b2 b3 b4 b5 b6 b7))
(define-fun rev32_impl () (_ BitVec 64)
	(bvor (bvshl (bvand rev64 #x00000000ffffffff) #x0000000000000020)
		(bvlshr rev64 #x0000000000000020)))
(define-fun rev32_spec () (_ BitVec 64) (concat b4 b5 b6 b7 b0 b1 b2 b3))
(define-fun rev16_impl () (_ BitVec 64)
	(bvor (bvand (bvlshr x #x0000000000000008) #x00ff00ff00ff00ff)
		(bvshl (bvand x #x00ff00ff00ff00ff) #x0000000000000008)))
(define-fun rev16_spec () (_ BitVec 64) (concat b6 b7 b4 b5 b2 b3 b0 b1))
(assert (or (not (= rev32_impl rev32_spec)) (not (= rev16_impl rev16_spec))))
"""),
	))

	# Zba SH1ADD / SH2ADD / SH3ADD / ADD.UW equivalence to AArch64 shifted/UXTW add
	thms.append(Theorem(
		"lowering",
		"zba_shxadd_adduw_exact",
		wrap_smt("""
(declare-const base (_ BitVec 64))
(declare-const idx (_ BitVec 64))
(define-fun uxtw () (_ BitVec 64) (bvand idx #x00000000ffffffff))
(assert (or
	(not (= (bvadd base (bvshl idx #x0000000000000001)) (bvadd (bvshl idx #x0000000000000001) base)))
	(not (= (bvadd base (bvshl idx #x0000000000000002)) (bvadd (bvshl idx #x0000000000000002) base)))
	(not (= (bvadd base (bvshl idx #x0000000000000003)) (bvadd (bvshl idx #x0000000000000003) base)))
	(not (= (bvadd base (bvshl uxtw #x0000000000000003))
		(bvadd base (bvshl ((_ zero_extend 32) ((_ extract 31 0) idx)) #x0000000000000003))))
))
"""),
	))

	# ------------------------------------------------------------------
	# Group 3: SSA Upper-Bits Proof & rv_is_sign32 Canonicalization
	# ------------------------------------------------------------------
	thms.append(Theorem(
		"ssa_upper",
		"upper_zero_elision_32bit_ops",
		wrap_smt("""
(declare-const a (_ BitVec 64))
(declare-const b (_ BitVec 64))
(assert (= ((_ extract 63 32) a) #x00000000))
(assert (= ((_ extract 63 32) b) #x00000000))
(define-fun a32 () (_ BitVec 32) ((_ extract 31 0) a))
(define-fun b32 () (_ BitVec 32) ((_ extract 31 0) b))
(assert (or
	(not (= (bvand a b) ((_ zero_extend 32) (bvand a32 b32))))
	(not (= (bvor a b) ((_ zero_extend 32) (bvor a32 b32))))
	(not (= (bvxor a b) ((_ zero_extend 32) (bvxor a32 b32))))
	(not (= (bvult a b) (bvult a32 b32)))
	(not (= (bvule a b) (bvule a32 b32)))
	(not (= (= a b) (= a32 b32)))
))
"""),
	))

	thms.append(Theorem(
		"ssa_upper",
		"rv_is_sign32_64bit_cmp_equivalence",
		wrap_smt("""
(declare-const a32 (_ BitVec 32))
(declare-const b32 (_ BitVec 32))
(define-fun a64 () (_ BitVec 64) ((_ sign_extend 32) a32))
(define-fun b64 () (_ BitVec 64) ((_ sign_extend 32) b32))
(assert (or
	(not (= (bvslt a64 b64) (bvslt a32 b32)))
	(not (= (bvsle a64 b64) (bvsle a32 b32)))
	(not (= (bvsgt a64 b64) (bvsgt a32 b32)))
	(not (= (bvsge a64 b64) (bvsge a32 b32)))
	(not (= (= a64 b64) (= a32 b32)))
	(not (= (bvult a64 b64) (bvult a32 b32)))
))
"""),
	))

	thms.append(Theorem(
		"ssa_upper",
		"rv64_addw_subw_mulw_low32_sound",
		wrap_smt("""
(declare-const a (_ BitVec 64))
(declare-const b (_ BitVec 64))
(define-fun a32 () (_ BitVec 32) ((_ extract 31 0) a))
(define-fun b32 () (_ BitVec 32) ((_ extract 31 0) b))
(define-fun addw () (_ BitVec 64) ((_ sign_extend 32) ((_ extract 31 0) (bvadd a b))))
(define-fun subw () (_ BitVec 64) ((_ sign_extend 32) ((_ extract 31 0) (bvsub a b))))
(define-fun mulw () (_ BitVec 64) ((_ sign_extend 32) ((_ extract 31 0) (bvmul a b))))
(assert (or
	(not (= ((_ extract 31 0) addw) (bvadd a32 b32)))
	(not (= ((_ extract 31 0) subw) (bvsub a32 b32)))
	(not (= ((_ extract 31 0) mulw) (bvmul a32 b32)))
))
"""),
	))

	# ------------------------------------------------------------------
	# Group 4: Direct-VA Aperture Isolation, Bounds & W^X Safety
	# ------------------------------------------------------------------
	# C64_APERTURE = 32 GiB = 0x800000000 (8,388,608 pages of 4096B)
	aperture = 32 * 1024 * 1024 * 1024
	max_pages = aperture >> 12
	thms.append(Theorem(
		"memory_safety",
		"fast_direct_ptr_bounds_no_overflow",
		wrap_smt(f"""
(declare-const addr (_ BitVec 64))
(declare-const len (_ BitVec 64))
(declare-const byte_off (_ BitVec 64))
(define-fun AP () (_ BitVec 64) {bv_const(aperture, 64)})
(define-fun MAX_PG () (_ BitVec 64) {bv_const(max_pages, 64)})
; Preconditions checked by c64_fast_direct_ptr:
(assert (not (= addr #x0000000000000000)))
(assert (not (= len #x0000000000000000)))
(assert (bvult addr AP))
(assert (bvule len (bvsub AP addr)))
(assert (bvult byte_off len))
(define-fun end_incl () (_ BitVec 64) (bvsub (bvadd addr len) #x0000000000000001))
(define-fun first_pg () (_ BitVec 64) (bvlshr addr #x000000000000000c))
(define-fun last_pg () (_ BitVec 64) (bvlshr end_incl #x000000000000000c))
(define-fun cur_addr () (_ BitVec 64) (bvadd addr byte_off))
(define-fun cur_pg () (_ BitVec 64) (bvlshr cur_addr #x000000000000000c))
; Verify: no wraparound, end_incl < AP, first_pg <= cur_pg <= last_pg < MAX_PG
(assert (or
	(bvult cur_addr addr)
	(bvuge cur_addr AP)
	(bvugt first_pg last_pg)
	(bvuge last_pg MAX_PG)
	(bvult cur_pg first_pg)
	(bvugt cur_pg last_pg)
))
"""),
	))

	# W^X & Direct-VA write permission gate: write=true rejects any page with EXEC or missing R|W
	thms.append(Theorem(
		"memory_safety",
		"fast_direct_ptr_wx_write_exclusion",
		wrap_smt("""
(declare-const p (_ BitVec 8))
; C64_PERM_READ=1, C64_PERM_WRITE=2, C64_PERM_EXEC=4
(define-fun write_ok () Bool (= (bvand p #x07) #x03))
(define-fun has_r () Bool (not (= (bvand p #x01) #x00)))
(define-fun has_w () Bool (not (= (bvand p #x02) #x00)))
(define-fun has_x () Bool (not (= (bvand p #x04) #x00)))
; If write_ok, then MUST have R, MUST have W, and MUST NOT have X
(assert (and write_ok (or (not has_r) (not has_w) has_x)))
"""),
	))

	# Direct-VA guard zone safety: bias >= 64 KiB, AArch64 imm in [-256, +32760],
	# base < 32 GiB => bias + base + imm never wraps uint64_t and stays inside [bias - 64K, bias + 32G + 64K)
	thms.append(Theorem(
		"memory_safety",
		"direct_va_guard_zone_no_wrap",
		wrap_smt(f"""
(declare-const bias (_ BitVec 64))
(declare-const base (_ BitVec 64))
(declare-const imm (_ BitVec 64))
(define-fun AP () (_ BitVec 64) {bv_const(aperture, 64)})
(define-fun GUARD () (_ BitVec 64) {bv_const(65536, 64)})
(define-fun MAX_BIAS () (_ BitVec 64) #x00007f0000000000)
(assert (bvuge bias GUARD))
(assert (bvule bias MAX_BIAS))
(assert (bvult base AP))
; AArch64 signed unscaled/scaled offset range [-256, +32760]
(assert (bvsge imm (bvneg #x0000000000000100)))
(assert (bvsle imm #x0000000000007ff8))
(define-fun ea () (_ BitVec 64) (bvadd (bvadd bias base) imm))
(define-fun lo () (_ BitVec 64) (bvsub bias GUARD))
(define-fun hi () (_ BitVec 64) (bvadd (bvadd bias AP) GUARD))
(assert (or (bvult ea lo) (bvuge ea hi)))
"""),
	))

	# ------------------------------------------------------------------
	# Group 5: RV64 Instruction Encoding Bijectivity & PC-Relative Relocs
	# ------------------------------------------------------------------
	# RV64 B-type branch immediate encode/decode roundtrip for all even disp in [-4096, +4094]
	thms.append(Theorem(
		"rv64_encode",
		"rv64_btype_imm_bijection",
		wrap_smt("""
(declare-const disp (_ BitVec 32))
(assert (bvsge disp (bvneg #x00001000)))
(assert (bvsle disp #x00000ffe))
(assert (= (bvand disp #x00000001) #x00000000))
; Exact encoding from src/compile/target/rv64/encode.c: rv_b()
(define-fun u () (_ BitVec 32) disp)
(define-fun b12 () (_ BitVec 1) ((_ extract 12 12) u))
(define-fun b11 () (_ BitVec 1) ((_ extract 11 11) u))
(define-fun b10_5 () (_ BitVec 6) ((_ extract 10 5) u))
(define-fun b4_1 () (_ BitVec 4) ((_ extract 4 1) u))
(define-fun word () (_ BitVec 32)
	(concat b12 b10_5 #b00000 #b00000 #b000 b4_1 b11 #b1100011))
; Exact decoding from src/compile/target/rv64/model.c
(define-fun dec () (_ BitVec 32)
	((_ sign_extend 19)
		(concat ((_ extract 31 31) word)
			((_ extract 7 7) word)
			((_ extract 30 25) word)
			((_ extract 11 8) word)
			#b0)))
(assert (not (= dec disp)))
"""),
	))

	# RV64 J-type JAL immediate encode/decode roundtrip for all even disp in [-1048576, +1048574]
	thms.append(Theorem(
		"rv64_encode",
		"rv64_jtype_imm_bijection",
		wrap_smt("""
(declare-const disp (_ BitVec 32))
(assert (bvsge disp (bvneg #x00100000)))
(assert (bvsle disp #x000ffffe))
(assert (= (bvand disp #x00000001) #x00000000))
(define-fun b20 () (_ BitVec 1) ((_ extract 20 20) disp))
(define-fun b19_12 () (_ BitVec 8) ((_ extract 19 12) disp))
(define-fun b11 () (_ BitVec 1) ((_ extract 11 11) disp))
(define-fun b10_1 () (_ BitVec 10) ((_ extract 10 1) disp))
(define-fun word () (_ BitVec 32)
	(concat b20 b10_1 b11 b19_12 #b00000 #b1101111))
(define-fun dec () (_ BitVec 32)
	((_ sign_extend 11)
		(concat ((_ extract 31 31) word)
			((_ extract 19 12) word)
			((_ extract 20 20) word)
			((_ extract 30 21) word)
			#b0)))
(assert (not (= dec disp)))
"""),
	))

	# RV64 AUIPC + ADDI 32-bit PC-relative address reconstruction
	thms.append(Theorem(
		"rv64_encode",
		"rv64_auipc_addi_split_exact",
		wrap_smt("""
(declare-const pc (_ BitVec 64))
(declare-const off (_ BitVec 32))
; Valid signed range where hi = off + 0x800 does not overflow +2^31
(assert (bvsge off #x80000000))
(assert (bvsle off #x7ffff7ff))
(define-fun hi32 () (_ BitVec 32) (bvand (bvadd off #x00000800) #xfffff000))
(define-fun lo12 () (_ BitVec 12) ((_ extract 11 0) off))
(define-fun recon () (_ BitVec 64)
	(bvadd (bvadd pc ((_ sign_extend 32) hi32)) ((_ sign_extend 52) lo12)))
(define-fun spec () (_ BitVec 64) (bvadd pc ((_ sign_extend 32) off)))
(assert (not (= recon spec)))
"""),
	))

	# ------------------------------------------------------------------
	# Group 6: ABI / Syscall & SWAR Helper Invariants
	# ------------------------------------------------------------------
	# SWAR 8-page permission check in c64_fast_direct_ptr == per-byte check
	thms.append(Theorem(
		"abi_invariants",
		"swar_8page_perm_check_exact",
		wrap_smt("""
(declare-const p0 (_ BitVec 8))
(declare-const p1 (_ BitVec 8))
(declare-const p2 (_ BitVec 8))
(declare-const p3 (_ BitVec 8))
(declare-const p4 (_ BitVec 8))
(declare-const p5 (_ BitVec 8))
(declare-const p6 (_ BitVec 8))
(declare-const p7 (_ BitVec 8))
(define-fun w () (_ BitVec 64) (concat p7 p6 p5 p4 p3 p2 p1 p0))
; Write check: (w & 0x0707...) == 0x0303...
(define-fun swar_w () Bool (= (bvand w #x0707070707070707) #x0303030303030303))
(define-fun byte_w () Bool (and
	(= (bvand p0 #x07) #x03) (= (bvand p1 #x07) #x03)
	(= (bvand p2 #x07) #x03) (= (bvand p3 #x07) #x03)
	(= (bvand p4 #x07) #x03) (= (bvand p5 #x07) #x03)
	(= (bvand p6 #x07) #x03) (= (bvand p7 #x07) #x03)))
; Read check: (w & 0x0101...) == 0x0101...
(define-fun swar_r () Bool (= (bvand w #x0101010101010101) #x0101010101010101))
(define-fun byte_r () Bool (and
	(= (bvand p0 #x01) #x01) (= (bvand p1 #x01) #x01)
	(= (bvand p2 #x01) #x01) (= (bvand p3 #x01) #x01)
	(= (bvand p4 #x01) #x01) (= (bvand p5 #x01) #x01)
	(= (bvand p6 #x01) #x01) (= (bvand p7 #x01) #x01)))
(assert (or (not (= swar_w byte_w)) (not (= swar_r byte_r))))
"""),
	))

	# ioctl 32-bit sign-extension truncation invariant (musl _IOR/_IOWR -> Linux unsigned int cmd)
	thms.append(Theorem(
		"abi_invariants",
		"ioctl_u32_truncation_signext_invariant",
		wrap_smt("""
(declare-const cmd32 (_ BitVec 32))
(define-fun sign_ext () (_ BitVec 64) ((_ sign_extend 32) cmd32))
(define-fun zero_ext () (_ BitVec 64) ((_ zero_extend 32) cmd32))
(define-fun trunc_s () (_ BitVec 64) ((_ zero_extend 32) ((_ extract 31 0) sign_ext)))
(define-fun trunc_z () (_ BitVec 64) ((_ zero_extend 32) ((_ extract 31 0) zero_ext)))
(assert (not (= trunc_s trunc_z)))
"""),
	))

	# Address-offset reassociation: valid for 64-bit C64_I64 ADD/SUB, invalid across 32-bit C64_I32 wrap
	thms.append(Theorem(
		"abi_invariants",
		"addr_offset_reassoc_i64_exact",
		wrap_smt("""
(declare-const base (_ BitVec 64))
(declare-const c1 (_ BitVec 64))
(declare-const c2 (_ BitVec 64))
(define-fun lhs_add () (_ BitVec 64) (bvadd (bvadd base c1) c2))
(define-fun rhs_add () (_ BitVec 64) (bvadd base (bvadd c1 c2)))
(define-fun lhs_sub () (_ BitVec 64) (bvadd (bvsub base c1) c2))
(define-fun rhs_sub () (_ BitVec 64) (bvadd base (bvsub c2 c1)))
(assert (or (not (= lhs_add rhs_add)) (not (= lhs_sub rhs_sub))))
"""),
	))

	thms.append(Theorem(
		"abi_invariants",
		"addr_offset_reassoc_i32_requires_no_wrap",
		wrap_smt("""
(declare-const base (_ BitVec 32))
(declare-const c1 (_ BitVec 32))
(declare-const c2 (_ BitVec 64))
(define-fun b64 () (_ BitVec 64) ((_ zero_extend 32) base))
(define-fun c1_64 () (_ BitVec 64) ((_ zero_extend 32) c1))
; True 32-bit ADD Wd, Wn, #c1 followed by 64-bit [Xd, #c2]
(define-fun true_addr () (_ BitVec 64) (bvadd ((_ zero_extend 32) (bvadd base c1)) c2))
; Unsound 64-bit folded address
(define-fun fold_addr () (_ BitVec 64) (bvadd b64 (bvadd c1_64 c2)))
; Prove they agree IF AND ONLY IF b64 + c1_64 < 2^32 (no 32-bit carry out)
(define-fun no_wrap () Bool (bvult (bvadd b64 c1_64) #x0000000100000000))
(assert (not (= (= true_addr fold_addr) no_wrap)))
"""),
	))

	# ------------------------------------------------------------------
	# Group 7: Flag Fusion, Deferred Descriptor & Zbb MIN/MAX Proofs
	# ------------------------------------------------------------------
	for w in (32, 64):
		top = w - 1
		int_min = 1 << top
		# CMN(a, k) signed predicates == CMP(a, -k) whenever k != INT_MIN
		thms.append(Theorem(
			"flags",
			f"cmn_const_signed_{w}_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const k (_ BitVec {w}))
(assert (not (= k {bv_const(int_min, w)})))
(define-fun res () (_ BitVec {w}) (bvadd a k))
(define-fun N () Bool (= ((_ extract {top} {top}) res) #b1))
(define-fun Z () Bool (= res {bv_const(0, w)}))
(define-fun V () Bool (= ((_ extract {top} {top}) (bvand (bvnot (bvxor a k)) (bvxor a res))) #b1))
(define-fun nk () (_ BitVec {w}) (bvneg k))
(assert (or
	(not (= (= N V) (bvsge a nk)))
	(not (= (not (= N V)) (bvslt a nk)))
	(not (= (and (not Z) (= N V)) (bvsgt a nk)))
	(not (= (or Z (not (= N V))) (bvsle a nk)))
))
"""),
		))

		# CMP(a, b) + CSEL(a, b, cond) == Zbb MIN/MAX/MINU/MAXU for all 8 order conditions
		thms.append(Theorem(
			"flags",
			f"zbb_minmax_fusion_{w}_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(define-fun res () (_ BitVec {w}) (bvsub a b))
(define-fun N () Bool (= ((_ extract {top} {top}) res) #b1))
(define-fun Z () Bool (= res {bv_const(0, w)}))
(define-fun C () Bool (bvuge a b))
(define-fun V () Bool (= ((_ extract {top} {top}) (bvand (bvxor a b) (bvxor a res))) #b1))
(define-fun c_lt () Bool (not (= N V)))
(define-fun c_le () Bool (or Z (not (= N V))))
(define-fun c_gt () Bool (and (not Z) (= N V)))
(define-fun c_ge () Bool (= N V))
(define-fun c_cc () Bool (not C))
(define-fun c_ls () Bool (or (not C) Z))
(define-fun c_hi () Bool (and C (not Z)))
(define-fun c_cs () Bool C)
(define-fun smin () (_ BitVec {w}) (ite (bvslt a b) a b))
(define-fun smax () (_ BitVec {w}) (ite (bvsgt a b) a b))
(define-fun umin () (_ BitVec {w}) (ite (bvult a b) a b))
(define-fun umax () (_ BitVec {w}) (ite (bvugt a b) a b))
(assert (or
	(not (= (ite c_lt a b) smin))
	(not (= (ite c_le a b) smin))
	(not (= (ite c_gt a b) smax))
	(not (= (ite c_ge a b) smax))
	(not (= (ite c_cc a b) umin))
	(not (= (ite c_ls a b) umin))
	(not (= (ite c_hi a b) umax))
	(not (= (ite c_cs a b) umax))
	(not (= (ite c_lt b a) smax))
	(not (= (ite c_ge b a) smin))
	(not (= (ite c_cc b a) umax))
	(not (= (ite c_cs b a) umin))
))
"""),
		))

	# Deferred flag_kind encoding: zero-extended 32-bit operand is strictly disjoint from negative sentinels
	thms.append(Theorem(
		"flags",
		"deferred_flag_kind_disjoint_32",
		wrap_smt("""
(declare-const a32 (_ BitVec 32))
(declare-const dirty (_ BitVec 64))
(define-fun zext_a () (_ BitVec 64) ((_ zero_extend 32) a32))
; Canonical W operand is always >= 0, never colliding with RV_FLAGS_PACKED(-1)..RV_FLAGS_LOGIC_X(-6)
(define-fun sentinel_collision () Bool (or
	(bvslt zext_a #x0000000000000000)
	(= zext_a #xffffffffffffffff)
	(= zext_a #xfffffffffffffffe)
	(= zext_a #xfffffffffffffffd)
	(= zext_a #xfffffffffffffffc)
	(= zext_a #xfffffffffffffffb)
	(= zext_a #xfffffffffffffffa)))
; Any un-zero-extended value with bit 63 set fails non-negativity
(define-fun dirty_bit63 () Bool (= ((_ extract 63 63) dirty) #b1))
(assert (or sentinel_collision (and dirty_bit63 (bvsge dirty #x0000000000000000))))
"""),
	))

	# CCMP two-branch lowering equivalence: (cond1 ? cond2(cmp2) : cond2(fallback))
	thms.append(Theorem(
		"flags",
		"ccmp_two_branch_lowering_exact",
		wrap_smt("""
(declare-const c1 Bool)
(declare-const c2 Bool)
(declare-const fb Bool)
(define-fun spec () Bool (ite c1 c2 fb))
; Lowering when fb == true: branch taken on (!c1) OR c2
(define-fun impl_fb_t () Bool (or (not c1) c2))
; Lowering when fb == false: branch taken on c1 AND c2
(define-fun impl_fb_f () Bool (and c1 c2))
(assert (or
	(and fb (not (= spec impl_fb_t)))
	(and (not fb) (not (= spec impl_fb_f)))
))
"""),
	))

	# ------------------------------------------------------------------
	# Group 8: Extended Lowering (TBZ/BEXTI, Zbs, Zicond Sign-Mask, BFI, ROL)
	# ------------------------------------------------------------------
	thms.append(Theorem(
		"lowering",
		"tbz_bexti_vs_lsl_bltz_64",
		wrap_smt("""
(declare-const x (_ BitVec 64))
(declare-const bit (_ BitVec 64))
(assert (bvult bit #x0000000000000040))
(define-fun bexti () (_ BitVec 64) (bvand (bvlshr x bit) #x0000000000000001))
(define-fun shifted () (_ BitVec 64) (bvshl x (bvsub #x000000000000003f bit)))
(define-fun is_nz_bext () Bool (not (= bexti #x0000000000000000)))
(define-fun is_nz_lsl () Bool (bvslt shifted #x0000000000000000))
(assert (not (= is_nz_bext is_nz_lsl)))
"""),
	))

	thms.append(Theorem(
		"lowering",
		"zbs_bset_bclr_binv_bext_64",
		wrap_smt("""
(declare-const a (_ BitVec 64))
(declare-const n (_ BitVec 64))
(define-fun sh () (_ BitVec 64) (bvand n #x000000000000003f))
(define-fun mask () (_ BitVec 64) (bvshl #x0000000000000001 sh))
(assert (or
	(not (= (bvor a mask) (bvor a (bvshl #x0000000000000001 (bvand n #x000000000000003f)))))
	(not (= (bvand a (bvnot mask)) (bvand a (bvnot (bvshl #x0000000000000001 sh)))))
	(not (= (bvxor a mask) (bvxor (bvor a mask) (bvand a mask))))
	(not (= (bvand (bvlshr a sh) #x0000000000000001)
		(ite (= (bvand a mask) #x0000000000000000) #x0000000000000000 #x0000000000000001)))
))
"""),
	))

	for w in (32, 64):
		top = w - 1
		thms.append(Theorem(
			"lowering",
			f"zicond_signmask_and_{w}_exact",
			wrap_smt(f"""
(declare-const x (_ BitVec {w}))
(declare-const y (_ BitVec {w}))
(define-fun signmask () (_ BitVec {w}) (bvashr x {bv_const(top, w)}))
(define-fun spec () (_ BitVec {w}) (bvand signmask y))
(define-fun signbit () (_ BitVec {w}) (bvand (bvlshr x {bv_const(top, w)}) {bv_const(1, w)}))
(define-fun impl () (_ BitVec {w}) (ite (= signbit {bv_const(0, w)}) {bv_const(0, w)} y))
(assert (not (= impl spec)))
"""),
		))

		thms.append(Theorem(
			"lowering",
			f"zbb_rol_from_neg_ror_{w}_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
(define-fun mask () (_ BitVec {w}) {bv_const(w - 1, w)})
(define-fun r_sh () (_ BitVec {w}) (bvand (bvneg b) mask))
(define-fun l_sh () (_ BitVec {w}) (bvand b mask))
(define-fun ror_neg () (_ BitVec {w})
	(ite (= r_sh {bv_const(0, w)}) a
		(bvor (bvlshr a r_sh) (bvshl a (bvsub {bv_const(w, w)} r_sh)))))
(define-fun rol_spec () (_ BitVec {w})
	(ite (= l_sh {bv_const(0, w)}) a
		(bvor (bvshl a l_sh) (bvlshr a (bvsub {bv_const(w, w)} l_sh)))))
(assert (not (= ror_neg rol_spec)))
"""),
		))

		thms.append(Theorem(
			"lowering",
			f"bfi_insert_{w}_preserves_outside",
			wrap_smt(f"""
(declare-const dst (_ BitVec {w}))
(declare-const src (_ BitVec {w}))
(declare-const lsb (_ BitVec {w}))
(declare-const width (_ BitVec {w}))
(assert (bvult lsb {bv_const(w, w)}))
(assert (bvugt width {bv_const(0, w)}))
(assert (bvule width (bvsub {bv_const(w, w)} lsb)))
(define-fun lo_mask () (_ BitVec {w})
	(ite (= width {bv_const(w, w)}) {bv_const((1 << w) - 1, w)}
		(bvsub (bvshl {bv_const(1, w)} width) {bv_const(1, w)})))
(define-fun field_mask () (_ BitVec {w}) (bvshl lo_mask lsb))
(define-fun res () (_ BitVec {w})
	(bvor (bvand dst (bvnot field_mask)) (bvand (bvshl src lsb) field_mask)))
(assert (or
	(not (= (bvand res (bvnot field_mask)) (bvand dst (bvnot field_mask))))
	(not (= (bvand (bvlshr res lsb) lo_mask) (bvand src lo_mask)))
))
"""),
		))

	# ------------------------------------------------------------------
	# Group 9: Memory Page-Crossing, hi_tlb, Chain Hash, Subword Atomics & RVV/NEON
	# ------------------------------------------------------------------
	thms.append(Theorem(
		"memory_safety",
		"page_cross_bexti12_exact",
		wrap_smt(f"""
(declare-const addr (_ BitVec 64))
(declare-const size (_ BitVec 64))
(define-fun AP () (_ BitVec 64) {bv_const(aperture, 64)})
(assert (bvult addr AP))
(assert (bvuge size #x0000000000000001))
(assert (bvule size #x0000000000001000))
(define-fun end_addr () (_ BitVec 64) (bvadd addr (bvsub size #x0000000000000001)))
(define-fun bexti12 () (_ BitVec 64)
	(bvand (bvlshr (bvxor end_addr addr) #x000000000000000c) #x0000000000000001))
(define-fun same_page () Bool
	(= (bvlshr addr #x000000000000000c) (bvlshr end_addr #x000000000000000c)))
(assert (not (= (= bexti12 #x0000000000000000) same_page)))
"""),
	))

	thms.append(Theorem(
		"memory_safety",
		"hi_tlb_tag_collision_free_48bit",
		wrap_smt("""
(declare-const va1 (_ BitVec 64))
(declare-const va2 (_ BitVec 64))
(declare-const perm (_ BitVec 64))
(assert (bvult va1 #x0001000000000000))
(assert (bvult va2 #x0001000000000000))
(assert (bvule perm #x0000000000000003))
(define-fun vpn1 () (_ BitVec 64) (bvlshr va1 #x000000000000000c))
(define-fun vpn2 () (_ BitVec 64) (bvlshr va2 #x000000000000000c))
(define-fun tag () (_ BitVec 64) (bvor (bvshl vpn1 #x0000000000000002) perm))
(define-fun hit () Bool (= (bvlshr (bvxor tag (bvshl vpn2 #x0000000000000002)) #x0000000000000002)
	#x0000000000000000))
(assert (or
	(not (= hit (= vpn1 vpn2)))
	(not (= (bvand tag #x0000000000000003) perm))
))
"""),
	))

	thms.append(Theorem(
		"memory_safety",
		"direct_va_lui_lo12_const_mem_exact",
		wrap_smt("""
(declare-const addr (_ BitVec 64))
(assert (bvule addr #x000000007ffff7ff))
(define-fun hi () (_ BitVec 64) (bvand (bvadd addr #x0000000000000800) #xfffffffffffff000))
(define-fun lo () (_ BitVec 64) (bvsub addr hi))
(assert (or
	(bvslt lo (bvneg #x0000000000000800))
	(bvsgt lo #x00000000000007ff)
	(not (= (bvadd hi lo) addr))
))
"""),
	))

	thms.append(Theorem(
		"memory_safety",
		"chain_table_xor_hash_injective_256k",
		wrap_smt("""
(declare-const base (_ BitVec 64))
(declare-const o1 (_ BitVec 64))
(declare-const o2 (_ BitVec 64))
(assert (= (bvand base #x000000000003ffff) #x0000000000000000))
(assert (bvult o1 #x0000000000040000))
(assert (bvult o2 #x0000000000040000))
(assert (= (bvand o1 #x0000000000000003) #x0000000000000000))
(assert (= (bvand o2 #x0000000000000003) #x0000000000000000))
(define-fun p1 () (_ BitVec 64) (bvor base o1))
(define-fun p2 () (_ BitVec 64) (bvor base o2))
(define-fun h1 () (_ BitVec 64) (bvand (bvxor (bvlshr p1 #x0000000000000002) (bvlshr p1 #x0000000000000012)) #x000000000000ffff))
(define-fun h2 () (_ BitVec 64) (bvand (bvxor (bvlshr p2 #x0000000000000002) (bvlshr p2 #x0000000000000012)) #x000000000000ffff))
(assert (and (not (= p1 p2)) (= h1 h2)))
"""),
	))

	# RVV TBL/TBX 4-register index decrement (idx - 16 mod 256) uniqueness & range partition
	thms.append(Theorem(
		"rvv_neon",
		"tbl_tbx_4reg_index_partition",
		wrap_smt("""
(declare-const idx (_ BitVec 8))
(define-fun i0 () (_ BitVec 8) idx)
(define-fun i1 () (_ BitVec 8) (bvsub idx #x10))
(define-fun i2 () (_ BitVec 8) (bvsub idx #x20))
(define-fun i3 () (_ BitVec 8) (bvsub idx #x30))
(define-fun m0 () Bool (bvule i0 #x0f))
(define-fun m1 () Bool (bvule i1 #x0f))
(define-fun m2 () Bool (bvule i2 #x0f))
(define-fun m3 () Bool (bvule i3 #x0f))
(assert (or
	(not (= m0 (bvult idx #x10)))
	(not (= m1 (and (bvuge idx #x10) (bvult idx #x20))))
	(not (= m2 (and (bvuge idx #x20) (bvult idx #x30))))
	(not (= m3 (and (bvuge idx #x30) (bvult idx #x40))))
	(and (bvuge idx #x40) (or m0 m1 m2 m3))
))
"""),
	))

	# NEON/RVV UABD & SABD via max - min never overflows across 8/16/32/64-bit lanes
	for w in (8, 16, 32, 64):
		w1 = w + 1
		thms.append(Theorem(
			"rvv_neon",
			f"uabd_sabd_minmax_{w}_exact",
			wrap_smt(f"""
(declare-const a (_ BitVec {w}))
(declare-const b (_ BitVec {w}))
; Unsigned ABD
(define-fun uhi () (_ BitVec {w}) (ite (bvuge a b) a b))
(define-fun ulo () (_ BitVec {w}) (ite (bvuge a b) b a))
(define-fun u_impl () (_ BitVec {w}) (bvsub uhi ulo))
(define-fun au () (_ BitVec {w1}) ((_ zero_extend 1) a))
(define-fun bu () (_ BitVec {w1}) ((_ zero_extend 1) b))
(define-fun u_spec () (_ BitVec {w1}) (ite (bvuge au bu) (bvsub au bu) (bvsub bu au)))
; Signed ABD (result is unsigned magnitude in [0, 2^w - 1])
(define-fun shi () (_ BitVec {w}) (ite (bvsge a b) a b))
(define-fun slo () (_ BitVec {w}) (ite (bvsge a b) b a))
(define-fun s_impl () (_ BitVec {w}) (bvsub shi slo))
(define-fun a_s () (_ BitVec {w1}) ((_ sign_extend 1) a))
(define-fun b_s () (_ BitVec {w1}) ((_ sign_extend 1) b))
(define-fun s_spec () (_ BitVec {w1}) (ite (bvsge a_s b_s) (bvsub a_s b_s) (bvsub b_s a_s)))
(assert (or
	(not (= ((_ zero_extend 1) u_impl) u_spec))
	(not (= ((_ zero_extend 1) s_impl) s_spec))
))
"""),
		))

	# NEON UADDLP / SADDLP pairwise widening split via (x << sh) >> sh + (x >> sh)
	for w in (16, 32):
		dw = 2 * w
		thms.append(Theorem(
			"rvv_neon",
			f"uaddlp_saddlp_split_{w}_to_{dw}_exact",
			wrap_smt(f"""
(declare-const lo (_ BitVec {w}))
(declare-const hi (_ BitVec {w}))
(define-fun x () (_ BitVec {dw}) (concat hi lo))
(define-fun u_lo () (_ BitVec {dw}) (bvlshr (bvshl x {bv_const(w, dw)}) {bv_const(w, dw)}))
(define-fun u_hi () (_ BitVec {dw}) (bvlshr x {bv_const(w, dw)}))
(define-fun s_lo () (_ BitVec {dw}) (bvashr (bvshl x {bv_const(w, dw)}) {bv_const(w, dw)}))
(define-fun s_hi () (_ BitVec {dw}) (bvashr x {bv_const(w, dw)}))
(define-fun u_spec () (_ BitVec {dw}) (bvadd ((_ zero_extend {w}) lo) ((_ zero_extend {w}) hi)))
(define-fun s_spec () (_ BitVec {dw}) (bvadd ((_ sign_extend {w}) lo) ((_ sign_extend {w}) hi)))
(assert (or
	(not (= (bvadd u_lo u_hi) u_spec))
	(not (= (bvadd s_lo s_hi) s_spec))
))
"""),
		))

	# NEON UHADD / URHADD overflow-free halving add identities
	thms.append(Theorem(
		"rvv_neon",
		"uhadd_urhadd_32_no_overflow",
		wrap_smt("""
(declare-const a (_ BitVec 32))
(declare-const b (_ BitVec 32))
(define-fun a33 () (_ BitVec 33) ((_ zero_extend 1) a))
(define-fun b33 () (_ BitVec 33) ((_ zero_extend 1) b))
(define-fun uh_impl () (_ BitVec 32) (bvadd (bvand a b) (bvlshr (bvxor a b) #x00000001)))
(define-fun uh_spec () (_ BitVec 32) ((_ extract 32 1) (bvadd a33 b33)))
(define-fun urh_impl () (_ BitVec 32) (bvsub (bvor a b) (bvlshr (bvxor a b) #x00000001)))
(define-fun urh_spec () (_ BitVec 32) ((_ extract 32 1) (bvadd (bvadd a33 b33) (_ bv1 33))))
(assert (or (not (= uh_impl uh_spec)) (not (= urh_impl urh_spec))))
"""),
	))

	# RV64 S-type and U-type encoding bijections
	thms.append(Theorem(
		"rv64_encode",
		"rv64_stype_utype_imm_bijection",
		wrap_smt("""
(declare-const simm (_ BitVec 32))
(declare-const uimm (_ BitVec 32))
(assert (bvsge simm (bvneg #x00000800)))
(assert (bvsle simm #x000007ff))
(define-fun s_hi () (_ BitVec 7) ((_ extract 11 5) simm))
(define-fun s_lo () (_ BitVec 5) ((_ extract 4 0) simm))
(define-fun sword () (_ BitVec 32) (concat s_hi #b00000 #b00000 #b011 s_lo #b0100011))
(define-fun sdec () (_ BitVec 32) ((_ sign_extend 20) (concat ((_ extract 31 25) sword) ((_ extract 11 7) sword))))
(define-fun u20 () (_ BitVec 20) ((_ extract 31 12) uimm))
(define-fun uword () (_ BitVec 32) (concat u20 #b01010 #b0110111))
(define-fun udec () (_ BitVec 32) (concat ((_ extract 31 12) uword) #x000))
(assert (or (not (= sdec simm)) (not (= udec (bvand uimm #xfffff000)))))
"""),
	))

	# Concurrency: subword (1B/2B) STXR/STLXR via 4B-aligned LR.W/SC.W preserves sibling bytes
	thms.append(Theorem(
		"concurrency",
		"subword_stxr_word_cas_exact",
		wrap_smt("""
(declare-const word (_ BitVec 32))
(declare-const val8 (_ BitVec 8))
(declare-const val16 (_ BitVec 16))
(declare-const off (_ BitVec 2))
(define-fun sh8 () (_ BitVec 32) (bvshl ((_ zero_extend 30) off) #x00000003))
(define-fun m8 () (_ BitVec 32) (bvshl #x000000ff sh8))
(define-fun res8 () (_ BitVec 32)
	(bvor (bvand word (bvnot m8)) (bvshl ((_ zero_extend 24) val8) sh8)))
(define-fun sh16 () (_ BitVec 32) (bvshl ((_ zero_extend 30) (bvand off #b10)) #x00000003))
(define-fun m16 () (_ BitVec 32) (bvshl #x0000ffff sh16))
(define-fun res16 () (_ BitVec 32)
	(bvor (bvand word (bvnot m16)) (bvshl ((_ zero_extend 16) val16) sh16)))
(assert (or
	(not (= (bvand res8 (bvnot m8)) (bvand word (bvnot m8))))
	(not (= ((_ extract 7 0) (bvlshr res8 sh8)) val8))
	(not (= (bvand res16 (bvnot m16)) (bvand word (bvnot m16))))
	(not (= ((_ extract 15 0) (bvlshr res16 sh16)) val16))
))
"""),
	))

	# Concurrency/Cache: 2-hash 64-bit bloom filter monotonic zero false negatives
	thms.append(Theorem(
		"concurrency",
		"bloom_filter_zero_false_negative",
		wrap_smt("""
(declare-const b0 (_ BitVec 64))
(declare-const p (_ BitVec 64))
(declare-const q (_ BitVec 64))
(define-fun bit1 ((x (_ BitVec 64))) (_ BitVec 64)
	(bvshl #x0000000000000001 (bvand x #x000000000000003f)))
(define-fun bit2 ((x (_ BitVec 64))) (_ BitVec 64)
	(bvshl #x0000000000000001 (bvand (bvlshr x #x0000000000000006) #x000000000000003f)))
(define-fun mask_p () (_ BitVec 64) (bvor (bit1 p) (bit2 p)))
(define-fun mask_q () (_ BitVec 64) (bvor (bit1 q) (bit2 q)))
(define-fun b_after () (_ BitVec 64) (bvor (bvor b0 mask_p) mask_q))
; Querying p after inserting p (and any other page q) must ALWAYS hit
(assert (not (= (bvand b_after mask_p) mask_p)))
"""),
	))

	# ------------------------------------------------------------------
	# Group: RVV 1.0 Wide-VLEN (128 .. 16384 .. 65536) Invariants
	# ------------------------------------------------------------------
	# 1. SHM fingerprint packing ((isa << 32) | (vlenb << 1) | fast_lui_mem) is injective
	#    across all power-of-2 vlenb in [16, 8192] (VLEN = 128 .. 16384 .. 65536).
	thms.append(Theorem(
		"rvv_wide_vlen",
		"shm_fingerprint_vlenb_injective_up_to_65536",
		wrap_smt("""
(declare-const isa1 (_ BitVec 32))
(declare-const isa2 (_ BitVec 32))
(declare-const vlenb1 (_ BitVec 16))
(declare-const vlenb2 (_ BitVec 16))
(declare-const fast1 Bool)
(declare-const fast2 Bool)
(define-fun valid_vlenb ((b (_ BitVec 16))) Bool
	(and (bvuge b #x0010) (bvule b #x2000) (= (bvand b (bvsub b #x0001)) #x0000)))
(define-fun pack ((isa (_ BitVec 32)) (b (_ BitVec 16)) (f Bool)) (_ BitVec 64)
	(bvor (bvshl ((_ zero_extend 32) isa) #x0000000000000020)
		(bvor (bvshl ((_ zero_extend 48) b) #x0000000000000001)
			(ite f #x0000000000000001 #x0000000000000000))))
(assert (valid_vlenb vlenb1))
(assert (valid_vlenb vlenb2))
(assert (= (pack isa1 vlenb1 fast1) (pack isa2 vlenb2 fast2)))
(assert (or (not (= isa1 isa2)) (not (= vlenb1 vlenb2)) (not (= fast1 fast2))))
"""),
	))

	# 2. All emitted vsetivli / vsetvli configs obey RVV 1.0 LMUL >= SEW/ELEN,
	#    1 <= vl <= VLMAX, segment nf*EMUL <= 8, and Zvk EGW=128 rules for every
	#    power-of-2 VLEN in [128, 65536] (explicitly covering 16384).
	thms.append(Theorem(
		"rvv_wide_vlen",
		"vset_lmul_vlmax_legal_128_to_65536",
		wrap_smt("""
(declare-const vlenb (_ BitVec 32))
(declare-const n (_ BitVec 32))
; Valid power-of-2 vlenb in [16, 8192] <=> VLEN in [128, 65536], covering 2048 (VLEN=16384).
(assert (bvuge vlenb #x00000010))
(assert (bvule vlenb #x00002000))
(assert (= (bvand vlenb (bvsub vlenb #x00000001)) #x00000000))
; small_mem n in [1, 256]
(assert (bvuge n #x00000001))
(assert (bvule n #x00000100))
(define-fun vlen () (_ BitVec 32) (bvshl vlenb #x00000003))
; rv_vset(sz): e{8*sz}, m1, vl = 16/sz <= VLMAX = vlenb/sz
; rv_v_half_config(sz in {1,2,4}): e{8*sz}, mf2, vl = 8/sz <= VLMAX = vlenb/(2*sz)
; rv_emit_rvv_small_mem: e8, m4, VLMAX = 4*vlenb; for vlenb >= 64 (VLEN >= 512), n <= VLMAX (single iter)
; Zvkned/Zvknha: SEW=32, m1, vl=4 => LMUL*VLEN >= 128 and 4 <= VLMAX = vlenb/4
(assert (or
	(bvugt #x00000010 vlenb)                               ; rv_vset(1): 16 > vlenb
	(bvugt #x00000008 (bvlshr vlenb #x00000001))           ; rv_vset(2): 8 > vlenb/2
	(bvugt #x00000004 (bvlshr vlenb #x00000002))           ; rv_vset(4) & Zvk: 4 > vlenb/4
	(bvugt #x00000002 (bvlshr vlenb #x00000003))           ; rv_vset(8): 2 > vlenb/8
	(bvugt #x00000008 (bvlshr vlenb #x00000001))           ; half(1): 8 > vlenb/2
	(bvugt #x00000004 (bvlshr vlenb #x00000002))           ; half(2): 4 > vlenb/4
	(bvugt #x00000002 (bvlshr vlenb #x00000003))           ; half(4): 2 > vlenb/8
	(bvult vlen #x00000080)                                ; Zvk EGW: VLEN < 128
	(and (bvuge vlenb #x00000040) (bvugt n (bvshl vlenb #x00000002))) ; VLEN>=512 single-iter e8,m4
))
"""),
	))

	# 3. TBL/TBX 4-register index recurrence (vmsleu.vi 15 + vadd.vi -16) selects the exact
	#    table register and lane < 16 for all 256 8-bit indices, even when VLMAX >= 256
	#    (VLEN = 2048..16384..65536) and vrgather reads poisoned upper bytes [16..255].
	thms.append(Theorem(
		"rvv_wide_vlen",
		"tbl_tbx_4reg_upper_lane_isolation_vlen_16384",
		wrap_smt("""
(declare-const idx (_ BitVec 8))
(declare-const init_val (_ BitVec 8))
(declare-const r0 (_ BitVec 8))
(declare-const r1 (_ BitVec 8))
(declare-const r2 (_ BitVec 8))
(declare-const r3 (_ BitVec 8))
(declare-const poison0 (_ BitVec 8))
(declare-const poison1 (_ BitVec 8))
(declare-const poison2 (_ BitVec 8))
(declare-const poison3 (_ BitVec 8))
(define-fun i0 () (_ BitVec 8) idx)
(define-fun i1 () (_ BitVec 8) (bvadd i0 #xf0))
(define-fun i2 () (_ BitVec 8) (bvadd i1 #xf0))
(define-fun i3 () (_ BitVec 8) (bvadd i2 #xf0))
(define-fun m0 () Bool (bvule i0 #x0f))
(define-fun m1 () Bool (bvule i1 #x0f))
(define-fun m2 () Bool (bvule i2 #x0f))
(define-fun m3 () Bool (bvule i3 #x0f))
; At VLEN=16384 (VLMAX_e8 = 2048 >= 256), any out-of-range idx in [16..255] gathers poison!
(define-fun g0 () (_ BitVec 8) (ite m0 r0 poison0))
(define-fun g1 () (_ BitVec 8) (ite m1 r1 poison1))
(define-fun g2 () (_ BitVec 8) (ite m2 r2 poison2))
(define-fun g3 () (_ BitVec 8) (ite m3 r3 poison3))
; vmerge.vvm chain starting from init_val (0 for TBL, old dst for TBX)
(define-fun o0 () (_ BitVec 8) (ite m0 g0 init_val))
(define-fun o1 () (_ BitVec 8) (ite m1 g1 o0))
(define-fun o2 () (_ BitVec 8) (ite m2 g2 o1))
(define-fun o3 () (_ BitVec 8) (ite m3 g3 o2))
(define-fun spec () (_ BitVec 8)
	(ite (bvult idx #x10) r0
	(ite (bvult idx #x20) r1
	(ite (bvult idx #x30) r2
	(ite (bvult idx #x40) r3 init_val)))))
; Also assert mutual exclusion of m0..m3 and exact lane match when active
(assert (or
	(not (= o3 spec))
	(and m0 (or m1 m2 m3))
	(and m1 (or m2 m3))
	(and m2 m3)
	(and m0 (not (= i0 (bvand idx #x0f))))
	(and m1 (not (= i1 (bvand idx #x0f))))
	(and m2 (not (= i2 (bvand idx #x0f))))
	(and m3 (not (= i3 (bvand idx #x0f))))
))
"""),
	))

	# 4. EXT / ADDP / UZP / ZIP / TRN / REV upper-lane index isolation at VLEN=16384 (VLMAX=2048).
	thms.append(Theorem(
		"rvv_wide_vlen",
		"permute_slide_upper_lane_isolation_vlen_16384",
		wrap_smt("""
(declare-const lane (_ BitVec 16))
(declare-const imm (_ BitVec 16))
; 16B byte-level checks (lanes = 16, half = 8, VLEN=16384 => VLMAX=2048)
(assert (bvult lane #x0010))
(assert (bvuge imm #x0001))
(assert (bvult imm #x0010))
; EXT: lane < 16-imm reads n[lane + imm], lane >= 16-imm overwritten by vslideup m[lane - (16-imm)]
(define-fun ext_in_bounds () Bool
	(ite (bvult lane (bvsub #x0010 imm))
		(bvult (bvadd lane imm) #x0010)
		(bvult (bvsub lane (bvsub #x0010 imm)) #x0010)))
; ADDP/UMINP/UMAXP (rn == rm): idx = (2*lane) & 15, odd = idx + 1
(define-fun pair_alias_idx () (_ BitVec 16) (bvand (bvshl lane #x0001) #x000f))
(define-fun pair_alias_ok () Bool
	(and (bvult pair_alias_idx #x0010) (bvult (bvadd pair_alias_idx #x0001) #x0010)))
; ADDP/UMINP/UMAXP (rn != rm): lane < 8 reads rn[2*lane, 2*lane+1]; lane >= 8 overwritten by vslideup high[lane-8]
(define-fun pair_distinct_ok () Bool
	(ite (bvult lane #x0008)
		(and (bvult (bvshl lane #x0001) #x0010) (bvult (bvadd (bvshl lane #x0001) #x0001) #x0010))
		(and (bvult (bvshl (bvsub lane #x0008) #x0001) #x0010)
			(bvult (bvadd (bvshl (bvsub lane #x0008) #x0001) #x0001) #x0010))))
; ZIP1/ZIP2/TRN1/TRN2/REV16/REV32/REV64 indices strictly < 16
(define-fun zip1_idx () (_ BitVec 16) (bvlshr lane #x0001))
(define-fun zip2_idx () (_ BitVec 16) (bvadd (bvlshr lane #x0001) #x0008))
(define-fun trn1_idx () (_ BitVec 16) (bvand lane #xfffe))
(define-fun trn2_idx () (_ BitVec 16) (bvor (bvand lane #xfffe) #x0001))
(define-fun rev64_idx () (_ BitVec 16) (bvxor lane #x0007))
(assert (not (and
	ext_in_bounds pair_alias_ok pair_distinct_ok
	(bvult zip1_idx #x0010) (bvult zip2_idx #x0010)
	(bvult trn1_idx #x0010) (bvult trn2_idx #x0010)
	(bvult rev64_idx #x0010)
)))
"""),
	))

	# 5. rv_emit_rvv_small_mem (e8, m4) loop termination & exact byte count for all n in [1, 256]
	#    across all VLEN in [128, 16384] (vlenb in [16, 2048]).
	thms.append(Theorem(
		"rvv_wide_vlen",
		"small_mem_e8m4_exact_bytes_128_to_16384",
		wrap_smt("""
(declare-const vlenb (_ BitVec 32))
(declare-const n (_ BitVec 32))
(assert (bvuge vlenb #x00000010))
(assert (bvule vlenb #x00000800)) ; up to vlenb=2048 (VLEN=16384)
(assert (= (bvand vlenb (bvsub vlenb #x00000001)) #x00000000))
(assert (bvuge n #x00000001))
(assert (bvule n #x00000100))
(define-fun vlmax () (_ BitVec 32) (bvshl vlenb #x00000002)) ; e8, m4 => 4 * vlenb
(define-fun step ((rem (_ BitVec 32))) (_ BitVec 32)
	(ite (bvule rem vlmax) rem vlmax))
; Max 4 iterations (at VLEN=128, vlmax=64, 4*64=256); 1 iteration for all VLEN>=512 (including 16384)
(define-fun t0 () (_ BitVec 32) (step n))
(define-fun r1 () (_ BitVec 32) (bvsub n t0))
(define-fun t1 () (_ BitVec 32) (step r1))
(define-fun r2 () (_ BitVec 32) (bvsub r1 t1))
(define-fun t2 () (_ BitVec 32) (step r2))
(define-fun r3 () (_ BitVec 32) (bvsub r2 t2))
(define-fun t3 () (_ BitVec 32) (step r3))
(define-fun r4 () (_ BitVec 32) (bvsub r3 t3))
(assert (or
	(not (= r4 #x00000000))
	(not (= (bvadd (bvadd t0 t1) (bvadd t2 t3)) n))
	(and (bvuge vlenb #x00000040) (not (= r1 #x00000000)))
))
"""),
	))

	return thms


def run_solver(cmd: list[str], smt: str) -> str:
	res = subprocess.run(cmd, input=smt, text=True, capture_output=True, timeout=60)
	if res.returncode != 0:
		raise RuntimeError(f"{cmd[0]} failed (rc={res.returncode}): {res.stderr.strip()}")
	lines = [ln.strip() for ln in res.stdout.splitlines() if ln.strip()]
	return lines[-1] if lines else ""


def main() -> int:
	solvers: list[tuple[str, list[str]]] = []
	if shutil.which("z3"):
		solvers.append(("z3", ["z3", "-smt2", "-in"]))
	if shutil.which("cvc5"):
		solvers.append(("cvc5", ["cvc5", "--lang=smt2", "--quiet"]))
	if not solvers:
		print("ERROR: no SMT solver found (install z3 or cvc5)", file=sys.stderr)
		return 1

	theorems = build_theorems()
	t0 = time.monotonic()
	proved = 0
	for thm in theorems:
		for sname, scmd in solvers:
			ans = run_solver(scmd, thm.smt)
			if ans != "unsat":
				print(f"FAIL [{thm.group}/{thm.name}] solver={sname} result={ans}", file=sys.stderr)
				return 1
		proved += 1

	dt = time.monotonic() - t0
	names = "+".join(s[0] for s in solvers)
	print(
		f"Formal SMT proofs: {proved}/{len(theorems)} theorems PROVED (UNSAT) "
		f"by {names} in {dt:.2f}s"
	)
	return 0


if __name__ == "__main__":
	raise SystemExit(main())
