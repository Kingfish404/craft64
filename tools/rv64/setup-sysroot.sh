#!/usr/bin/env bash
# Build a complete Ubuntu 24.04 (noble) RV64 user-mode sysroot (build/rv64-sysroot)
# without root or Docker, using curl + dpkg-deb directly from Ubuntu ports.
# Includes all host-library and X11/EGL/GLES/Mesa/Vulkan shared libraries
# needed to exercise CRaft64 host thunks under qemu-riscv64.
set -euo pipefail
cd "$(dirname "$0")/../.."

SYSROOT=${RV64_SYSROOT:-$PWD/build/rv64-sysroot}
MIRROR=${UBUNTU_PORTS_MIRROR:-http://ports.ubuntu.com/ubuntu-ports}
SUITE=${RV64_SYSROOT_SUITE:-noble}
FORCE=0

PACKAGES=(
    libc6
    libstdc++6
    libgcc-s1
    libatomic1
    zlib1g
    libzstd1
    liblz4-1
    libbrotli1
    liblzma5
    libbz2-1.0
    libwebp7
    libxxhash0
    libssl3t64
    libpixman-1-0
    libx11-6
    libx11-xcb1
    libxcb1
    libxext6
    libxrender1
    libxfixes3
    libegl1
    libgles2
    libgl1
    libglx-mesa0
    libegl-mesa0
    libgbm1
    libdrm2
    libvulkan1
    mesa-vulkan-drivers
    libwayland-client0
    libwayland-egl1
)

usage() {
    cat <<'EOF'
Usage: tools/rv64/setup-sysroot.sh [--out DIR] [--mirror URL] [--force]

Creates a rootless Ubuntu 24.04 riscv64 sysroot for qemu-riscv64 -L via curl + dpkg-deb.
Includes glibc, libm, libz, libzstd, liblz4, libbrotli, liblzma, libbz2,
libwebp, libxxhash, libcrypto, libpixman, X11, EGL, GLESv2, Mesa, and Vulkan.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out) SYSROOT=${2:?missing --out}; shift 2 ;;
        --mirror) MIRROR=${2:?missing --mirror}; shift 2 ;;
        --force) FORCE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "setup-sysroot.sh: unknown option: $1" >&2; exit 2 ;;
    esac
done

if [[ $FORCE == 0 && -f "$SYSROOT/.craft64-sysroot-ready" ]]; then
    echo "RV64 sysroot already ready at $SYSROOT (use --force to rebuild)"
    exit 0
fi

for tool in curl dpkg-deb python3; do
    command -v "$tool" >/dev/null 2>&1 || { echo "setup-sysroot.sh: missing required tool: $tool" >&2; exit 1; }
done

stage="${SYSROOT}.tmp.$$"
work=$(mktemp -d)
cleanup() {
    rm -rf -- "$stage" "$work"
}
trap cleanup EXIT

mkdir -p "$stage/usr/lib/riscv64-linux-gnu" "$stage/usr/bin" "$stage/etc" "$work/debs"
# Ubuntu 24.04 usrmerge layout so /lib/ld-linux-riscv64-lp64d.so.1 resolves cleanly.
ln -s usr/lib "$stage/lib"
ln -s usr/bin "$stage/bin"

echo "Fetching Ubuntu $SUITE riscv64 package indices from $MIRROR..."
python3 - "$MIRROR" "$SUITE" "$work" "$stage" "${PACKAGES[@]}" <<'PY'
import concurrent.futures
import gzip
import os
import re
import subprocess
import sys
import urllib.request

mirror, suite, work, stage, *seeds = sys.argv[1:]

# Parse Packages.gz from main & universe (base + updates), preferring newer updates.
index_urls = [
    f"{mirror}/dists/{suite}/main/binary-riscv64/Packages.gz",
    f"{mirror}/dists/{suite}/universe/binary-riscv64/Packages.gz",
    f"{mirror}/dists/{suite}-updates/main/binary-riscv64/Packages.gz",
    f"{mirror}/dists/{suite}-updates/universe/binary-riscv64/Packages.gz",
]

pkgs = {}
provides = {}

def fetch(url, dest):
    subprocess.run(
        ["curl", "-fsSL", "--retry", "3", "--max-time", "60", url, "-o", dest],
        check=True,
    )

with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
    futs = []
    for i, url in enumerate(index_urls):
        dest = os.path.join(work, f"Packages-{i}.gz")
        futs.append((url, dest, ex.submit(fetch, url, dest)))
    for url, dest, fut in futs:
        fut.result()
        with gzip.open(dest, "rt", encoding="utf-8", errors="replace") as f:
            cur = {}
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

