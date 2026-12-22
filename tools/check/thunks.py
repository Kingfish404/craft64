#!/usr/bin/env python3
"""Static and sysroot audit for CRaft64 host/libc/libm thunks.

Prevents silent thunk misses such as unmapped glibc __*_finite aliases,
missing -D_FORTIFY_SOURCE __*_chk variants, unmapped libmvec NEON widths,
swapped symbol-to-kind mappings, unhandled compact ABI signatures, or
enum/dispatcher drift.
"""
import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

_C_TOKEN_RE = re.compile(
	r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*.*?\*/',
	re.S,
)


def strip_c_comments(text: str) -> str:
	def repl(m: re.Match[str]) -> str:
		tok = m.group(0)
		if tok.startswith(("/", "*")):
			return "\n" * tok.count("\n")
		return tok

	return _C_TOKEN_RE.sub(repl, text)


def read_text(rel: str) -> str:
	return (ROOT / rel).read_text(encoding="utf-8")


def read_code(rel: str) -> str:
	return strip_c_comments(read_text(rel))


def parse_libmvec_def() -> list[tuple[str, str, bool]]:
	entries = []
	for m in re.finditer(
		r"C64_MV_(UNARY|BINARY)\(\s*(\w+)\s*,\s*(\w+)\s*\)",
		read_code("src/core/vm/libmvec.def"),
	):
		entries.append((m.group(2), m.group(3), m.group(1) == "BINARY"))
	return entries


def parse_layout_enums() -> tuple[list[str], list[str], list[str], list[str]]:
	txt = read_code("src/core/vm/layout.h")
	errors: list[str] = []
	m = re.search(r"typedef enum \{(.*?)\} c64_libc_kind;", txt, re.S)
	if not m:
		raise SystemExit("unable to parse c64_libc_kind from src/core/vm/layout.h")
	body = m.group(1)
	libc_kinds: list[str] = []
	libm_kinds: list[str] = []
	libmvec_kinds: list[str] = []

	mv_entries = parse_libmvec_def()
	if not mv_entries:
		errors.append("src/core/vm/libmvec.def contains no C64_MV_* entries")
	else:
		m_macro = re.search(r"#define\s+C64_MV_UNARY\([^\n]+\)\s+([^\n]+)", body)
		if not m_macro or "C64_LIBMVEC_##id##F2" not in m_macro.group(1):
			errors.append("src/core/vm/layout.h: C64_MV_UNARY macro does not emit C64_LIBMVEC_<id>F2")
		last_id = mv_entries[-1][0]
		m_last = re.search(r"C64_LIBMVEC_LAST\s*=\s*(\w+)", body)
		expected_last = f"C64_LIBMVEC_{last_id}F2"
		if not m_last or m_last.group(1) != expected_last:
			actual = m_last.group(1) if m_last else "<missing>"
			errors.append(
				f"src/core/vm/layout.h: C64_LIBMVEC_LAST={actual}, expected {expected_last}"
			)

	for line in body.splitlines():
		line = line.strip()
		if not line or line.startswith("#"):
			continue
		for tok in line.split(","):
			name = tok.split("=")[0].strip()
			if not name:
				continue
			if name in (
				"C64_LIBC_NONE",
				"C64_LIBM_FIRST",
				"C64_LIBM_LAST",
				"C64_LIBMVEC_FIRST",
				"C64_LIBMVEC_LAST",
				"C64_THUNK_HOST_BASE",
				"C64_THUNK_HOST_LEAF",
			):
				continue
			if name.startswith("C64_LIBC_"):
				libc_kinds.append(name)
			elif name.startswith("C64_LIBM_"):
				libm_kinds.append(name)
	for ident, _fn, _binary in mv_entries:
		libmvec_kinds.extend(
			[f"C64_LIBMVEC_{ident}", f"C64_LIBMVEC_{ident}F", f"C64_LIBMVEC_{ident}F2"]
		)
	return libc_kinds, libm_kinds, libmvec_kinds, errors


