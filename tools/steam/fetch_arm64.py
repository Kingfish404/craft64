#!/usr/bin/env python3
"""Fetch and verify Valve's public-beta native ARM64 Linux Steam client into build/steam."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import sys
import urllib.request
import zipfile

BASE_URL = "https://client-update.steamstatic.com"
MANIFEST_NAME = "steam_client_publicbeta_linuxarm64"


def parse_manifest(text: str) -> list[tuple[str, str, str]]:
    entries: list[tuple[str, str, str]] = []
    block_re = re.compile(r'"([^"]+)"\s*\{([^{}]*)\}', re.S)
    kv_re = re.compile(r'"([^"]+)"\s+"([^"]+)"')
    for name, body in block_re.findall(text):
        kv = dict(kv_re.findall(body))
        if "file" in kv and "sha2" in kv:
            entries.append((name, kv["file"], kv["sha2"]))
    return entries


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def download(url: str, dest: Path, expected_sha2: str | None = None) -> None:
    if dest.exists() and expected_sha2 and sha256_file(dest) == expected_sha2:
        return
    tmp = dest.with_suffix(dest.suffix + ".tmp")
    req = urllib.request.Request(url, headers={"User-Agent": "craft64-steam-fetch/1.0"})
    with urllib.request.urlopen(req, timeout=120) as resp, tmp.open("wb") as out:
        while True:
            buf = resp.read(1 << 20)
            if not buf:
                break
            out.write(buf)
    if expected_sha2:
        actual = sha256_file(tmp)
        if actual != expected_sha2:
            tmp.unlink(missing_ok=True)
            raise RuntimeError(f"SHA-256 mismatch for {dest.name}: {actual} != {expected_sha2}")
    tmp.replace(dest)


def extract_zip(archive: Path, target: Path) -> None:
    with zipfile.ZipFile(archive) as zf:
        for info in zf.infolist():
            rel = info.filename.replace("\\", "/")
            if not rel or rel.startswith("/") or ".." in Path(rel).parts:
                raise RuntimeError(f"Unsafe zip member: {info.filename}")
            out_path = target / rel
            mode = (info.external_attr >> 16) & 0o177777
            if (mode & 0o170000) == 0o120000:
                link_target = zf.read(info).decode("utf-8")
                out_path.parent.mkdir(parents=True, exist_ok=True)
                if out_path.is_symlink() or out_path.exists():
                    out_path.unlink()
                os.symlink(link_target, out_path)
            elif rel.endswith("/") or info.is_dir():
                out_path.mkdir(parents=True, exist_ok=True)
            else:
                out_path.parent.mkdir(parents=True, exist_ok=True)
                if out_path.is_symlink():
                    out_path.unlink()
                with zf.open(info) as src, out_path.open("wb") as dst:
                    while True:
                        chunk = src.read(1 << 20)
                        if not chunk:
                            break
                        dst.write(chunk)
                perm = mode & 0o777
                if perm:
                    os.chmod(out_path, perm)
                elif out_path.suffix == ".sh" or (
                    out_path.suffix == "" and out_path.stat().st_size >= 4
                    and out_path.open("rb").read(4) == b"\x7fELF"
                ):
                    os.chmod(out_path, 0o755)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out", type=Path, default=Path("build/steam"))
    p.add_argument("--core-only", action="store_true",
                   help="download only binaries + runtime + launcher (skip large websrc/movies)")
    args = p.parse_args()

    out = args.out.resolve()
    dl = out / "downloads"
    root = out / "client"
    pkg = root / "package"
    dl.mkdir(parents=True, exist_ok=True)
    pkg.mkdir(parents=True, exist_ok=True)

    manifest_path = pkg / MANIFEST_NAME
    print(f"Fetching {BASE_URL}/{MANIFEST_NAME} ...", flush=True)
    download(f"{BASE_URL}/{MANIFEST_NAME}", manifest_path)
    (pkg / "beta").write_text("publicbeta\n", encoding="utf-8")

    entries = parse_manifest(manifest_path.read_text(encoding="utf-8"))
    if args.core_only:
        keep = {
            "steam_linuxarm64", "bins_linuxarm64_linuxarm64", "bins_misc_linuxarm64",
            "bins_sdk_linuxarm64_linuxarm64", "bins_sdk_linuxarm64",
            "runtime_steamrtarm64_linuxarm64", "sdl3_linuxarm64_linuxarm64",
            "resource_linuxarm64_linuxarm64", "strings_en_all", "resources_all",
        }
        entries = [e for e in entries if e[0] in keep]

    print(f"Downloading and extracting {len(entries)} verified packages into {root} ...", flush=True)
    for name, filename, sha2 in entries:
        zpath = dl / filename
        print(f"  [{name}] {filename}", flush=True)
        download(f"{BASE_URL}/{filename}", zpath, sha2)
        extract_zip(zpath, root)

    print(f"Steam ARM64 client ready in {root}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
