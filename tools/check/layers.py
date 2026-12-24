#!/usr/bin/env python3
"""Architecture layer, SCC, and dependency ratchet checker (Include + Symbol + Merged)."""

import argparse
import collections
import json
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RULES_PATH = Path(__file__).resolve().parent / "arch-rules.json"
INC_RE = re.compile(r'^\s*#\s*include\s+"([^"]+)"')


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
	raise SystemExit(f"arch-check: unmapped source path: {rel_path}")


def physical_mod(rel_path):
	parts = rel_path.split("/")
	return parts[1] if len(parts) >= 2 and parts[0] == "src" else parts[0]


def domain_of(logical_mod):
	return logical_mod.split("/")[0]


def tarjan_sccs(nodes, adj):
	idx_box = [0]
	stack = []
	on_stack = set()
	indices = {}
	lowlink = {}
	out = []

	def strongconnect(v):
		indices[v] = lowlink[v] = idx_box[0]
		idx_box[0] += 1
		stack.append(v)
		on_stack.add(v)
		for w in sorted(adj.get(v, ())):
			if w not in indices:
				strongconnect(w)
				lowlink[v] = min(lowlink[v], lowlink[w])
			elif w in on_stack:
				lowlink[v] = min(lowlink[v], indices[w])
		if lowlink[v] == indices[v]:
			comp = []
			while True:
				w = stack.pop()
				on_stack.remove(w)
				comp.append(w)
				if w == v:
					break
			if len(comp) > 1:
				out.append(sorted(comp))

	for n in sorted(nodes):
		if n not in indices:
			strongconnect(n)
	return sorted(out, key=lambda c: (-len(c), c))


def scan_includes(rules):
	src_root = ROOT / "src"
	file_edges = []
	all_files = []
	for dirpath, _, filenames in os.walk(src_root):
		for fn in sorted(filenames):
			if not fn.endswith((".c", ".h")):
				continue
			full = Path(dirpath) / fn
			rel = full.relative_to(ROOT).as_posix()
			all_files.append(rel)
			for line in full.read_text(encoding="utf-8", errors="replace").splitlines():
				m = INC_RE.match(line)
				if not m:
					continue
				inc = m.group(1)
				if inc.startswith("craft64/"):
					continue
				cand1 = (full.parent / inc).resolve()
				cand2 = (src_root / inc).resolve()
				target = None
				if cand1.is_file() and cand1.is_relative_to(src_root):
					target = cand1.relative_to(ROOT).as_posix()
				elif cand2.is_file() and cand2.is_relative_to(src_root):
					target = cand2.relative_to(ROOT).as_posix()
				if target:
					file_edges.append((rel, target))
	return all_files, file_edges


def scan_symbols(build_dir, nm_tool):
	obj_root = Path(build_dir) / "src"
	if not obj_root.is_dir():
		return [], []
	defs = {}
	undefs = collections.defaultdict(set)
	src_files = []
	for dirpath, _, filenames in os.walk(obj_root):
		for fn in sorted(filenames):
			if not fn.endswith(".o"):
				continue
			full = Path(dirpath) / fn
			rel_obj = full.relative_to(Path(build_dir)).as_posix()
			rel_src = rel_obj[:-2] + ".c"
			if not (ROOT / rel_src).is_file():
				continue
			src_files.append(rel_src)
			out = subprocess.check_output([nm_tool, "-P", str(full)], text=True)
			for line in out.splitlines():
				cols = line.split()
				if len(cols) < 2:
					continue
				sym, kind = cols[0], cols[1]
				if kind in ("T", "D", "B", "R", "W", "V", "C"):
					defs[sym] = rel_src
				elif kind == "U":
					undefs[rel_src].add(sym)
	sym_edges = []
	for src_f, syms in undefs.items():
		for sym in sorted(syms):
			dst_f = defs.get(sym)
			if dst_f and dst_f != src_f:
				sym_edges.append((src_f, dst_f))
	return src_files, sym_edges


def build_view(files, edges, mapper):
	nodes = {mapper(f) for f in files}
	adj = collections.defaultdict(set)
	for a, b in edges:
		ma, mb = mapper(a), mapper(b)
		nodes.add(ma)
		nodes.add(mb)
		if ma != mb:
			adj[ma].add(mb)
	return nodes, adj


def check_allowed_graph(rules):
	allowed = {k: set(v) for k, v in rules["allowed_edges"].items()}
	sccs = tarjan_sccs(allowed.keys(), allowed)
	if sccs:
		raise SystemExit(f"arch-rules.json allowed_edges contains cycle: {sccs}")
	dom_adj = collections.defaultdict(set)
	for u, vs in allowed.items():
		for v in vs:
			du, dv = domain_of(u), domain_of(v)
			if du != dv:
				dom_adj[du].add(dv)
	dom_sccs = tarjan_sccs(rules["domains"], dom_adj)
	if dom_sccs:
		raise SystemExit(f"arch-rules.json domains contain cycle: {dom_sccs}")