_LIBC_ALIAS_TO_KIND = {
	"memcmpeq": "BCMP",
	"explicit_bzero": "BZERO",
	"index": "STRCHR",
	"rindex": "STRRCHR",
	"strchrnul": "STRCHRNUL",
	"libc_malloc": "MALLOC",
	"libc_free": "FREE",
	"cfree": "FREE",
	"libc_calloc": "CALLOC",
	"libc_realloc": "REALLOC",
	"libc_reallocarray": "REALLOCARRAY",
	"_Znwm": "OP_NEW",
	"_Znam": "OP_NEW",
	"_ZnwmRKSt9nothrow_t": "OP_NEW_NOTHROW",
	"_ZnamRKSt9nothrow_t": "OP_NEW_NOTHROW",
	"_ZdlPv": "FREE",
	"_ZdlPvm": "FREE",
	"_ZdaPv": "FREE",
	"_ZdaPvm": "FREE",
	"_ZdlPvRKSt9nothrow_t": "FREE",
	"_ZdaPvRKSt9nothrow_t": "FREE",
}

_LIBM_ALIAS_TO_KIND = {
	"drem": "REMAINDER",
	"dremf": "REMAINDERF",
	"pow10": "EXP10",
	"pow10f": "EXP10F",
	"gamma_r": "LGAMMA_R",
	"gammaf_r": "LGAMMAF_R",
}


def expected_kind_for_symbol(sym: str, is_libm: bool) -> str | None:
	s = sym
	if s.startswith("__"):
		s = s[2:]
	if s.endswith("_finite"):
		s = s[:-7]
	if is_libm:
		if s in _LIBM_ALIAS_TO_KIND:
			suf = _LIBM_ALIAS_TO_KIND[s]
			return f"C64_LIBC_{suf}" if suf.startswith("LGAMMA") else f"C64_LIBM_{suf}"
		if s in ("sincos", "sincosf", "lgamma_r", "lgammaf_r"):
			return f"C64_LIBC_{s.upper()}"
		return f"C64_LIBM_{s.upper()}"
	if s.endswith("_chk"):
		return f"C64_LIBC_{s.upper()}"
	if s in _LIBC_ALIAS_TO_KIND:
		return f"C64_LIBC_{_LIBC_ALIAS_TO_KIND[s]}"
	return f"C64_LIBC_{s.upper()}"


def parse_thunk_tables() -> tuple[dict[str, str], dict[str, str], int, list[str]]:
	src = read_code("src/bridge/thunk/thunk.c")
	errors: list[str] = []
	m_cap = re.search(r"\bSYM_CAP\s*=\s*(\d+)", src)
	sym_cap = int(m_cap.group(1)) if m_cap else 512

	libc_block = src[src.index("libc_syms[]"):src.index("libm_syms[]")]
	libm_block = src[src.index("libm_syms[]"):src.index("libc_soname")]

	libc_map: dict[str, str] = {}
	for m in re.finditer(r'\{"([^"]+)",\s*(C64_LIB\w+)\}', libc_block):
		sym, kind = m.groups()
		if sym in libc_map:
			errors.append(f"duplicate libc_syms entry: {sym}")
		libc_map[sym] = kind
		exp = expected_kind_for_symbol(sym, is_libm=False)
		if exp and exp != kind:
			errors.append(f"thunk.c libc_syms['{sym}'] maps to {kind}, expected {exp}")

	libm_map: dict[str, str] = {}
	for m in re.finditer(r'\{"([^"]+)",\s*(C64_LIB\w+)\}', libm_block):
		sym, kind = m.groups()
		if sym in libm_map:
			errors.append(f"duplicate libm_syms entry: {sym}")
		libm_map[sym] = kind
		exp = expected_kind_for_symbol(sym, is_libm=True)
		if exp and exp != kind:
			errors.append(f"thunk.c libm_syms['{sym}'] maps to {kind}, expected {exp}")

	for pat, desc in (
		(r'"_ZGVnN2v_"\s*#fn,\s*C64_LIBMVEC_##id\b', "C64_MV_UNARY 128-bit double"),
		(r'"_ZGVnN4v_"\s*#fn\s*"f",\s*C64_LIBMVEC_##id##F\b', "C64_MV_UNARY 128-bit float"),
		(r'"_ZGVnN2v_"\s*#fn\s*"f",\s*C64_LIBMVEC_##id##F2\b', "C64_MV_UNARY 64-bit float"),
		(r'"_ZGVnN2vv_"\s*#fn,\s*C64_LIBMVEC_##id\b', "C64_MV_BINARY 128-bit double"),
		(r'"_ZGVnN4vv_"\s*#fn\s*"f",\s*C64_LIBMVEC_##id##F\b', "C64_MV_BINARY 128-bit float"),
		(r'"_ZGVnN2vv_"\s*#fn\s*"f",\s*C64_LIBMVEC_##id##F2\b', "C64_MV_BINARY 64-bit float"),
	):
		if not re.search(pat, libm_block):
			errors.append(f"thunk.c libm_syms missing macro emission for {desc}")

	for ident, fn, binary in parse_libmvec_def():
		arity = "vv" if binary else "v"
		for sym, kind in (
			(f"_ZGVnN2{arity}_{fn}", f"C64_LIBMVEC_{ident}"),
			(f"_ZGVnN4{arity}_{fn}f", f"C64_LIBMVEC_{ident}F"),
			(f"_ZGVnN2{arity}_{fn}f", f"C64_LIBMVEC_{ident}F2"),
		):
			if sym in libm_map:
				errors.append(f"duplicate libmvec entry: {sym}")
			libm_map[sym] = kind

	if len(libc_map) > sym_cap // 2:
		errors.append(f"libc_syms count ({len(libc_map)}) exceeds SYM_CAP/2 ({sym_cap // 2})")
	if len(libm_map) > sym_cap // 2:
		errors.append(f"libm_syms count ({len(libm_map)}) exceeds SYM_CAP/2 ({sym_cap // 2})")
	return libc_map, libm_map, sym_cap, errors


