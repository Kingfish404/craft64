#!/usr/bin/env python3
"""Run checksum-checked smoke tests or a local hardware benchmark."""
import argparse
import math
import os
from pathlib import Path
import platform
import re
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
# Each row has a throughput field and a verified, deterministic result.
PHASES = {
    "mt": (("compute_mops", "checksum"), ("atomic_mops", "total"), ("pingpong_kops", "counter")),
    "ipc": (("pipe_mbs", "checksum"), ("epoll_kops", "checksum"), ("exec_ops", "count")),
}
UNITS = {"mops": "Mop/s", "kops": "kop/s", "mbs": "MiB/s", "ops": "op/s"}


def run(label, prefix, binary, counts, suite, env, timeout):
    cmd = [*prefix, str(binary), *map(str, counts)]
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env)
    if result.returncode:
        raise ValueError(f"{label} exited {result.returncode}: {shlex.join(cmd)}\n"
                         f"{result.stdout}{result.stderr}")
    lines = result.stdout.splitlines()
    rates, verified = {}, {}
    expected = ({"threads": counts[0], "total": counts[0] * counts[2], "counter": 2 * counts[3]}
                if suite == "mt" else {"count": counts[2]})
    if len(lines) != len(PHASES[suite]):
        raise ValueError(f"{label}: unexpected output\n{result.stdout}{result.stderr}")
    for line, (rate_key, check_key) in zip(lines, PHASES[suite]):
        phase, _ = rate_key.split("_")
        fields = dict(item.split("=", 1) for item in line.split())
        elapsed = float(fields[f"{phase}_ms"])
        rate = float(fields[rate_key])
        if not all(math.isfinite(x) and x > 0 for x in (elapsed, rate)):
            raise ValueError(f"{label}: invalid timing: {line}")
        rates[rate_key] = rate
        value = fields[check_key]
        if check_key == "checksum":
            if not re.fullmatch("[0-9a-f]{16}", value):
                raise ValueError(f"{label}: invalid checksum: {line}")
        elif int(value) != expected[check_key]:
            raise ValueError(f"{label}: wrong count: {line}")
        if phase == "compute" and int(fields["threads"]) != expected["threads"]:
            raise ValueError(f"{label}: wrong thread count: {line}")
        verified[phase] = value
    return rates, verified


def compare(label, reference, actual):
    if actual != reference:
        raise ValueError(f"{label}: results differ\nnative: {reference}\nactual: {actual}")


def workloads(suite, full):
    if suite == "ipc":
        return [(8, 4000, 10) if full else (1, 200, 3)]
    work = (2000000, 200000, 5000) if full else (200000, 20000, 500)
    return [(threads, *work) for threads in ((1, 2, 4, 8) if full else (1, 2, 4))]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("suite", choices=["mt", "ipc", "all"], default="all", nargs="?")
    p.add_argument("--bench", "--rv64-native", "--k3-native", action="store_true",
                   help="run full workloads locally and print Markdown throughput and scaling")
    p.add_argument("--build-root", type=Path, default=ROOT / "build")
    p.add_argument("--rootfs", type=Path, help="guest rootfs (default: BUILD_ROOT/cross/aarch64-rootfs)")
    p.add_argument("--craft64", help="local launcher (default: installed craft64 for benchmarks)")
    p.add_argument("--rv64-run", default="qemu-riscv64 -L /usr/riscv64-linux-gnu -cpu sifive-u54")
    p.add_argument("--rv64-prefix", default="/usr/riscv64-linux-gnu", help="RV64 loader prefix for exec")
    p.add_argument("--qemu-aarch64", default="qemu-aarch64")
    p.add_argument("--timeout", type=int, default=300, help="seconds per invocation")
    args = p.parse_args()
    build = args.build_root.resolve()
    rootfs = str((args.rootfs or build / "cross/aarch64-rootfs").resolve())
    cli = args.craft64 or ("craft64" if args.bench else str(build / "host/craft64"))
    desktop = ["--desktop", "--artifact-cache", "off", "--rootfs", rootfs, "--"]
    local = [cli, *desktop]
    rv64 = [*shlex.split(args.rv64_run), str(build / "rv64/craft64"), "--engine", "jit", *desktop]
    qemu = [*shlex.split(args.qemu_aarch64), "-L", rootfs]
    rows = []
    for suite in PHASES if args.suite == "all" else (args.suite,):
        directory = build / "bench" / suite
        guest = directory / f"{suite}-aarch64"
        native = directory / f"{suite}-native"
        cross = directory / f"{suite}-rv64"
        if args.bench and platform.machine() == "riscv64" and cross.exists():
            native = cross
        base_native, base_local = {}, {}
        for counts in workloads(suite, args.bench):
            def measure(label, prefix, binary, **overrides):
                return run(label, prefix, binary, counts, suite, os.environ | overrides, args.timeout)

            ref_rate, reference = measure("native", [], native)
            local_rate, actual = measure("craft64", local, guest)
            compare("craft64", reference, actual)
            if not args.bench:
                # binfmt starts a fresh emulator on execve. It needs the same loader prefix.
                _, actual = measure("QEMU AArch64", qemu, guest, QEMU_LD_PREFIX=rootfs)
                compare("QEMU AArch64", reference, actual)
                tiers = ["native", "host craft64", "QEMU AArch64"]
                if suite == "ipc" or counts[0] <= 2:
                    _, actual = measure("RV64 JIT", rv64, guest, QEMU_LD_PREFIX=args.rv64_prefix)
                    compare("RV64 JIT", reference, actual)
                    tiers.append("RV64 JIT")
                print(f"{suite} {' '.join(map(str, counts))} passed ({', '.join(tiers)}): {reference}",
                      flush=True)
                continue

            for key, _ in PHASES[suite]:
                phase, unit = key.split("_")
                scaling = phase in ("compute", "atomic")
                if phase == "pingpong" and counts[0] != 1:
                    continue  # Always two threads, independent of the requested shard count.
                threads = counts[0] if scaling else (2 if phase == "pingpong" else "—")
                n, c = ref_rate[key], local_rate[key]
                ns = f"{n / base_native.setdefault(key, n):.2f}×" if scaling else "—"
                cs = f"{c / base_local.setdefault(key, c):.2f}×" if scaling else "—"
                rows.append(f"| {phase} | {threads} | {UNITS[unit]} | {n:.3f} | {c:.3f} | "
                            f"{100 * c / n:.2f}% | {ns} | {cs} |")
    if rows:
        print("| Phase | Threads | Unit | Native | craft64 | % of native | Native vs 1T | craft64 vs 1T |")
        print("|---|---:|---|---:|---:|---:|---:|---:|")
        print("\n".join(rows))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, subprocess.TimeoutExpired) as error:
        sys.exit(str(error))
