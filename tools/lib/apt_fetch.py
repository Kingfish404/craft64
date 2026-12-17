#!/usr/bin/env python3
"""Fetch, verify, and extract Debian/Ubuntu/Termux .deb packages via Packages.gz (stdlib only)."""

import argparse
import concurrent.futures
import gzip
import hashlib
import io
import lzma
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request


def _download(url: str, dest: str, timeout: int = 60) -> None:
	if shutil.which("curl"):
		subprocess.run(
			["curl", "-fsSL", "--retry", "3", "--max-time", str(timeout), "-A", "craft64-setup", url, "-o", dest + ".tmp"],
			check=True,
		)
		os.replace(dest + ".tmp", dest)
		return
	req = urllib.request.Request(url, headers={"User-Agent": "craft64-setup"})
	with urllib.request.urlopen(req, timeout=timeout) as resp, open(dest + ".tmp", "wb") as out:
		shutil.copyfileobj(resp, out)
	os.replace(dest + ".tmp", dest)


def _sha256(path: str) -> str:
	h = hashlib.sha256()
	with open(path, "rb") as f:
		for chunk in iter(lambda: f.read(65536), b""):
			h.update(chunk)
	return h.hexdigest()


def parse_packages_gz(path: str, pkgs: dict[str, dict[str, str]], provides: dict[str, str]) -> None:
	with gzip.open(path, "rt", encoding="utf-8", errors="replace") as f:
		cur: dict[str, str] = {}
		for line in f:
			if line == "\n":
				name = cur.get("Package")
				if name and "Filename" in cur:
					pkgs[name] = cur
					for prov in cur.get("Provides", "").split(","):
						pname = prov.strip().split(" ")[0].split(":")[0]
						if pname:
							provides.setdefault(pname, name)
				cur = {}
			elif ":" in line and not line[0].isspace():
				k, v = line.split(":", 1)
				cur[k.strip()] = v.strip()
		if cur.get("Package") and "Filename" in cur:
			pkgs[cur["Package"]] = cur


def resolve_closure(
	seeds: list[str],
	pkgs: dict[str, dict[str, str]],
	provides: dict[str, str],
	skip_exact: set[str],
	skip_prefixes: tuple[str, ...],
) -> list[str]:
	resolved: set[str] = set()
	order: list[str] = []

	def is_skipped(name: str, depth: int) -> bool:
		return name in skip_exact or (
			depth > 0 and any(name == p or name.startswith(p + "-") for p in skip_prefixes)
		)

	def visit(raw_name: str, depth: int) -> None:
		name = re.sub(r":any$", "", raw_name.strip().split(" ")[0]).split(":")[0]
		if not name or name in resolved or is_skipped(name, depth):
			return
		if name not in pkgs:
			target = provides.get(name)
			if target and target in pkgs and not is_skipped(target, depth):
				name = target
			else:
				return
		if name in resolved:
			return
		resolved.add(name)
		meta = pkgs[name]
		for field in ("Pre-Depends", "Depends"):
			for grp in meta.get(field, "").split(","):
				alts = [
					re.sub(r":any$", "", a.strip().split(" ")[0]).split(":")[0]
					for a in grp.split("|")
					if a.strip()
				]
				if not alts:
					continue
				chosen = next((a for a in alts if a in resolved), None)
				if not chosen:
					chosen = next((a for a in alts if a in pkgs and not is_skipped(a, depth + 1)), None)
				if not chosen:
					for a in alts:
						t = provides.get(a)
						if t and t in pkgs and not is_skipped(t, depth + 1):
							chosen = t
							break
				if chosen and chosen not in resolved:
					visit(chosen, depth + 1)
		order.append(name)

	for s in seeds:
		visit(s, 0)
	return order


def _extract_deb_python(deb_path: str, out_dir: str, strip_docs: bool) -> None:
	extract_kw = {"filter": "fully_trusted"} if sys.version_info >= (3, 12) else {}
	with open(deb_path, "rb") as f:
		if f.read(8) != b"!<arch>\n":
			raise RuntimeError(f"invalid deb archive: {deb_path}")
		while True:
			hdr = f.read(60)
			if len(hdr) < 60:
				break
			member = hdr[:16].decode("ascii", "replace").strip().rstrip("/")
			size = int(hdr[48:58].decode("ascii").strip())
			payload = f.read(size)
			if size & 1:
				f.read(1)
			if not member.startswith("data.tar"):
				continue
			if member.endswith(".zst"):
				tar_bytes = subprocess.check_output(["zstd", "-dc"], input=payload)
			elif member.endswith(".xz"):
				tar_bytes = lzma.decompress(payload)
			elif member.endswith(".gz"):
				tar_bytes = gzip.decompress(payload)
			else:
				tar_bytes = payload
			with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:*") as tf:
				if not strip_docs:
					tf.extractall(out_dir, **extract_kw)
				else:
					for m in tf.getmembers():
						if m.name.startswith(("./usr/share/doc/", "./usr/share/man/", "./usr/share/locale/")):
							continue
						tf.extract(m, out_dir, set_attrs=False, **extract_kw)
						target = os.path.join(out_dir, m.name)
						if m.isfile() and not os.path.islink(target):
							os.chmod(target, m.mode & 0o777)
			return
		raise RuntimeError(f"no data.tar.* member in {deb_path}")