def check_parity(
	libc_kinds: list[str],
	libm_kinds: list[str],
	libmvec_kinds: list[str],
	libc_map: dict[str, str],
	libm_map: dict[str, str],
) -> list[str]:
	errors: list[str] = []
	mapped_kinds = set(libc_map.values()) | set(libm_map.values())
	for kind in libc_kinds + libm_kinds + libmvec_kinds:
		if kind not in mapped_kinds:
			errors.append(f"unreferenced enum kind in thunk.c: {kind}")

	dispatch_src = (
		read_code("src/bridge/thunk/thunk_libc.c")
		+ read_code("src/bridge/thunk/thunk_string.c")
		+ read_code("src/bridge/thunk/thunk_math.c")
		+ read_code("src/bridge/thunk/guest_malloc.c")
	)
	for kind in libc_kinds + libm_kinds:
		if not re.search(rf"\bcase\s+{re.escape(kind)}\s*:", dispatch_src):
			errors.append(f"missing switch case in thunk dispatchers for {kind}")

	math_src = read_code("src/bridge/thunk/thunk_math.c")
	mv_start = math_src.index("c64_thunk_dispatch_libmvec")
	mv_block = math_src[mv_start:math_src.index("c64_thunk_dispatch_sincos_time", mv_start)]
	for tok in ("C64_LIBMVEC_##id:", "C64_LIBMVEC_##id##F:", "C64_LIBMVEC_##id##F2:"):
		if mv_block.count(tok) < 2:
			errors.append(f"thunk_math.c libmvec dispatcher missing unary/binary case for {tok}")

	tbl_start = math_src.index("c64_native_libm_table")
	tbl_block = math_src[tbl_start:math_src.index("return table;", tbl_start)]
	for kind in libm_kinds:
		if f"[{kind} - C64_LIBM_FIRST]" not in tbl_block:
			errors.append(f"missing c64_native_libm_table entry for {kind}")

	emit_src = read_code("src/compile/backend/rv64/emit.c")
	wm_block = emit_src[emit_src.index("libc_thunk_writes_mem"):emit_src.index("rv_libm_thunk_prefix")]
	write_tokens = (
		"CPY",
		"MOVE",
		"SET",
		"CAT",
		"BZERO",
		"BCOPY",
		"SINCOS",
		"LGAMMA",
		"CLOCK_GET",
		"GETTIME",
	)
	for kind in libc_kinds:
		if any(tok in kind for tok in write_tokens) and not re.search(
			rf"\bcase\s+{re.escape(kind)}\s*:", wm_block
		):
			errors.append(f"writing thunk {kind} missing from libc_thunk_writes_mem() in emit.c")

	chk_3arg = {
		"C64_LIBC_STRCPY_CHK",
		"C64_LIBC_STPCPY_CHK",
		"C64_LIBC_STRCAT_CHK",
		"C64_LIBC_EXPLICIT_BZERO_CHK",
	}
	prefix_block = emit_src[emit_src.index("rv_libc_thunk_prefix"):emit_src.index("rv_lower_impl")]
	m_x3 = re.search(
		r"else if \(([^)]+)\) \{\s*rv_put\(e, rv_s\(RV_STORE, 3, R_T6, rv_core\[3\]",
		prefix_block,
		re.S,
	)
	if not m_x3:
		errors.append("unable to locate rv_core[3] spill block in emit.c")
	else:
		x3_cond = m_x3.group(1)
		for kind in libc_kinds:
			if kind.endswith("_CHK") and kind not in chk_3arg and kind not in x3_cond:
				errors.append(f"4-arg fortify thunk {kind} missing from rv_core[3] spill in emit.c")
	return errors


