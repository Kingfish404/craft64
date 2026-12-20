#!/bin/sh
# Fast static repository hygiene gate: naming audit, corpus structure, script
# syntax, ISA tier detection, metadata/YAML validity, static doc links, and
# contract ledger freshness. Runs without compilers or QEMU.
set -eu
cd "$(dirname "$0")/../.."

skip_contracts=0
for arg in "$@"; do
	case "$arg" in
		--skip-contracts) skip_contracts=1 ;;
		-h|--help)
			printf 'Usage: %s [--skip-contracts]\n' "$0"
			exit 0
			;;
		*)
			printf 'Unknown option: %s\n' "$arg" >&2
			exit 2
			;;
	esac
done

./tools/check/names.sh
./tests/oracle/check-corpus.sh
python3 -B ./tools/check/thunks.py

# Verify RV64 ISA profile auto-detection across representative silicon tiers.
check_isa() {
	expected_profile=$1
	expected_cflags=$2
	isa_string=$3
	got_profile=$(RV64_PROFILE=auto ./tools/rv64/detect-isa.sh --profile --isa "$isa_string")
	got_cflags=$(RV64_PROFILE=auto ./tools/rv64/detect-isa.sh --cflags --isa "$isa_string")
	if [ "$got_profile" != "$expected_profile" ] || [ "$got_cflags" != "$expected_cflags" ]; then
		printf 'detect-isa mismatch for %s: got (%s, %s), want (%s, %s)\n' \
			"$isa_string" "$got_profile" "$got_cflags" "$expected_profile" "$expected_cflags" >&2
		exit 1
	fi
}

check_isa rv64gc '-march=rv64gc -mabi=lp64d' 'rv64imafdc'
check_isa rv64gc_zba_zbb '-march=rv64gc_zba_zbb -mabi=lp64d' 'rv64imafdc_zba_zbb'
check_isa rva22  '-march=rv64gc_zba_zbb_zbs -mabi=lp64d' 'rv64imafdcv_zba_zbb_zbc_zbs'
check_isa rva22  '-march=rv64gc_zba_zbb_zbs -mabi=lp64d' 'rv64imafdcbv'
check_isa rva23  '-march=rv64gc_zba_zbb_zbs_zicond -mabi=lp64d' 'rv64imafdcbv_zicond_zba_zbb_zbs'
for profile in rv64gc rv64gc_zba_zbb rva22 rva23; do
	got=$(RV64_PROFILE="$profile" ./tools/rv64/detect-isa.sh --profile)
	if [ "$got" != "$profile" ]; then
		printf 'detect-isa override mismatch for %s: got %s\n' "$profile" "$got" >&2
		exit 1
	fi
done
echo "ISA profile detection passed (rv64gc, rv64gc_zba_zbb, rva22, rva23)"

# Validate shell and Python script syntax without creating __pycache__ files.
SKIP_CONTRACTS="$skip_contracts" python3 -B - <<'PY'
import csv
import hashlib
import os
import re
import subprocess
from pathlib import Path
from urllib.parse import unquote, urlsplit

ROOT = Path(".").resolve()

# 1. Shell & Python syntax checks under tools/ and tests/.
sh_count = 0
py_count = 0
for base in (ROOT / "tools", ROOT / "tests"):
	for path in sorted(base.rglob("*")):
		if not path.is_file() or "__pycache__" in path.parts:
			continue
		rel = path.relative_to(ROOT)
		try:
			first_line = path.read_bytes().splitlines()[0].decode("ascii", errors="ignore")
		except IndexError:
			first_line = ""
		if path.suffix == ".py" or ("python" in first_line and first_line.startswith("#!")):
			compile(path.read_text(encoding="utf-8"), str(rel), "exec")
			py_count += 1
		elif path.suffix == ".sh" or (first_line.startswith("#!") and ("/sh" in first_line or " sh" in first_line or "bash" in first_line)):
			shell = "bash" if "bash" in first_line else "sh"
			res = subprocess.run([shell, "-n", str(path)], capture_output=True, text=True)
			if res.returncode != 0:
				raise SystemExit(f"shell syntax error in {rel} ({shell} -n):\n{res.stderr}")
			sh_count += 1
print(f"Script syntax passed ({sh_count} shell, {py_count} python)")

