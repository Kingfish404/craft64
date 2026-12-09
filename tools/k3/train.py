"""Train a native launcher against the offline kit or the matching build tree."""
import hashlib
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile

repo = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(repo / "tests/apps"))
sys.path.insert(0, str(repo / "tools/bench"))
from workloads import cases, stage_inputs, stdout_digests
from measure import coremark_fields

cli, inputs, apps, work = map(lambda arg: Path(arg).resolve(), sys.argv[1:])
kit = (inputs / "BUILD-INFO").is_file()
fixtures = inputs / ("fixtures" if kit else "cross/aarch64-linux")
source_root = inputs / ("rootfs" if kit else "cross/aarch64-rootfs")
env = {**os.environ, "LC_ALL": "C", "CRAFT64_ARTIFACT_CACHE": "off"}
# A supervised worker can be reaped as soon as its last ticket finishes.
# End one channel at EOF so the standalone worker flushes its own profile.
peer, channel = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
peer.close()
with channel:
    fd = channel.fileno()
    subprocess.run([cli.with_name("craft64-compiler-worker")], pass_fds=(fd,),
                   env={**env, "CRAFT64_COMPILER_FD": str(fd)}, timeout=30, check=True)
with tempfile.TemporaryDirectory(dir=work) as scratch:
    root = Path(scratch) / "rootfs"
    shutil.copytree(source_root, root)
    stage_inputs(root, apps)

    def execute(exe, args=(), options=(), cache="off", timing=False):
        cmd = [cli, "--engine", "jit", "--compiler-workers", "1", "--rootfs", root,
               "--artifact-cache", cache, *options, "--", exe, *args]
        p = subprocess.run(cmd, cwd=root, env=env, capture_output=True,
                           stdin=subprocess.DEVNULL, timeout=360)
        if p.returncode or (p.stderr and not timing):
            raise RuntimeError(f"{exe.name} exited {p.returncode}: {p.stderr.decode(errors='replace')}")
        return p.stdout, p.stderr

    core, _ = execute(inputs / "bench/coremark/aarch64/coremark.exe", "0 0 0x66 60000 7 1 2000".split())
    # Fixed training size, including on machines fast enough to finish in under ten seconds.
    fields = coremark_fields(core, pilot=True)
    if fields["iterations"] != 60000 or fields["crcs"][-1] != "0xbd59":
        raise ValueError("CoreMark training CRC")
    names = (repo / "tests/embench/workloads.txt").read_text().split()
    if len(set(names)) != 19 or len(names) != 19:
        raise ValueError("Embench inventory")
    for name in names:
        if execute(inputs / "bench/embench/aarch64/src" / name / name)[0]:
            raise ValueError(name)
    neon, _ = execute(inputs / "neon/guest-long")
    if len(neon) != 6144 or neon != (inputs / "neon/expected-long").read_bytes():
        raise ValueError("NEON result")
    hashes = stdout_digests()
    for name, binary, args in cases:
        if name == "Frontier":
            continue
        out, _ = execute(apps / binary, args)
        if hashlib.sha256(out).hexdigest() != hashes[name]:
            raise ValueError(f"{name} stdout")
        if name == "LZ4 compress":
            (root / "payload.lz4").write_bytes(out)
    games = inputs / "games"
    if (games / "aarch64/doom").is_file() and (games / "freedoom1.wad").is_file():
        os.link(games / "freedoom1.wad", root / "freedoom1.wad")
        (root / ".savegame").mkdir(exist_ok=True)
        out, _ = execute(games / "aarch64/doom", ("30",))
        if b"DOOM E1M6 frames=30 " not in out:
            raise ValueError("DOOM training output")
    if (games / "aarch64/vice").is_file():
        out, _ = execute(games / "aarch64/vice", ("short",))
        if b"perft depth=3 leaves=97862" not in out or b"bestmove f1c4" not in out:
            raise ValueError("Vice training output")
    cache = Path(scratch) / "aot"
    for pattern in (rb"aot_requests=[1-9]\d* aot_index_hits=0", rb"aot_requests=0 aot_index_hits=1"):
        out, timing = execute(fixtures / "hello-stdio", cache=cache, timing=True,
                              options=["--compiler", "process", "--jit-pretranslate", "aot", "--loader-timing"])
        if out != b"Hello, World!\n" or not re.search(pattern + rb" aot_installs=[1-9]", timing):
            raise ValueError(f"dynamic AOT: {timing!r}")
print("CoreMark, 19/19 Embench, NEON, six applications and cold/fresh process-compiler AOT passed")
