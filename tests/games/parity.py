"""Verify single-player game engines across AArch64 QEMU, interpreter, RV64GC JIT and RVA23+RVV JIT."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser()
for option in ("games", "rootfs", "host", "rv64", "arm-runner", "rv-runner", "rv-prefix", "gc", "vector"):
    parser.add_argument("--" + option, required=True)
opts = parser.parse_args()

games = Path(opts.games).resolve()
bin_dir = games / "aarch64"
wad = games / "freedoom1.wad"
tiers = ("qemu-aarch64", "interp", "rv64gc", "rva23-rvv")
cases = (
    ("DOOM E1M6 (15 frames)", "doom", ("15",)),
    ("DOOM indexed (48 raw)", "doom_indexed", ("48", "--dump-frames")),
    ("Vice chess (perft+d4)", "vice", ("short",)),
)


def verify_elfs():
    if not wad.is_file():
        raise ValueError(f"missing WAD asset: {wad}")
    for exe in ("doom", "doom_indexed", "vice"):
        info = subprocess.check_output(["readelf", "-W", "-h", "-l", "-d", bin_dir / exe],
                                       text=True, env={**os.environ, "LC_ALL": "C"})
        if not re.search(r"Machine:\s+AArch64", info):
            raise ValueError(f"{exe}: expected AArch64 ELF")
        if "/lib/ld-linux-aarch64.so.1" not in info or "[libc.so.6]" not in info:
            raise ValueError(f"{exe}: unexpected dynamic dependencies")


def normalize_stdout(stdout):
    lines = [line for line in stdout.splitlines(keepends=True) if not line.startswith(b"timing ")]
    return re.sub(rb"zone memory: 0x[0-9a-fA-F]+,", b"zone memory: <addr>,", b"".join(lines))


def run(tier, root, name, exe, args):
    env = {"LC_ALL": "C", "PATH": os.defpath}
    if tier == "qemu-aarch64":
        prefix = [opts.arm_runner, "-L", str(root)]
    else:
        prefix = [opts.host] if tier == "interp" else [
            opts.rv_runner, "-L", opts.rv_prefix, "-cpu", opts.gc if tier == "rv64gc" else opts.vector,
            opts.rv64]
        if tier != "interp":
            env["CRAFT64_TEST_ISA"] = "gc" if tier == "rv64gc" else "rva23"
            prefix += ["--jit-stats"]
        prefix += ["--engine", "interp" if tier == "interp" else "jit", "--artifact-cache", "off",
                   "--compiler-workers", "1", "--rootfs", str(root), "--"]
    res = subprocess.run([*prefix, str(bin_dir / exe), *args], cwd=root, env=env, capture_output=True,
                         stdin=subprocess.DEVNULL, timeout=300)
    err = res.stderr
    if res.returncode:
        raise RuntimeError(f"{name} {tier} exited {res.returncode}\n{err.decode(errors='replace')}")
    if tier in ("rv64gc", "rva23-rvv"):
        stats = re.findall(rb"^craft64: (?:jit_stats |loader_run=)[^\n]*\n", err, re.M)
        counters = dict(re.findall(rb"(\w+)=(\d+)", b"".join(stats)))
        if (int(counters[b"native_instructions"]) <= 0 or
                (int(counters[b"vector_instructions"]) > 0) != (tier == "rva23-rvv")):
            raise ValueError(f"{name}: unexpected JIT counters on {tier}")
        for line in stats:
            err = err.replace(line, b"", 1)
    if err:
        raise ValueError(f"{name} {tier}: unexpected stderr {err[:300]!r}")
    if b"\ntiming " not in res.stdout and not res.stdout.startswith(b"timing "):
        raise ValueError(f"{name} {tier}: missing timing line")
    return normalize_stdout(res.stdout)


def main():
    verify_elfs()
    with tempfile.TemporaryDirectory(dir=games) as tmp, ThreadPoolExecutor(len(tiers)) as pool:
        roots = {}
        for tier in tiers:
            root = Path(tmp) / tier
            shutil.copytree(opts.rootfs, root)
            os.link(wad, root / "freedoom1.wad")
            (root / ".savegame").mkdir(exist_ok=True)
            roots[tier] = root
        for name, exe, args in cases:
            jobs = {tier: pool.submit(run, tier, root, name, exe, args) for tier, root in roots.items()}
            results = {tier: job.result() for tier, job in jobs.items()}
            golden = results[tiers[0]]
            if not golden:
                raise ValueError(f"{name}: empty reference output")
            for tier, output in results.items():
                if output != golden:
                    raise ValueError(f"{name} {tier}: output differs from qemu-aarch64\n"
                                     f"expected:\n{golden.decode(errors='replace')}\n"
                                     f"actual:\n{output.decode(errors='replace')}")
            summary = golden.decode(errors="replace").strip().splitlines()[-1]
            digest = hashlib.sha256(golden).hexdigest()
            print(f"{name:24} sha256={digest}  4/4 pixel/output parity  ({summary})", flush=True)
    print(f"Game parity: {len(cases) * len(tiers)}/{len(cases) * len(tiers)} executions matched across qemu-aarch64, interp, rv64gc, and rva23-rvv.")


if __name__ == "__main__":
    main()