# Skip non-library meta/daemon/tooling packages pulled in transitively.
SKIP = {
    "debconf", "dpkg", "perl-base", "sensible-utils", "ucf", "adduser",
    "base-files", "base-passwd", "coreutils", "dash", "bash", "init-system-helpers",
    "systemd", "udev", "dbus", "fontconfig-config", "fonts-dejavu-core",
    "x11-common", "xkb-data", "iso-codes", "shared-mime-info", "libglib2.0-data",
    "ca-certificates", "openssl", "locales", "tzdata",
}

def dep_choices(dep_field):
    out = []
    for group in dep_field.split(","):
        group = group.strip()
        if not group:
            continue
        alts = []
        for alt in group.split("|"):
            name = alt.strip().split(" ")[0].split(":")[0]
            if name:
                alts.append(name)
        if alts:
            out.append(alts)
    return out

resolved = set()
queue = list(seeds)
while queue:
    name = queue.pop(0)
    if name in resolved or name in SKIP:
        continue
    if name not in pkgs:
        target = provides.get(name)
        if target and target not in SKIP:
            name = target
        else:
            continue
    if name in resolved:
        continue
    resolved.add(name)
    meta = pkgs[name]
    for field in ("Pre-Depends", "Depends"):
        for alts in dep_choices(meta.get(field, "")):
            # Pick the first alternative already resolved or present in pkgs.
            chosen = None
            for a in alts:
                if a in resolved:
                    chosen = a
                    break
            if not chosen:
                for a in alts:
                    if a in pkgs and a not in SKIP:
                        chosen = a
                        break
            if not chosen:
                for a in alts:
                    t = provides.get(a)
                    if t and t in pkgs and t not in SKIP:
                        chosen = t
                        break
            if chosen and chosen not in resolved:
                queue.append(chosen)

selected = sorted(resolved)
print(f"Resolved {len(selected)} riscv64 packages; downloading in parallel...")

def download_and_extract(name):
    rel = pkgs[name]["Filename"]
    url = f"{mirror}/{rel}"
    deb = os.path.join(work, "debs", os.path.basename(rel))
    fetch(url, deb)
    return deb

with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
    debs = list(ex.map(download_and_extract, selected))

print(f"Extracting {len(debs)} packages into {stage}...")
for deb in debs:
    subprocess.run(["dpkg-deb", "-x", deb, stage], check=True)

# Normalize absolute symlinks inside lib/ and usr/lib/ to relative paths so
# qemu-riscv64 -L <sysroot> resolves DT_NEEDED and dlopen() cleanly.
root = os.path.abspath(stage)
for sub in ("usr/lib", "etc/alternatives"):
    base = os.path.join(root, sub)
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
            abs_target = os.path.join(root, target.lstrip("/"))
            if os.path.lexists(abs_target):
                rel = os.path.relpath(abs_target, dirpath)
                os.unlink(full)
                os.symlink(rel, full)
PY

# Ensure classic /lib/ld-linux-riscv64-lp64d.so.1 exists inside the sysroot.
if [[ ! -e "$stage/lib/ld-linux-riscv64-lp64d.so.1" && -e "$stage/usr/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1" ]]; then
    ln -sf riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1 "$stage/usr/lib/ld-linux-riscv64-lp64d.so.1"
fi

# Generate ld.so.cache inside the sysroot when host ldconfig is unavailable by creating
# standard /etc/ld.so.conf and keeping libraries discoverable via /usr/lib/riscv64-linux-gnu.
cat > "$stage/etc/ld.so.conf" <<'EOF'
/usr/lib/riscv64-linux-gnu
/lib/riscv64-linux-gnu
/usr/lib
/lib
EOF

date -u +"%Y-%m-%dT%H:%M:%SZ" > "$stage/.craft64-sysroot-ready"
rm -rf -- "$SYSROOT"
mv "$stage" "$SYSROOT"
trap - EXIT
rm -rf -- "$work"

echo "RV64 sysroot ready at $SYSROOT ($(du -sh "$SYSROOT" | awk '{print $1}'))"
ls -1 "$SYSROOT/usr/lib/riscv64-linux-gnu"/lib{z,zstd,lz4,brotlidec,lzma,bz2,webp,xxhash,crypto,pixman-1,EGL,GLESv2,X11}.so* 2>/dev/null | head -n 30 || true
