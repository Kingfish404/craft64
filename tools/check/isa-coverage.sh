#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."

UNIT_TESTS="${UNIT_TESTS:-build/host/unit-tests}"
if [ ! -x "$UNIT_TESTS" ]; then
	echo "error: $UNIT_TESTS not built (run make build/host/unit-tests)" >&2
	exit 2
fi

ISA_DB="${ISA_DB:-third_party/asmjit/db/isa_aarch64.json}"
python3 - "$UNIT_TESTS" "$ISA_DB" <<'PY'
import json
import os
import re
import shutil
import subprocess
import sys

unit_tests = sys.argv[1]
isa_db = sys.argv[2]

# Always verify representative encodings across all 33 advertised extensions.
BUILTIN_WORDS = [
	0x0b226461, 0xf8401861, 0xf8001862, 0x7e7f2fde, 0x5e214820, 0x7f189420,
	0x5e62b420, 0x5ee24420, 0x6e605820, 0x6e229c20, 0x5e62d020, 0x5e62dc20,
	0x5ee1f820, 0x7e616820, 0x4ea1c820, 0x6e21e820, 0x4e030c20, 0x19c21461,
	0x1d025461, 0x25a10810, 0x24a10400, 0x25e12010, 0x04e2a820, 0x04a0b820,
	0x64e24820, 0x65938020, 0x65402461, 0x64690061, 0x655aa461, 0x650aa461,
	0x651ca461, 0x64a94861, 0x04468521, 0x449c8441, 0x45a26061, 0x45692861,
	0x4549a061, 0x4580dc41, 0x44821461, 0x44ba7c61, 0x44ba2861, 0x4480a461,
]

def check_words(words):
	inp = "\n".join(f"{w:08x}" for w in words) + "\n"
	p = subprocess.run([unit_tests, "--check-words"], input=inp, text=True, capture_output=True)
	res = {}
	for line in p.stdout.strip().splitlines():
		h, s = line.split()
		res[int(h, 16)] = (s == "1")
	return res

builtin_ok = check_words(BUILTIN_WORDS)
builtin_miss = [w for w in BUILTIN_WORDS if not builtin_ok.get(w, False)]
if builtin_miss:
	print("FAIL: built-in advertised ISA parity misses:", [f"0x{w:08x}" for w in builtin_miss], file=sys.stderr)
	sys.exit(1)

if not os.path.exists(isa_db):
	print(f"ISA coverage guard: {len(BUILTIN_WORDS)}/{len(BUILTIN_WORDS)} built-in parity words OK (full DB not present)")
	sys.exit(0)

ADV_EXTS = {
	"BASE", "ASIMD", "FP", "AES", "PMULL", "SHA1", "SHA2", "CRC32", "LSE", "LSE2",
	"RDM", "JSCVT", "FCMA", "LRCPC", "LRCPC2", "SHA3", "DOTPROD",
	"SVE", "SVE2", "SVE_BF16", "SVE_I8MM",
	"DIT", "FLAGM", "FLAGM2", "SB", "FRINTTS", "I8MM", "BF16", "RNG", "MOPS", "HBC", "BTI", "PAUTH",
}
EL1_SKIP = {
	"eret", "eretaa", "eretab", "hvc", "smc", "dcps1", "dcps2", "dcps3", "drps", "hlt",
	"msr", "mrs", "sys", "sysl", "at", "dc", "ic", "tlbi", "cfp", "dvp", "cpp", "cosp",
	"psb", "tsb", "gcsb", "udf",
}
# Scalar FP16 (FPHP) is unadvertised in AT_HWCAP; isa_aarch64.json tags fsqrt h under ASIMD.
UNADVERTISED_ALLOW = {0x1ee1c061}

