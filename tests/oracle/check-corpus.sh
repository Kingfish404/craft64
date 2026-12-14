#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
python3 - <<'PY'
import hashlib
import re
from collections import Counter
from pathlib import Path

rows = Path("tests/oracle/corpus.tsv").read_bytes()
layers = Counter()
names, ids = set(), set()
for index, line in enumerate(rows.decode().splitlines(), 1):
    if not line or line.startswith("#"):
        continue
    layer, name, number, words, setup, assembly, digest = line.split("\t")
    valid = (layer in {"D0", "D1", "D2"} and name and name not in names and setup and assembly
             and re.fullmatch(r"[0-9a-f]{8}(,[0-9a-f]{8})*", words)
             and (digest == "-" if layer == "D0" else re.fullmatch(r"[0-9a-f]{64}", digest)))
    if not valid:
        raise SystemExit(f"invalid corpus row {index}")
    names.add(name)
    layers[layer] += 1
    if layer == "D0" and int(number):
        ids.add(int(number))
catalogue = Path("src/isa/aarch64/decode/opcodes.def").read_text()
expected = {int(n) for n in re.findall(r"^C64_OPCODE\(\s*(\d+),", catalogue, re.M)}
if ids != expected or expected != set(range(1, 74)) or layers != {"D0": 75, "D1": 1202, "D2": 156}:
    raise SystemExit("incomplete corpus coverage")
print(f"Corpus: {dict(layers)}, {len(ids)} scalar IDs, sha256={hashlib.sha256(rows).hexdigest()}")
PY
