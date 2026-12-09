#!/usr/bin/env bash
# Build a Noble desktop runtime for the extracted ARM64 application, without sudo.
# Usage: build_arm64_desktop.sh [output-directory]
# Requires curl, Python 3.9+, dpkg-deb, readelf and qemu-aarch64. DEB_CACHE_DIR
# overrides the shared download cache (for example on a read-only checkout).
set -euo pipefail
repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
work="$repo/build/weixin"
if (( $# > 1 )); then
    echo "usage: $0 [output-directory]" >&2
    exit 2
fi
export LC_ALL=C
umask 022
exec python3 - "${1:-$work/desktop-rootfs}" "${DEB_CACHE_DIR:-$work/debs}" "$work/app" <<'PY'
import fcntl
import gzip
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

out, cache, app = (Path(path).resolve() for path in sys.argv[1:])
archive = "https://ports.ubuntu.com/ubuntu-ports/"
# SHA256 section of Ubuntu's signed dists/noble/InRelease.
indexes = {
    "main/binary-arm64/Packages.gz": "86d8c27108110e8ebceb4b8548e2995c422cff642666b4ca0307be7358c68b21",
    "universe/binary-arm64/Packages.gz": "b8408fe3d33d80c5f9b958ae19dc20f2a19ff65b0d1522e1e86d44316f552307",
    "Contents-arm64.gz": "c0c2eef334518bb29513157aed43bf0a064d69f4482f515e1d7268403c066620",
}
programs = [app / name for name in (
    "wechat", "RadiumWMPF/runtime/WeChatAppEx", "crashpad_handler",
    "wxplayer", "wxutility", "wxocr",
)]
triplet = "aarch64-linux-gnu"
libdirs = ("lib", "usr/lib", f"lib/{triplet}", f"usr/lib/{triplet}")
# dlopen backends and their runtime data are not all named in DT_NEEDED.
desktop = """
libegl1 libegl-mesa0 libgl1 libglx-mesa0 libgl1-mesa-dri libgles2 libvulkan1
libwayland-client0 libwayland-cursor0 libwayland-egl1 libpulse0 libpulse-mainloop-glib0
libpipewire-0.3-0t64 libpipewire-0.3-modules pipewire-bin libspa-0.2-modules
libxkbcommon-x11-0 libxkbcommon0
libxcursor1 libxi6 libxrender1 libxtst6 libxss1 libx11-data xkb-data libgtk2.0-0t64
libgomp1 libcairo-gobject2 libcolord2 libepoxy0 libgtk-3-0t64
libva2 libva-drm2 libva-x11-2 libvdpau1 libibus-1.0-5 libice6 libsm6 libnm0 libopenal1 libsdl2-2.0-0 libssh2-1t64
fontconfig fontconfig-config fonts-dejavu-core fonts-dejavu-mono libasound2-data
libdrm-common libthai-data libavahi-common-data at-spi2-common libsensors-config
libc6 libc-bin gcc-14-base x11-common
""".split()


def fetch(url, dest, digest):
    def valid(path):
        h = hashlib.sha256()
        with path.open("rb") as stream:
            for block in iter(lambda: stream.read(1 << 20), b""):
                h.update(block)
        return h.hexdigest() == digest

    if dest.is_file() and valid(dest):
        return dest
    with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as tmp:
        partial = Path(tmp.name)
    try:
        subprocess.run(["curl", "-q", "-fsSL", "--retry", "3", "--connect-timeout", "20",
                        "--max-time", "300", "-o", partial, url], check=True)
        if not valid(partial):
            raise SystemExit(f"SHA256 mismatch: {url}")
        partial.replace(dest)
    finally:
        partial.unlink(missing_ok=True)
    return dest


def load_indexes():
    packages = {}
    for key in indexes:
        name = key.split("/")[0] + "-Packages.gz" if "/" in key else key
        path = fetch(archive + "dists/noble/" + key, cache / name, indexes[key])
        if "/" not in key:
            contents = path
            continue
        with gzip.open(path, "rt") as stream:
            for stanza in stream.read().split("\n\n"):
                fields = dict(re.findall(r"^(Package|Version|Filename|SHA256): (.+)$", stanza, re.M))
                if fields:
                    packages[fields["Package"]] = fields

    # Contents maps actual SONAME symlinks to packages, including t64 renames.
    # Only use providers in the two pinned Packages indexes and default libdirs.
    providers = defaultdict(list)
    prefixes = tuple((d + "/").encode() for d in libdirs)
    with gzip.open(contents, "rb") as stream:
        for line in stream:
            if not line.startswith(prefixes) or b".so" not in line:
                continue
            path, owners = line.rsplit(None, 1)
            directory, name = path.decode().rsplit("/", 1)
            if directory in libdirs:
                for entry in owners.decode().split(","):
                    pkg = entry.rsplit("/", 1)[-1]
                    if pkg in packages:
                        providers[name].append(pkg)
    return packages, providers


def needed(path):
    result = subprocess.check_output(["readelf", "-dW", path], text=True)
    return re.findall(r"\(NEEDED\).*?\[(.*?)\]", result)


def external_names():
    pending = programs.copy()
    seen, external = set(), set()
    while pending:
        path = pending.pop().resolve()
        if path in seen:
            continue
        seen.add(path)
        for name in needed(path):
            bundled = path.parent / name
            if bundled.is_file():
                pending.append(bundled)
            else:
                external.add(name)
    return external


def normalize_links(root):
    for directory, dirs, files in os.walk(root):
        for name in dirs + files:
            path = Path(directory, name)
            if path.is_symlink():
                target = os.readlink(path)
                if target.startswith("/"):
                    path.unlink()
                    path.symlink_to(os.path.relpath(root / target.lstrip("/"), path.parent))


def merge_directory(source, target):
    for entry in source.iterdir():
        dest = target / entry.name
        if not os.path.lexists(dest):
            entry.rename(dest)
        elif entry.is_dir() and dest.is_dir() and not (entry.is_symlink() or dest.is_symlink()):
            merge_directory(entry, dest)
        else:
            raise SystemExit(f"Conflicting package files: {entry} and {dest}")
    source.rmdir()


def build(root):
    packages, providers = load_indexes()

    def download(pkg):
        entry = packages[pkg]
        filename = entry["Filename"]
        return fetch(archive + filename, cache / Path(filename).name, entry["SHA256"])

    installed, scanned = set(), set()
    required = external_names()
    required.update(n for n in providers if re.fullmatch(r"lib(?:xcb.*|X11.*)\.so\.\d+", n))
    pending = set(desktop)
    while True:
        for name in sorted(required):
            if not providers[name]:
                raise SystemExit(f"No Noble main/universe provider for {name}")
            if installed.isdisjoint(providers[name]):
                pending.add(providers[name][0])
        pending -= installed
        if not pending:
            break

        batch = sorted(pending)
        print(f"Extracting {len(batch)} packages: {' '.join(batch)}", flush=True)
        with ThreadPoolExecutor(max_workers=8) as pool:
            for deb in pool.map(download, batch):
                subprocess.run(["dpkg-deb", "-x", deb, root], check=True)
        installed.update(batch)
        pending.clear()

        # Include the dependencies of every extracted DSO, including private
        # plugins. Private SONAMEs can be supplied by the same binary package.
        required = set()
        available = set()
        for base in (root / "usr/lib", root / "lib"):
            for path in base.rglob("*.so*"):
                available.add(path.name)
                if path.is_symlink() or not path.is_file():
                    continue
                stat = path.stat()
                inode = (stat.st_dev, stat.st_ino)
                if inode in scanned:
                    continue
                scanned.add(inode)
                with path.open("rb") as f:
                    if f.read(4) == b"\x7fELF":
                        required.update(needed(path))
        required = {n for n in required if n in providers or n not in available}

    # Noble uses merged /usr. Some archives still carry files under ./lib.
    for name in ("lib", "bin", "sbin"):
        old, merged = root / name, root / "usr" / name
        merged.mkdir(parents=True, exist_ok=True)
        if old.is_dir() and not old.is_symlink():
            merge_directory(old, merged)
        if not old.is_symlink():
            old.symlink_to("usr/" + name)
    normalize_links(root)

    etc = root / "etc"
    # libc-bin normally installs this default in its postinst. Keep QEMU from
    # inheriting the host's choice of NSS plugins.
    shutil.copyfile(root / "usr/share/libc-bin/nsswitch.conf", etc / "nsswitch.conf")
    conf = etc / "ld.so.conf"
    conf.write_text("".join("/" + d + "\n" for d in libdirs))
    qemu = ["qemu-aarch64", "-L", str(root), "-U", "LD_LIBRARY_PATH", "-U", "LD_PRELOAD"]
    # Guest ldconfig records guest-absolute names. -C selects a writable cache
    # without chroot; -X preserves the links shipped in the archives.
    subprocess.run(qemu + [root / "usr/sbin/ldconfig.real", "-X", "-i", "-f", conf,
                           "-C", etc / "ld.so.cache"], check=True)
    loader = root / "lib/ld-linux-aarch64.so.1"
    for program in programs:
        listing = subprocess.check_output(qemu + [loader, "--list", program], text=True)
        for lib in re.findall(r"=> (.+?) \(0x[0-9a-f]+\)$", listing, re.M):
            if lib == str(loader):
                continue
            if not (root / lib.lstrip("/")).is_file() and not (
                Path(lib).is_relative_to(app) and Path(lib).is_file()
            ):
                raise SystemExit(f"{program.name}: dependency outside sysroot or bundle: {lib}")
        print(f"Verified {program.relative_to(app)}", flush=True)
    manifest = root / "packages.tsv"
    manifest.write_text("package\tversion\tarchive\tsha256\n" + "".join(
        "\t".join(packages[p][key] for key in ("Package", "Version", "Filename", "SHA256")) + "\n"
        for p in sorted(installed)))
    # Pin filesystem times to the release date, including generated files and
    # rewritten links, so two installations produce the same archive.
    release_time = (1714057833, 1714057833)
    for path in root.rglob("*"):
        os.utime(path, release_time, follow_symlinks=False)
    return len(installed)


for program in programs:
    if not program.is_file():
        raise SystemExit(f"Missing ARM64 application input: {program}")
out.mkdir(parents=True, exist_ok=True)
cache.mkdir(parents=True, exist_ok=True)
# Build from scratch, including on retries. Leave an existing verified tree
# usable until extraction, symlink conversion and all six loader checks pass.
with tempfile.TemporaryDirectory(dir=out) as temp:
    lock = os.open(out, os.O_RDONLY)
    fcntl.flock(lock, fcntl.LOCK_EX)
    stage = Path(temp) / "root"
    stage.mkdir()
    count = build(stage)
    previous = Path(temp) / "previous"
    previous.mkdir()
    entries = sorted(stage.iterdir(), key=lambda p: (p.name == "packages.tsv", p.name))
    for entry in entries:
        dest = out / entry.name
        if dest.exists() or dest.is_symlink():
            if not (out / "packages.tsv").is_file() or cache.is_relative_to(dest):
                raise SystemExit(f"Output path already in use: {dest}")
    try:
        for entry in entries:
            dest = out / entry.name
            if dest.exists() or dest.is_symlink():
                dest.rename(previous / entry.name)
            entry.rename(dest)
    except BaseException:
        for entry in reversed(entries):
            dest = out / entry.name
            if not os.path.lexists(entry):
                dest.rename(entry)
            backup = previous / entry.name
            if os.path.lexists(backup):
                backup.rename(dest)
        raise
    print(f"{count} packages installed in {out}")
PY