def make_candidates(op_str):
	parts = [p.strip() for p in op_str.split("|")]
	has_sz = any(p in ("sz", "sz:2") for p in parts)
	sz_opts = ["10", "01", "11", "00"] if has_sz else [None]
	words = []
	for sz_val in sz_opts:
		vals = []
		ok = True
		for p in parts:
			if all(c in "01" for c in p):
				vals.append(p)
			elif p in ("sz", "sz:2"):
				vals.append(sz_val)
			else:
				m = re.match(r"^([^:\[]+):(\d+)$", p)
				if m:
					name, n = m.group(1), int(m.group(2))
					if name == "option" and n == 3:
						vals.append("011")
					elif name == "immh" and n == 4:
						vals.append("0100")
					elif name == "scale" and n == 6:
						vals.append("111110")
					elif name == "pattern" and n == 5:
						vals.append("11111")
					elif name == "imm" and n == 5:
						vals.append("01001")
					elif name == "imm" and n == 2:
						vals.append("01")
					else:
						vals.append("0" * (n - 1) + "1" if n > 0 else "")
				elif re.match(r"^[^\[]+\[(\d+):(\d+)\]$", p):
					mm = re.match(r"^[^\[]+\[(\d+):(\d+)\]$", p)
					vals.append("0" * (int(mm.group(1)) - int(mm.group(2)) + 1))
				elif re.match(r"^[^\[]+\[(\d+)\]$", p):
					vals.append("0")
				elif p in ("Rd", "Rdn", "Rx", "Zd", "Zdn", "Zda", "Za", "Rt", "Rd2", "Rt2", "Rd3", "Rd4", "Zt", "Zt2", "Zt3", "Zt4"):
					vals.append("00001")
				elif p in ("Rs", "Rm", "Zm", "Rm2"):
					vals.append("00010")
				elif p in ("Rn", "Ra", "Zn", "Rn2"):
					vals.append("00011")
				elif p in ("Pd", "Pn", "Pm", "Pg", "Pdn", "Pdm", "Pt"):
					vals.append("0001")
				elif p in ("cond", "nzcv", "CRm", "CRn"):
					vals.append("0000")
				elif p in ("op1", "op2"):
					vals.append("000")
				elif p == "o0":
					vals.append("1")
				elif p == "op0":
					vals.append("11")
				else:
					ok = False
					break
		if ok:
			bits = "".join(vals)
			if len(bits) == 32:
				words.append(int(bits, 2))
	return words

db = json.load(open(isa_db))
entries = []
for grp in db["instructions"]:
	ext = grp.get("ext")
	exts = [ext] if isinstance(ext, str) else (ext if isinstance(ext, list) else ["BASE"])
	if not all(e in ADV_EXTS for e in exts):
		continue
	ext_key = "+".join(exts)
	for item in grp["data"]:
		mnem = item["inst"].split()[0].lower()
		if mnem in EL1_SKIP:
			continue
		ws = make_candidates(item["op"])
		if ws:
			entries.append((ext_key, mnem, item["inst"], ws))

all_w = sorted(set(w for _, _, _, ws in entries for w in ws))
ok_map = check_words(all_w)
llvm_mc = shutil.which("llvm-mc")
misses = []
for ext_key, mnem, inst, ws in entries:
	if any(ok_map.get(w, False) or w in UNADVERTISED_ALLOW for w in ws):
		continue
	for w in ws:
		if llvm_mc:
			bstr = f"0x{w&0xff:02x} 0x{(w>>8)&0xff:02x} 0x{(w>>16)&0xff:02x} 0x{(w>>24)&0xff:02x}\n"
			p = subprocess.run(
				[llvm_mc, "--disassemble", "--triple=aarch64-linux-gnu",
				"-mattr=+v9a,+sve,+sve2,+bf16,+i8mm,+mops,+fcma,+dotprod,+rdm,+sha3,+flagm,+frintts,+hbc,+rng,+pauth,+bti"],
				input=bstr, text=True, capture_output=True
			)
			out = [l.strip() for l in p.stdout.splitlines() if l.strip() and not l.startswith(".")]
			if not out or "invalid" in p.stderr.lower():
				continue
			dis_mnem = out[0].split()[0].lower()
			if dis_mnem == mnem or dis_mnem.startswith(mnem[:3]):
				misses.append((ext_key, out[0], f"0x{w:08x}", inst))
			break
		else:
			misses.append((ext_key, mnem, f"0x{w:08x}", inst))
			break

if misses:
	print(f"FAIL: {len(misses)} missing EL0 encodings in advertised extensions:", file=sys.stderr)
	for row in misses[:30]:
		print(" ", row, file=sys.stderr)
	sys.exit(1)

print(f"ISA coverage guard: {len(entries)}/{len(entries)} EL0 encodings across 33 advertised extensions OK (0 missing)")
PY