# 2. Version and CalVer parity between version.h and CITATION.cff.
version_h = (ROOT / "include/craft64/version.h").read_text(encoding="utf-8")
m_ver = re.search(r'^#define\s+C64_VERSION\s+"([^"]+)"', version_h, re.M)
if not m_ver:
	raise SystemExit("unable to parse C64_VERSION from include/craft64/version.h")
c64_version = m_ver.group(1)

m_calver = re.search(r'^#define\s+C64_CALVER\s+"([0-9]{4}\.[0-9]{2}\.[0-9]{2})"', version_h, re.M)
if not m_calver:
	raise SystemExit("unable to parse YYYY.MM.DD C64_CALVER from include/craft64/version.h")
c64_calver = m_calver.group(1)

citation = (ROOT / "CITATION.cff").read_text(encoding="utf-8")
m_cff = re.search(r'^version:\s*"?([^"\n]+)"?\s*$', citation, re.M)
if not m_cff or m_cff.group(1).strip() != c64_version:
	got = m_cff.group(1).strip() if m_cff else "<missing>"
	raise SystemExit(f"CITATION.cff version '{got}' does not match C64_VERSION '{c64_version}'")

m_date = re.search(r'^date-released:\s*"?([0-9]{4}-[0-9]{2}-[0-9]{2})"?\s*$', citation, re.M)
if not m_date or m_date.group(1).replace("-", ".") != c64_calver:
	got = m_date.group(1) if m_date else "<missing>"
	raise SystemExit(f"CITATION.cff date-released '{got}' does not match C64_CALVER '{c64_calver}'")
print(f"Metadata version parity passed (C64_VERSION == CITATION.cff == {c64_version}, C64_CALVER == {c64_calver})")

# 3. YAML validation for GitHub workflows, issue forms, and CITATION.cff.
yaml_files = [
	ROOT / "CITATION.cff",
	*sorted((ROOT / ".github/workflows").glob("*.yml")),
	*sorted((ROOT / ".github/ISSUE_TEMPLATE").glob("*.yml")),
]
try:
	import yaml  # type: ignore
except ImportError:
	yaml = None

conflict_re = re.compile(r"^(<{7}|={7}|>{7})", re.M)
for yf in yaml_files:
	text = yf.read_text(encoding="utf-8")
	rel = yf.relative_to(ROOT)
	if conflict_re.search(text):
		raise SystemExit(f"merge conflict marker in {rel}")
	for idx, line in enumerate(text.splitlines(), 1):
		if "\t" in line:
			raise SystemExit(f"tab character in YAML file {rel}:{idx}")
	if yaml is not None:
		doc = yaml.safe_load(text)
		if not isinstance(doc, dict):
			raise SystemExit(f"YAML top-level mapping expected in {rel}")
yaml_mode = "PyYAML" if yaml is not None else "basic"
print(f"YAML validation passed ({len(yaml_files)} files, mode={yaml_mode})")

# 4. Static Markdown link, fragment, and fenced-command checks.
FENCE = re.compile(r"^(?P<fence>`{3,}|~{3,})(?P<lang>[^\n]*)\n(?P<body>.*?)^(?P=fence)\s*$", re.M | re.S)
INLINE = re.compile(r"!?\[[^\]\n]*\]\(\s*(?:<([^>]+)>|([^\s)]+))(?:\s+[\"'][^\"']*[\"'])?\s*\)")
DEFINITION = re.compile(r"^\s{0,3}\[([^\]]+)\]:\s*(?:<([^>]+)>|(\S+))", re.M)
REFERENCE = re.compile(r"\[([^\]\n]+)\]\[([^\]\n]*)\]")
CODE = re.compile(r"(`+)([^\n]*?)\1")
SHELL = {"sh", "bash", "shell", "console"}
NO_RUN = re.compile(r"<!-- no-run -->\s*$")

def prose(data: str) -> str:
	return FENCE.sub("", data)

def anchors(path: Path) -> set[str]:
	text = path.read_text(encoding="utf-8")
	heads = set(re.findall(r'\b(?:name|id)="([^"]+)"', text))
	for title in re.findall(r"^#{1,6}\s+(.+?)\s*#*\s*$", prose(text), re.M):
		slug = re.sub(r"[^\w\- ]", "", title.lower()).replace(" ", "-")
		value, n = slug, 0
		while value in heads:
			n += 1
			value = f"{slug}-{n}"
		heads.add(value)
	return heads