def check_compact_sig(sig: str) -> str | None:
	if len(sig) < 2 or sig[1] != ":":
		return "malformed compact signature"
	ret = sig[0]
	if ret not in "viulpsfd":
		return f"unsupported return code '{ret}'"
	args = sig[2:]
	if len(args) > 16:
		return f"too many arguments ({len(args)} > 16)"
	ni = nf = nd = 0
	for ch in args:
		if ch in "iublpwoc":
			ni += 1
		elif ch == "f":
			nf += 1
		elif ch == "d":
			nd += 1
		else:
			return f"unsupported argument code '{ch}'"
	if nf + nd > 8:
		return f"too many FP arguments ({nf + nd} > 8)"
	if nf == 0 and nd == 0 and ret not in ("f", "d"):
		return None
	if nd == 0 and ret == "v" and (ni, nf) in (
		(0, 1),
		(0, 2),
		(0, 4),
		(1, 1),
		(1, 2),
		(1, 3),
		(1, 4),
		(2, 1),
		(2, 2),
		(3, 1),
		(0, 8),
	):
		return None
	if nf == 0 and nd in (1, 2) and ni == 0 and ret == "v":
		return None
	if ret in ("f", "d") and nf == 0 and nd == 0 and ni <= 4:
		return None
	return f"unhandled marshaller combo (ret={ret}, ni={ni}, nf={nf}, nd={nd})"


def audit_host_descs() -> tuple[int, list[str]]:
	errors: list[str] = []
	sig_count = 0
	for path in sorted((ROOT / "src/bridge").rglob("*.c")):
		rel = path.relative_to(ROOT)
		text = strip_c_comments(path.read_text(encoding="utf-8"))
		for m in re.finditer(
			r"static\s+const\s+c64_host_sym_desc\s+(\w+)\s*\[\s*\]\s*=\s*\{(.*?)\n\s*\};",
			text,
			re.S,
		):
			tbl_name, body = m.groups()
			seen: set[str] = set()
			for entry in re.finditer(r'\{"([^"]+)",\s*(nullptr|"[^"]*"),', body):
				sym, sig_tok = entry.groups()
				if sym in seen:
					errors.append(f"{rel}: duplicate symbol '{sym}' in {tbl_name}")
				seen.add(sym)
				if sig_tok != "nullptr":
					sig = sig_tok.strip('"')
					sig_count += 1
					err = check_compact_sig(sig)
					if err:
						errors.append(f"{rel}: {tbl_name}['{sym}'] sig=\"{sig}\": {err}")
			for entry in re.finditer(r'MEDIA_SIG\(\s*"([^"]+)"\s*,\s*"([^"]*)"\s*\)', body):
				sym, sig = entry.groups()
				if sym in seen:
					errors.append(f"{rel}: duplicate symbol '{sym}' in {tbl_name}")
				seen.add(sym)
				sig_count += 1
				err = check_compact_sig(sig)
				if err:
					errors.append(f"{rel}: {tbl_name}['{sym}'] sig=\"{sig}\": {err}")
	return sig_count, errors


