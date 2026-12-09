#!/bin/sh
# Check repository inputs, distribution manifests and uncompressed archive members.
set -eu
cd "$(dirname "$0")/../.."
exec python3 - "$@" <<'PY'
import argparse
import io
import os
from pathlib import Path
import re
import sys
import tarfile

parser = argparse.ArgumentParser()
parser.add_argument("--archive", type=Path)
parser.add_argument("--all", action="store_true", help="include intermediate build products")
args = parser.parse_args()
project = b"craft64"
markers = [project[1:], b"88be" + b"ec1", b"9dbd" + b"9d4", b"com" + b"parator",
           b"migra" + b"tion"]
terms = re.compile(b"|".join(markers) + rb"|\b" + b"ru" + rb"st\b")
prefix = b"r" + b"64"
legacy = re.compile(prefix + rb"[_v]")
counts = [0, 0]

def check(data, name):
    elf = data.startswith(b"\x7fELF")
    data = data.lower().replace(project, b"!")
    # Standard OpenGL ES 3.0 symbol whose suffix happens to contain the legacy token.
    data = data.replace(b"glgetinteger64" + b"v", b"!")
    # The system C library and sanitizer expose directory-iteration symbols.
    # Their 64-bit suffix is part of the system ABI.
    if elf:
        for symbol in (b"readdir64" + b"_r", b"scandir64" + b"_filter", b"scandir64" + b"_compar",
                       b"__scandir64" + b"_tail"):
            data = data.replace(symbol, b"!")
    if terms.search(data) or legacy.search(data):
        raise SystemExit(f"name audit failed in {name}")

def scan(name, data):
    counts[0] += 1
    check(os.fsencode(name), name)
    if name.endswith(".deb") and data.startswith(b"!<arch>\n"):
        pos = 8
        while pos + 60 <= len(data):
            header = data[pos:pos + 60]
            member = header[:16].decode("ascii", errors="replace").strip().rstrip("/")
            size = int(header[48:58].decode("ascii").strip())
            pos += 60
            payload = data[pos:pos + size]
            pos += size + (size & 1)
            counts[1] += 1
            scan(f"{name}/{member}", payload)
    elif name.endswith((".tar.gz", ".tgz", ".tar", ".tar.xz")):
        with tarfile.open(fileobj=io.BytesIO(data)) as archive:
            for member in archive:
                entry = f"{name}/{member.name}"
                check(os.fsencode(member.name), entry)
                if member.isfile():
                    counts[1] += 1
                    scan(entry, archive.extractfile(member).read())
                elif member.linkname:
                    check(os.fsencode(member.linkname), entry)
    else:
        check(data, name)

def walk(root, exclude, publishing=False):
    for directory, dirs, files in os.walk(root):
        dirs[:] = sorted(d for d in dirs if Path(directory, d).absolute() not in exclude
                         and not d.endswith(".agent")
                         and not (publishing and Path(directory) == root and d.startswith(".stage.")))
        for dirname in dirs:
            path = Path(directory, dirname)
            check(os.fsencode(path), str(path))
            if path.is_symlink():
                check(os.fsencode(os.readlink(path)), str(path))
        for filename in sorted(files):
            path = Path(directory, filename)
            data = os.fsencode(os.readlink(path)) if path.is_symlink() else path.read_bytes()
            scan(str(path), data)

if args.archive:
    scan(str(args.archive), args.archive.read_bytes())
else:
    build = Path(os.environ.get("BUILD_ROOT", "build"))
    walk(Path("."), {p.absolute() for p in (Path(".git"), Path("build"), build)})
    target = build if args.all else Path(os.environ.get("PACKAGE_DIR", build / "package"))
    if target.is_dir():
        walk(target, set(), publishing=not args.all)
print(f"Name audit passed ({counts[0]} files including {counts[1]} archive members, 0 findings)")
PY