def main():
	parser = argparse.ArgumentParser(description="CRaft64 architecture layer & SCC checker")
	parser.add_argument("--build-dir", required=True, help="Build directory containing src/**/*.o")
	parser.add_argument("--label", required=True, choices=("host", "rv64", "aarch64"))
	parser.add_argument("--nm", default="nm", help="nm binary to inspect object files")
	parser.add_argument("--report", type=Path, help="Optional JSON report output path")
	parser.add_argument("--update-ratchet", action="store_true", help="Record current violations into arch-rules.json")
	parser.add_argument("--check-physical-zero", action="store_true", help="Require 0 physical SCCs")
	args = parser.parse_args()

	rules = load_rules()
	check_allowed_graph(rules)

	inc_files, inc_edges = scan_includes(rules)
	sym_files, sym_edges = scan_symbols(args.build_dir, args.nm)
	if not sym_files:
		raise SystemExit(f"arch-check({args.label}): no object files found under {args.build_dir}/src")

	all_files = sorted(set(inc_files) | set(sym_files))
	merged_edges = list(set(inc_edges) | set(sym_edges))

	def map_l(f):
		return map_logical(f, rules)

	def map_d(f):
		return domain_of(map_logical(f, rules))

	graphs = {
		"include": inc_edges,
		"symbol": sym_edges,
		"merged": merged_edges,
	}
	report = {"label": args.label, "build_dir": args.build_dir, "graphs": {}}
	for gname, gedges in graphs.items():
		pn, pa = build_view(all_files, gedges, physical_mod)
		ln, la = build_view(all_files, gedges, map_l)
		dn, da = build_view(all_files, gedges, map_d)
		pscc = tarjan_sccs(pn, pa)
		lscc = tarjan_sccs(ln, la)
		dscc = tarjan_sccs(dn, da)
		report["graphs"][gname] = {
			"physical_sccs": pscc,
			"logical_sccs": lscc,
			"domain_sccs": dscc,
			"max_physical_scc": max((len(c) for c in pscc), default=0),
			"max_logical_scc": max((len(c) for c in lscc), default=0),
			"max_domain_scc": max((len(c) for c in dscc), default=0),
		}

	# Check private internal.h cross-module includes
	private_violations = []
	for a, b in sorted(set(inc_edges)):
		if b.endswith("/internal.h") and map_l(a) != map_l(b):
			private_violations.append(f"{a} -> {b}")

	# Check logical edge violations on merged graph
	allowed = {k: set(v) for k, v in rules["allowed_edges"].items()}
	logical_violations = set()
	for a, b in merged_edges:
		la, lb = map_l(a), map_l(b)
		if la != lb and lb not in allowed.get(la, set()):
			logical_violations.add(f"{la} -> {lb}")
	logical_violations = sorted(logical_violations)
	report["logical_violations"] = logical_violations
	report["private_header_violations"] = private_violations

	merged_stats = report["graphs"]["merged"]
	if args.update_ratchet:
		rules["ratchet"][args.label]["max_physical_scc"] = merged_stats["max_physical_scc"]
		rules["ratchet"][args.label]["max_logical_scc"] = merged_stats["max_logical_scc"]
		rules["ratchet"][args.label]["max_domain_scc"] = merged_stats["max_domain_scc"]
		rules["ratchet"][args.label]["allowed_logical_violations"] = logical_violations
		with RULES_PATH.open("w", encoding="utf-8") as f:
			json.dump(rules, f, indent="\t")
			f.write("\n")

	if args.report:
		args.report.parent.mkdir(parents=True, exist_ok=True)
		args.report.write_text(json.dumps(report, indent="\t") + "\n", encoding="utf-8")

	rat = rules["ratchet"][args.label]
	allowed_viol = set(rat["allowed_logical_violations"])
	new_viol = sorted(set(logical_violations) - allowed_viol)

	print(
		f"arch-check({args.label}): merged max SCC "
		f"physical={merged_stats['max_physical_scc']} (limit {rat['max_physical_scc']}), "
		f"logical={merged_stats['max_logical_scc']} (limit {rat['max_logical_scc']}), "
		f"domain={merged_stats['max_domain_scc']} (limit {rat['max_domain_scc']}), "
		f"logical_violations={len(logical_violations)} (baseline {len(allowed_viol)}, new {len(new_viol)}), "
		f"private_hdr_violations={len(private_violations)}"
	)

	failed = False
	if private_violations:
		print("ERROR: cross-module internal.h includes:", file=sys.stderr)
		for v in private_violations:
			print(f"  {v}", file=sys.stderr)
		failed = True
	if new_viol:
		print(f"ERROR: {len(new_viol)} NEW logical architecture violation(s):", file=sys.stderr)
		for v in new_viol:
			print(f"  {v}", file=sys.stderr)
		failed = True
	if merged_stats["max_physical_scc"] > rat["max_physical_scc"]:
		print(f"ERROR: physical SCC regressed: {merged_stats['max_physical_scc']} > {rat['max_physical_scc']}", file=sys.stderr)
		failed = True
	if merged_stats["max_logical_scc"] > rat["max_logical_scc"]:
		print(f"ERROR: logical SCC regressed: {merged_stats['max_logical_scc']} > {rat['max_logical_scc']}", file=sys.stderr)
		failed = True
	if merged_stats["max_domain_scc"] > rat["max_domain_scc"]:
		print(f"ERROR: domain SCC regressed: {merged_stats['max_domain_scc']} > {rat['max_domain_scc']}", file=sys.stderr)
		failed = True
	if args.check_physical_zero and merged_stats["max_physical_scc"] > 0:
		print(f"ERROR: expected 0 physical SCCs, got {merged_stats['physical_sccs']}", file=sys.stderr)
		failed = True

	if failed:
		sys.exit(1)


if __name__ == "__main__":
	main()