def _parse_readelf_sym_lines(out: str, defined_only: bool) -> list[tuple[str, str, str, str]]:
	syms: list[tuple[str, str, str, str]] = []
	pat = re.compile(
		r"\s*\d+:\s+([0-9a-f]+)\s+\S+\s+(\S+)\s+(\S+)\s+\S+(?:\s+\[[^\]]+\])?\s+(\S+)\s+(\S+)"
	)
	for line in out.splitlines():
		m = pat.match(line)
		if not m:
			continue
		val, stype, _bind, ndx, name = m.groups()
		if defined_only and (ndx == "UND" or stype not in ("FUNC", "IFUNC")):
			continue
		if not defined_only and ndx != "UND":
			continue
		syms.append((name.split("@")[0], name, stype, val))
	return syms


def readelf_dynsyms(path: Path, defined_only: bool = True) -> list[tuple[str, str, str, str]]:
	out = subprocess.check_output(["readelf", "-W", "--dyn-syms", str(path)], text=True)
	syms = _parse_readelf_sym_lines(out, defined_only)
	if not syms:
		out_dyn = subprocess.check_output(["readelf", "-W", "-D", "-s", str(path)], text=True)
		syms = _parse_readelf_sym_lines(out_dyn, defined_only)
	return syms


def audit_sysroot(
	sysroot: Path,
	libc_map: dict[str, str],
	libm_map: dict[str, str],
	require_sysroot: bool = False,
) -> tuple[int, list[str]]:
	errors: list[str] = []
	if not shutil.which("readelf"):
		if require_sysroot:
			errors.append("readelf is required when --require-sysroot is set")
		return 0, errors
	if not sysroot.is_dir():
		if require_sysroot:
			errors.append(f"sysroot directory not found: {sysroot}")
		return 0, errors
	checked_libs = 0

	libm_path = sysroot / "libm.so.6"
	if libm_path.is_file():
		checked_libs += 1
		syms = readelf_dynsyms(libm_path)
		if not syms:
			errors.append(f"{libm_path}: readelf returned 0 dynamic symbols")
		by_val: dict[str, list[str]] = {}
		for base, _full, _stype, val in syms:
			by_val.setdefault(val, []).append(base)
		for base, _full, _stype, _val in syms:
			m = re.match(r"^__(.+)_finite$", base)
			if not m:
				continue
			stem = m.group(1)
			if stem in ("gamma_r", "gammaf_r", "gammal_r", "lgammal_r") or stem.endswith(
				("l", "f128", "f64x")
			):
				continue
			if stem in libm_map and base not in libm_map:
				errors.append(f"libm.so.6: missed -ffast-math alias '{base}' for thunked '{stem}'")
		for _val, bases in by_val.items():
			mapped = [b for b in bases if b in libm_map]
			if not mapped:
				continue
			for b in bases:
				if b in libm_map or re.search(r"(f32|f64|f32x|f64x|f128)(_r)?$", b):
					continue
				if b.startswith(("f32x", "f32")):
					continue
				errors.append(f"libm.so.6: missed alias '{b}' sharing entry point with {mapped}")
	elif require_sysroot:
		errors.append(f"missing sysroot library: {libm_path}")

	libmvec_path = sysroot / "libmvec.so.1"
	if libmvec_path.is_file():
		checked_libs += 1
		mv_syms = readelf_dynsyms(libmvec_path)
		if not mv_syms:
			errors.append(f"{libmvec_path}: readelf returned 0 dynamic symbols")
		for base, _full, _stype, _val in mv_syms:
			m = re.match(r"^_ZGVnN[24]vv?_(\w+)$", base)
			if not m:
				continue
			scalar = m.group(1)
			if scalar in libm_map and base not in libm_map:
				errors.append(
					f"libmvec.so.1: missed NEON vector math symbol '{base}' for thunked '{scalar}'"
				)

	libc_path = sysroot / "libc.so.6"
	if libc_path.is_file():
		checked_libs += 1
		syms = readelf_dynsyms(libc_path)
		if not syms:
			errors.append(f"{libc_path}: readelf returned 0 dynamic symbols")
		by_val = {}
		for base, _full, _stype, val in syms:
			by_val.setdefault(val, []).append(base)
		for base, _full, _stype, _val in syms:
			m = re.match(r"^__(.+)_chk$", base)
			if m and m.group(1) in libc_map and base not in libc_map:
				errors.append(
					f"libc.so.6: missed fortify variant '{base}' for thunked '{m.group(1)}'"
				)
		for _val, bases in by_val.items():
			mapped = [b for b in bases if b in libc_map]
			if not mapped:
				continue
			for b in bases:
				if b not in libc_map:
					errors.append(f"libc.so.6: missed alias '{b}' sharing entry point with {mapped}")
	elif require_sysroot:
		errors.append(f"missing sysroot library: {libc_path}")

	return checked_libs, errors