def check_link(source: Path, url: str) -> None:
	parsed = urlsplit(url)
	if parsed.scheme in ("http", "https", "mailto"):
		return
	path = (source.parent / unquote(parsed.path)).resolve() if parsed.path else source
	if parsed.scheme or not path.is_relative_to(ROOT) or not path.exists():
		raise SystemExit(f"{source.relative_to(ROOT)}: broken link {url}")
	if parsed.fragment and path.suffix == ".md" and unquote(parsed.fragment) not in anchors(path):
		raise SystemExit(f"{source.relative_to(ROOT)}: missing heading in {url}")

manual = [ROOT / "README.md", *sorted((ROOT / "docs").rglob("*.md"))]
community = [p for p in (ROOT / "CONTRIBUTING.md", ROOT / "SECURITY.md") if p.is_file()]
link_count = 0
for source in [*manual, *community]:
	data = source.read_text(encoding="utf-8")
	in_manual = source in manual
	if in_manual:
		for block in FENCE.finditer(data):
			lang = block["lang"].strip()
			if lang not in SHELL and not NO_RUN.search(data[:block.start()]) and re.search(r"^\s*(?:\$\s*)?(?:make\s|(?:\S*/)?craft64\s)", block["body"], re.M):
				raise SystemExit(f"{source.relative_to(ROOT)}: put command examples in a shell fence")
	body = prose(data)
	if in_manual:
		for _, snippet in CODE.findall(body):
			if re.match(r"(?:\S*/)?(?:craft64|make|qemu-riscv64|qemu-aarch64)\s", snippet) and snippet != "craft64 [OPTIONS] [--] PROGRAM [ARG ...]":
				raise SystemExit(f"{source.relative_to(ROOT)}: executable CLI examples must use a shell fence")
	body = CODE.sub("", body)
	defs = {label.casefold(): a or b for label, a, b in DEFINITION.findall(body)}
	for label, ref in REFERENCE.findall(body):
		if (ref or label).casefold() not in defs:
			raise SystemExit(f"{source.relative_to(ROOT)}: undefined reference {ref or label}")
	for url in [*(a or b for a, b in INLINE.findall(body)), *defs.values()]:
		check_link(source, url)
		link_count += 1
print(f"Static documentation passed ({len(manual) + len(community)} pages, {link_count} links)")

# 5. Syscall dispatch ledger and contracts.tsv freshness.
if os.environ.get("SKIP_CONTRACTS") != "1":
	with (ROOT / "docs/testing/contracts.tsv").open(encoding="utf-8") as f:
		contracts = list(csv.DictReader(f, delimiter="\t"))
	dispatched = set(re.findall(r"\[\d+\] = \w+", (ROOT / "src/os/linux/syscall.c").read_text(encoding="utf-8")))
	recorded = [row["source_anchor"] for row in contracts if row["group"] == "Linux syscall"]
	if set(recorded) != dispatched or len(recorded) != len(dispatched):
		raise SystemExit("syscall ledger differs from src/os/linux/syscall.c dispatch table")
	for row in contracts:
		src_text = (ROOT / row["source"]).read_text(encoding="utf-8")
		test_bytes = (ROOT / row["test"]).read_bytes()
		if (row["source_anchor"] not in src_text
				or row["test_anchor"] not in test_bytes.decode("utf-8")
				or hashlib.sha256(test_bytes).hexdigest() != row["test_source_sha256"]):
			raise SystemExit(f"stale contract evidence: {row['capability']} ({row['test']})")
	print(f"Contract ledger passed ({len(contracts)} rows)")

# 6. Mandatory Tab indentation check for C/H/C++/def/S/lua code files.
code_checked = 0
for root_name in ("src", "include", "tests", "tools"):
	base = ROOT / root_name
	if not base.exists():
		continue
	for path in sorted(base.rglob("*")):
		if not path.is_file() or path.suffix not in {".c", ".h", ".cpp", ".def", ".S", ".lua"}:
			continue
		for idx, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
			if not line:
				continue
			lead = line[: len(line) - len(line.lstrip(" \t"))]
			if " " in lead:
				raise SystemExit(
					f"space indentation forbidden in {path.relative_to(ROOT)}:{idx} (use Tabs only)"
				)
		code_checked += 1
print(f"Tab indentation passed ({code_checked} code files)")
PY