def _normalize_symlinks(root: str, subdirs: list[str]) -> None:
	root_abs = os.path.abspath(root)
	for sub in subdirs:
		base = os.path.join(root_abs, sub)
		if not os.path.exists(base):
			continue
		for dirpath, dirnames, filenames in os.walk(base):
			for name in filenames + dirnames:
				full = os.path.join(dirpath, name)
				if not os.path.islink(full):
					continue
				target = os.readlink(full)
				if not target.startswith("/"):
					continue
				abs_target = os.path.join(root_abs, target.lstrip("/"))
				if os.path.lexists(abs_target):
					os.unlink(full)
					os.symlink(os.path.relpath(abs_target, dirpath), full)


def main() -> None:
	ap = argparse.ArgumentParser(description="Resolve, download, verify, and extract APT .deb packages.")
	ap.add_argument("--base-url", required=True, help="Repository base URL ending in /")
	ap.add_argument("--index", action="append", required=True, help="Relative Packages.gz path (repeatable)")
	ap.add_argument("--out", required=True, help="Output root directory")
	ap.add_argument("--cache-dir", required=True, help="Directory for cached index/.deb downloads")
	ap.add_argument("--extractor", choices=("dpkg", "python"), default="python")
	ap.add_argument("--strip-docs", action="store_true", help="Skip /usr/share/{doc,man,locale} (python extractor)")
	ap.add_argument("--skip", default="", help="Comma-separated exact package names to skip")
	ap.add_argument("--skip-prefix", default="", help="Comma-separated package prefixes to skip transitively")
	ap.add_argument("--normalize-symlinks", default="", help="Comma-separated subdirs for absolute->relative symlink fixup")
	ap.add_argument("--marker", default="", help="Optional marker file to write resolved package count")
	ap.add_argument("--clean-debs", action="store_true", help="Remove cached .deb files after extraction")
	ap.add_argument("--jobs", type=int, default=8)
	ap.add_argument("packages", nargs="+")
	args = ap.parse_args()

	base_url = args.base_url.rstrip("/") + "/"
	os.makedirs(args.out, exist_ok=True)
	os.makedirs(args.cache_dir, exist_ok=True)

	pkgs: dict[str, dict[str, str]] = {}
	provides: dict[str, str] = {}
	with concurrent.futures.ThreadPoolExecutor(max_workers=min(4, len(args.index))) as ex:
		futs = []
		for i, rel in enumerate(args.index):
			idx_file = os.path.join(args.cache_dir, f"Packages-{i}.gz")
			futs.append((idx_file, ex.submit(_download, base_url + rel.lstrip("/"), idx_file)))
		for idx_file, fut in futs:
			fut.result()
			parse_packages_gz(idx_file, pkgs, provides)

	skip_exact = {s for s in args.skip.split(",") if s}
	skip_prefixes = tuple(s for s in args.skip_prefix.split(",") if s)
	selected = resolve_closure(args.packages, pkgs, provides, skip_exact, skip_prefixes)
	print(f"[apt-fetch] resolved {len(selected)} packages")

	def fetch_one(name: str) -> str:
		meta = pkgs[name]
		rel = meta["Filename"]
		sha = meta.get("SHA256", "")
		deb_path = os.path.join(args.cache_dir, os.path.basename(rel))
		if not os.path.isfile(deb_path):
			_download(base_url + rel.lstrip("/"), deb_path)
		if sha and _sha256(deb_path) != sha:
			os.remove(deb_path)
			raise RuntimeError(f"SHA256 mismatch for {name}")
		return deb_path

	with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
		debs = list(ex.map(fetch_one, selected))

	for deb in debs:
		if args.extractor == "dpkg":
			subprocess.run(["dpkg-deb", "-x", deb, args.out], check=True)
		else:
			_extract_deb_python(deb, args.out, args.strip_docs)

	if args.normalize_symlinks:
		_normalize_symlinks(args.out, [s for s in args.normalize_symlinks.split(",") if s])
	if args.clean_debs:
		for deb in debs:
			if os.path.exists(deb):
				os.remove(deb)
	if args.marker:
		with open(args.marker, "w", encoding="utf-8") as mf:
			mf.write(f"{len(selected)}\n")


if __name__ == "__main__":
	main()