def collect_all_host_syms() -> set[str]:
	syms: set[str] = set()
	for path in sorted((ROOT / "src/bridge").rglob("*.c")):
		text = strip_c_comments(path.read_text(encoding="utf-8"))
		for m in re.finditer(
			r"static\s+const\s+c64_host_sym_desc\s+\w+\s*\[\s*\]\s*=\s*\{(.*?)\n\s*\};",
			text,
			re.S,
		):
			body = m.group(1)
			for entry in re.finditer(r'\{\s*"([^"]+)"\s*,([^}]+)\}', body):
				sym, rest = entry.groups()
				if "C64_HOST_OBSERVER" in rest:
					continue
				syms.add(sym)
			for entry in re.finditer(r'MEDIA_(?:SIG|SYM)\(\s*"([^"]+)"', body):
				syms.add(entry.group(1))
			for entry in re.finditer(r"\bSYM\(\s*(\w+)\s*\)", body):
				syms.add(entry.group(1))

	blas_src = read_code("src/bridge/thunk/cpu_blas.c")
	m_bops = re.search(r"#define\s+BLAS_OPS\(X\)(.*?)(?:\n#define|\nstatic)", blas_src, re.S)
	if m_bops:
		for m in re.finditer(r"\bX\(\s*(\w+)\s*,", m_bops.group(1)):
			op = m.group(1)
			syms.update((f"cblas_s{op}", f"cblas_d{op}", f"s{op}_", f"d{op}_"))
	m_lops = re.search(r"#define\s+LAPACK_OPS\(X\)(.*?)(?:\n#define|\nstatic)", blas_src, re.S)
	if m_lops:
		for m in re.finditer(r"\bX\(\s*(\w+)\s*,", m_lops.group(1)):
			op = m.group(1)
			syms.update((f"s{op}_", f"d{op}_"))

	fftw_src = read_code("src/bridge/thunk/cpu_fftw.c")
	m_fops = re.search(r"#define\s+FFT_OPS\(X\)(.*?)(?:\n\n|\n#define)", fftw_src, re.S)
	if m_fops:
		body = m_fops.group(1)
		for m in re.finditer(r"\bBASIC\(\s*X\s*,\s*(\w+)\s*,", body):
			suf = m.group(1)
			for stem in (f"plan_{suf}_1d", f"plan_{suf}_2d", f"plan_{suf}_3d", f"plan_{suf}", f"execute_{suf}"):
				syms.update((f"fftw_{stem}", f"fftwf_{stem}"))
		for m in re.finditer(r"\bX\(\s*(\w+)\s*,", body):
			stem = m.group(1)
			syms.update((f"fftw_{stem}", f"fftwf_{stem}"))
	return syms


def sysroot_alias_set(sysroot: Path, mapped: set[str]) -> set[str]:
	resolved = set(mapped)
	if not sysroot.is_dir():
		return resolved
	for libname in ("libc.so.6", "libm.so.6", "libmvec.so.1"):
		p = sysroot / libname
		if not p.is_file():
			continue
		by_val: dict[str, list[str]] = {}
		for base, _full, _stype, val in readelf_dynsyms(p):
			by_val.setdefault(val, []).append(base)
		for bases in by_val.values():
			if any(b in mapped for b in bases):
				resolved.update(bases)
	return resolved


