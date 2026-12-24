#!/usr/bin/env python3
"""Object symbol closure and compiler-worker isolation checker."""

import argparse
import collections
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RULES_PATH = Path(__file__).resolve().parent / "arch-rules.json"


def load_rules():
	with RULES_PATH.open("r", encoding="utf-8") as f:
		return json.load(f)


def map_logical(rel_path, rules):
	exact = rules["legacy_exact_map"]
	if rel_path in exact:
		return exact[rel_path]
	for prefix, mod in rules["legacy_prefix_map"]:
		if rel_path.startswith(prefix):
			return mod
	raise SystemExit(f"symbols-check: unmapped source path: {rel_path}")


def main():
	parser = argparse.ArgumentParser(description="Verify worker object closure and symbol boundaries")
	parser.add_argument("--build-dir", required=True, help="Build directory containing src/**/*.o")
	parser.add_argument("--label", required=True, choices=("host", "rv64", "aarch64"))
	parser.add_argument("--nm", default="nm", help="nm binary to inspect objects")
	parser.add_argument("--worker-objs", nargs="*", help="Explicit worker object list when checking standalone link")
	parser.add_argument("--strict-worker", action="store_true", help="Fail if any forbidden module appears in worker closure")
	parser.add_argument("--report", type=Path, help="Optional JSON report output path")
	args = parser.parse_args()

	rules = load_rules()
	bdir = Path(args.build_dir)
	obj_root = bdir / "src"
	if not obj_root.is_dir():
		raise SystemExit(f"symbols-check({args.label}): missing {obj_root}")

	defs = {}
	undefs = collections.defaultdict(set)
	all_objs = []
	for dirpath, _, filenames in os.walk(obj_root):
		for fn in sorted(filenames):
			if not fn.endswith(".o"):
				continue
			full = Path(dirpath) / fn
			rel = full.relative_to(bdir).as_posix()
			all_objs.append(rel)
			out = subprocess.check_output([args.nm, "-P", str(full)], text=True)
			for line in out.splitlines():
				cols = line.split()
				if len(cols) < 2:
					continue
				sym, kind = cols[0], cols[1]
				if kind in ("T", "D", "B", "R", "W", "V", "C"):
					defs[sym] = rel
				elif kind == "U":
					undefs[rel].add(sym)

	root_obj = "src/cli/worker_main.o"
	if root_obj not in undefs and root_obj not in all_objs:
		raise SystemExit(f"symbols-check({args.label}): missing {root_obj}")

	visited = {root_obj}
	queue = [root_obj]
	reasons = {}
	while queue:
		cur = queue.pop(0)
		for sym in sorted(undefs.get(cur, ())):
			dst = defs.get(sym)
			if dst and dst not in visited:
				visited.add(dst)
				reasons[dst] = (cur, sym)
				queue.append(dst)

	forbidden_prefixes = tuple(rules["worker_forbidden_prefixes"])
	forbidden_hits = []
	by_mod = collections.Counter()
	for obj in sorted(visited):
		src_rel = obj[:-2] + ".c"
		mod = map_logical(src_rel, rules) if (ROOT / src_rel).is_file() else "unknown"
		by_mod[mod] += 1
		if mod.startswith(forbidden_prefixes):
			src_o, sym = reasons.get(obj, ("root", ""))
			forbidden_hits.append({"obj": obj, "module": mod, "pulled_by": src_o, "symbol": sym})

	report = {
		"label": args.label,
		"total_objs": len(all_objs),
		"worker_closure_objs": len(visited),
		"worker_modules": dict(sorted(by_mod.items())),
		"forbidden_hits": forbidden_hits,
	}
	if args.report:
		args.report.parent.mkdir(parents=True, exist_ok=True)
		args.report.write_text(json.dumps(report, indent="\t") + "\n", encoding="utf-8")

	strict = args.strict_worker or rules["ratchet"][args.label].get("strict_worker", False)
	print(
		f"symbols-check({args.label}): worker_closure={len(visited)}/{len(all_objs)} objs, "
		f"modules={len(by_mod)}, forbidden={len(forbidden_hits)}, strict={strict}"
	)
	if strict and forbidden_hits:
		print(f"ERROR: worker closure pulls {len(forbidden_hits)} forbidden object(s):", file=sys.stderr)
		for h in forbidden_hits[:20]:
			print(f"  {h['obj']} ({h['module']}) <- {h['pulled_by']} [{h['symbol']}]", file=sys.stderr)
		sys.exit(1)


if __name__ == "__main__":
	main()
