#!/usr/bin/env python3
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path


def run(cmd, cwd=None, env=None):
    p = subprocess.run(cmd, cwd=cwd, env=env, timeout=180, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.returncode, p.stdout, p.stderr


def stage_rootfs(base_rootfs: Path, weixin_dir: Path, dst: Path):
    shutil.copytree(base_rootfs, dst, symlinks=True)
    lib_dir = dst / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    z_dst = lib_dir / "libz.so.1"
    if not z_dst.exists():
        shutil.copy2(weixin_dir / "lib" / "libz.so.1", z_dst)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--weixin", required=True)
    ap.add_argument("--rootfs", required=True)
    ap.add_argument("--host", required=True)
    ap.add_argument("--rv64", required=True)
    ap.add_argument("--arm-runner", required=True)
    ap.add_argument("--rv-runner", required=True)
    ap.add_argument("--rv-prefix", required=True)
    ap.add_argument("--gc", required=True)
    ap.add_argument("--vector", required=True)
    a = ap.parse_args()

    wdir = Path(a.weixin).resolve()
    a.host = str(Path(a.host).resolve())
    a.rv64 = str(Path(a.rv64).resolve())
    appimage = wdir / "WeChatLinux_arm64.AppImage"
    appdir = wdir / "app"

    with tempfile.TemporaryDirectory(prefix="craft64-weixin-rootfs-") as td:
        rootfs = Path(td) / "rootfs"
        stage_rootfs(Path(a.rootfs), wdir, rootfs)

        def engines(binary: Path, args: list[str], guest_root: Path | None, desktop=False):
            arm_cmd = [a.arm_runner] + (["-L", str(guest_root)] if guest_root else []) + [str(binary)] + args
            c64_common = ["--artifact-cache", "off"] + (["--rootfs", str(guest_root)] if guest_root else []) + ["--", str(binary)] + args
            if desktop:
                c64_common = ["--desktop"] + c64_common
            return [
                ("qemu-aarch64", arm_cmd),
                ("interp", [a.host, "--engine", "interp"] + c64_common),
                ("rv64gc", [a.rv_runner, "-L", a.rv_prefix, "-cpu", a.gc, a.rv64, "--engine", "jit"] + c64_common),
                ("rva23-rvv", [a.rv_runner, "-L", a.rv_prefix, "-cpu", a.vector, a.rv64, "--engine", "jit"] + c64_common),
            ]

        cases = [
            ("AppImage --appimage-offset", appimage, ["--appimage-offset"], False, 0),
            ("AppImage --appimage-version", appimage, ["--appimage-version"], False, 0),
            ("AppImage --appimage-help", appimage, ["--appimage-help"], False, 0),
            ("AppImage --appimage-updateinfo", appimage, ["--appimage-updateinfo"], False, 0),
            ("AppImage --appimage-signature", appimage, ["--appimage-signature"], False, 0),
            ("WeChatAppEx_sandbox --get-api", appdir / "RadiumWMPF" / "runtime" / "WeChatAppEx_sandbox", ["--get-api"], True, 0),
            ("crashpad_handler --version", appdir / "crashpad_handler", ["--version"], True, 0),
            ("crashpad_handler --help", appdir / "crashpad_handler", ["--help"], True, 0),
            ("wechat --help (dyn-linker frontier)", appdir / "wechat", ["--help"], True, 127),
        ]

        total = 0
        for label, binary, args, needs_rootfs, expect_rc in cases:
            if not binary.exists():
                raise SystemExit(f"missing WeChat payload binary: {binary}")
            results = []
            for name, cmd in engines(binary, args, rootfs if needs_rootfs else None):
                rc, out, err = run(cmd)
                results.append((name, rc, out, err))
                total += 1
            ref_name, ref_rc, ref_out, ref_err = results[0]
            if ref_rc != expect_rc:
                raise SystemExit(f"{label}: {ref_name} exited {ref_rc}, expected {expect_rc}\nstderr={ref_err.decode(errors='replace')}")
            for name, rc, out, err in results[1:]:
                if (rc, out, err) != (ref_rc, ref_out, ref_err):
                    raise SystemExit(
                        f"{label}: {name} mismatch vs {ref_name}: rc={rc} vs {ref_rc}\n"
                        f"  out={out[:200]!r} vs {ref_out[:200]!r}\n"
                        f"  err={err[:200]!r} vs {ref_err[:200]!r}"
                    )
            digest = hashlib.sha256(ref_out + b"\x00" + ref_err).hexdigest()
            print(f"{label:36s} {len(ref_out):5d}B  sha256={digest}  4/4 stdout, stderr and exit {ref_rc}")
        member = "wechat-payload.sha256"
        reference = (wdir / "squashfs-root" / member).read_bytes()
        if not re.fullmatch(rb"[a-f0-9]{64}\n", reference):
            raise SystemExit(f"invalid reference {member}")
        expected = None
        for name, cmd in engines(appimage, ["--appimage-extract", member], None, desktop=True):
            work = Path(td) / name
            work.mkdir()
            result = run(cmd, cwd=work)
            if result[0] != 0 or (expected is not None and result != expected):
                raise SystemExit(f"desktop AppImage extraction on {name}: {result!r}")
            if (work / "squashfs-root" / member).read_bytes() != reference:
                raise SystemExit(f"{name} extracted different {member} contents")
            expected = result
            total += 1
        print(f"Desktop AppImage extraction: 4/4 matched {member}, stdout, stderr and exit 0")
        desktop_root = wdir / "desktop-rootfs"
        if (desktop_root / "packages.tsv").is_file():
            for utility in ("wxutility", "wxplayer", "wxocr"):
                for engine, cmd in engines(appdir / utility, [], desktop_root, desktop=True):
                    work = Path(td) / engine / utility
                    home, runtime = work / "home", work / "runtime"
                    home.mkdir(mode=0o700, parents=True)
                    runtime.mkdir(mode=0o700)
                    env = {**os.environ, "HOME": str(home), "XDG_RUNTIME_DIR": str(runtime)}
                    result = run(cmd, cwd=work, env=env)
                    if result != (0, b"", b""):
                        raise SystemExit(f"{utility} on {engine}: {result!r}")
                    total += 1
                print(f"{utility}: 4/4 desktop executions exited 0 with empty stdout and stderr")
        else:
            print("Desktop utilities skipped (desktop-rootfs/packages.tsv absent)")
        print(f"Weixin for Linux ARM64 parity: {total}/{total} executions matched across qemu-aarch64, interp, rv64gc, and rva23-rvv.")


if __name__ == "__main__":
    main()