def scan_elf_imports(
	elf_path: Path,
	sysroot: Path,
	libc_map: dict[str, str],
	libm_map: dict[str, str],
	strict: bool = False,
) -> int:
	if not shutil.which("readelf"):
		raise SystemExit("readelf is required for --scan-imports")
	host_syms = collect_all_host_syms()
	all_mapped = sysroot_alias_set(sysroot, set(libc_map) | set(libm_map)) | host_syms
	imports = sorted(
		{base for base, _full, _stype, _val in readelf_dynsyms(elf_path, defined_only=False)}
	)
	hot_pat = re.compile(
		r"^(?:__)?(?:sin|cos|tan|asin|acos|atan|sinh|cosh|tanh|asinh|acosh|atanh|"
		r"exp|log|pow|sqrt|cbrt|erf|tgamma|lgamma|hypot|fmod|remainder|drem|fma|ldexp|scalb|"
		r"floor|ceil|trunc|round|rint|nearbyint|copysign|sincos|j0|j1|jn|y0|y1|yn|"
		r"mem|str|stp|wmem|wcs|bzero|explicit_bzero|bcmp|bcopy|index|rindex|"
		r"clock_get|gettimeofday|_ZGV|ZSTD_|LZ4|lzma_|BZ2_|WebP|XXH|deflate|inflate|crc32|adler32|"
		r"MD5|SHA|AES_|EVP_|RAND_|cblas_|fftw|gl[A-Z]|egl[A-Z]|vk[A-Z])"
	)
	hit = [s for s in imports if s in all_mapped]
	unmapped_hot = [s for s in imports if s not in all_mapped and hot_pat.search(s)]
	print(
		f"Import scan for {elf_path}: {len(imports)} UND symbols, "
		f"{len(hit)} thunked, {len(unmapped_hot)} hot unthunked"
	)
	if unmapped_hot:
		print("Hot unthunked imports:")
		for s in unmapped_hot:
			print(f"  - {s}")
	return 1 if strict and unmapped_hot else 0


def main() -> int:
	parser = argparse.ArgumentParser(description="Audit CRaft64 thunk tables and sysroot coverage")
	parser.add_argument(
		"--sysroot",
		type=Path,
		default=Path("/usr/aarch64-linux-gnu/lib"),
		help="AArch64 library directory to audit for missed aliases",
	)
	parser.add_argument(
		"--require-sysroot",
		action="store_true",
		help="Fail if readelf or sysroot libc/libm are missing",
	)
	parser.add_argument(
		"--scan-imports",
		type=Path,
		help="Inspect an AArch64 ELF binary for unthunked hot imports",
	)
	parser.add_argument(
		"--strict",
		action="store_true",
		help="Exit non-zero when --scan-imports finds hot unthunked imports",
	)
	args = parser.parse_args()

	libc_kinds, libm_kinds, libmvec_kinds, errors = parse_layout_enums()
	libc_map, libm_map, sym_cap, tbl_errors = parse_thunk_tables()
	errors.extend(tbl_errors)

	if args.scan_imports:
		return scan_elf_imports(args.scan_imports, args.sysroot, libc_map, libm_map, args.strict)

	errors.extend(check_parity(libc_kinds, libm_kinds, libmvec_kinds, libc_map, libm_map))
	sig_count, host_errors = audit_host_descs()
	errors.extend(host_errors)

	checked_libs, sys_errors = audit_sysroot(
		args.sysroot, libc_map, libm_map, require_sysroot=args.require_sysroot
	)
	errors.extend(sys_errors)

	if errors:
		for e in errors:
			print(f"ERROR: {e}", file=sys.stderr)
		return 1

	print(
		f"Thunk audit passed (libc={len(libc_map)}, libm={len(libm_map)}/{sym_cap // 2}, "
		f"compact_sigs={sig_count}, sysroot_libs={checked_libs}, 0 findings)"
	)
	return 0


if __name__ == "__main__":
	raise SystemExit(main())
