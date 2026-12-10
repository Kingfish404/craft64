"""Execute each dynamic guest with identical inputs and compare complete observations."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import filecmp
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from workloads import cases, payload, stage_inputs, stdout_digests

parser = argparse.ArgumentParser()
for option in ("out", "rootfs", "host", "rv64", "arm-runner", "rv-runner", "rv-prefix", "gc", "vector"):
    parser.add_argument("--" + option, required=True)
opts = parser.parse_args()
out = Path(opts.out).resolve()
bin_dir = out / "bin"
tiers = ("qemu-aarch64", "interp", "rv64gc", "rva23-rvv")
frontier = {
    "qemu-aarch64": b"pthread_create=0\nclone=0\nsignal=0 delivered=10\ntimer=0 delivered=14\nfork=0\nexecve=2\nsocket=0\n",
    "craft64": b"pthread_create=38\nclone=38\nsignal=38 delivered=0\ntimer=38 delivered=0\nfork=38\nexecve=38\nsocket=38\n",
}


def verify_elfs():
    root = Path(opts.rootfs)
    for lib in ("ld-linux-aarch64.so.1", "libc.so.6", "libm.so.6", "libgcc_s.so.1",
                "libstdc++.so.6", "libpthread.so.0", "libdl.so.2"):
        src = root / "usr/aarch64-linux-gnu/lib" / lib
        alias = root / ("lib" if lib.startswith("ld-linux") else "lib/aarch64-linux-gnu") / lib
        if (src.is_symlink() or alias.is_symlink() or not src.is_file() or not alias.is_file()
                or not filecmp.cmp(src, alias, shallow=False)):
            raise ValueError(f"{lib}: expected resolved objects at both guest lookup paths")
    required = {"cpp_app": ("libstdc++.so.6", "libgcc_s.so.1"), "lua": ("libm.so.6",)}
    for exe in sorted({case[1] for case in cases} | {"libplugin.so"}):
        info = subprocess.check_output(["readelf", "-W", "-h", "-l", "-d", bin_dir / exe],
                                       text=True, env={**os.environ, "LC_ALL": "C"})
        if not re.search(r"Machine:\s+AArch64", info):
            raise ValueError(f"{exe}: expected AArch64 ELF")
        if exe == "libplugin.so":
            if not re.search(r"Type:\s+DYN", info):
                raise ValueError("expected shared plugin")
        elif ("/lib/ld-linux-aarch64.so.1" not in info or
              any(f"[{lib}]" not in info for lib in ("libc.so.6", *required.get(exe, ())))):
            raise ValueError(f"{exe}: unexpected dynamic dependencies")


def run(tier, root, name, exe, args):
    env = {"LC_ALL": "C", "PATH": os.defpath}
    if tier == "qemu-aarch64":
        prefix = [opts.arm_runner, "-L", root]
    else:
        prefix = [opts.host] if tier == "interp" else [
            opts.rv_runner, "-L", opts.rv_prefix, "-cpu", opts.gc if tier == "rv64gc" else opts.vector,
            opts.rv64]
        if tier != "interp":
            env["CRAFT64_TEST_ISA"] = "gc" if tier == "rv64gc" else "rva23"
            prefix += ["--jit-stats"]
        if name == "Frontier":
            prefix += ["--sandbox"]
        prefix += ["--engine", "interp" if tier == "interp" else "jit", "--artifact-cache", "off",
                   "--compiler-workers", "1", "--rootfs", root, "--"]
    res = subprocess.run([*prefix, bin_dir / exe, *args], cwd=root, env=env, capture_output=True,
                         stdin=subprocess.DEVNULL, timeout=240)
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
    if name == "LZ4 compress":
        if not res.stdout.startswith(bytes.fromhex("04224d18")) or len(res.stdout) >= len(payload):
            raise ValueError(f"{tier}: invalid LZ4 frame")
        (root / "payload.lz4").write_bytes(res.stdout)
    if name == "LZ4 decompress" and res.stdout != payload:
        raise ValueError(f"{tier}: LZ4 round trip differs")
    return res.stdout, err


def main():
    verify_elfs()
    digests = stdout_digests()
    if set(digests) != {name for name, _, _ in cases if name != "Frontier"}:
        raise ValueError("stdout digest inventory differs from the application suite")
    with tempfile.TemporaryDirectory(dir=out) as tmp, ThreadPoolExecutor(len(tiers)) as pool:
        roots = {}
        for tier in tiers:
            root = Path(tmp) / tier
            shutil.copytree(opts.rootfs, root)
            stage_inputs(root, bin_dir)
            roots[tier] = root
        for name, exe, args in cases:
            jobs = {tier: pool.submit(run, tier, root, name, exe, args) for tier, root in roots.items()}
            results = {tier: job.result() for tier, job in jobs.items()}
            golden, err = results[tiers[0]]
            if not golden or err:
                raise ValueError(f"{name}: unexpected reference output {err!r}")
            for tier, observation in results.items():
                expected = (frontier["qemu-aarch64" if tier == tiers[0] else "craft64"]
                            if name == "Frontier" else golden)
                if observation != (expected, b""):
                    raise ValueError(f"{name} {tier}: expected {expected[:300]!r}, got "
                                     f"{observation[0][:300]!r}, stderr={observation[1][:300]!r}")
            if name == "Frontier":
                for tier in tiers:
                    print(f"{tier}: {results[tier][0].decode().strip().replace(chr(10), ', ')}")
            else:
                digest = hashlib.sha256(golden).hexdigest()
                if digest != digests[name]:
                    raise ValueError(f"{name}: QEMU stdout SHA-256 {digest} differs from {digests[name]}")
                print(f"{name:16} {len(golden):6} bytes  sha256={digest}  "
                      "4/4 stdout, stderr and exit 0", flush=True)
    print("Application parity: 40/40 executions matched; 4/4 frontier observations as specified.")


if __name__ == "__main__":
    main()
