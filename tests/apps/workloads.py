"""Shared dynamic application inputs and arguments."""
from pathlib import Path
import shutil

payload = b"".join((f"station={i % 17:02d} tick={i:04d} temp={18 + i % 11}.{i % 10} "
                    f"pressure={980 + i % 43}\n").encode() for i in range(256)) + bytes(range(256)) * 4
cases = [
    ("Lua", "lua", ["workload.lua"]),
    ("LZ4 compress", "lz4", ["-q", "-T1", "-c", "payload.bin"]),
    ("LZ4 decompress", "lz4", ["-q", "-T1", "-d", "-c", "payload.lz4"]),
    *((name, "xxhsum", [flag, "payload.bin", "sample.txt"])
      for name, flag in (("XXH32", "-H0"), ("XXH64", "-H1"), ("XXH3-64", "-H3"), ("XXH3-128", "-H2"))),
    ("SQLite", "sqlite_app", []), ("C++", "cpp_app", []), ("dlopen", "dlopen_app", []),
    ("Frontier", "frontier", []),
]

def stage_inputs(root, bin_dir):
    shutil.copy2(Path(__file__).with_name("workload.lua"), root)
    shutil.copy2(bin_dir / "libplugin.so", root)
    (root / "payload.bin").write_bytes(payload)
    (root / "sample.txt").write_bytes(b"A second input for streaming hashes.\n")


def stdout_digests():
    return {name: digest for digest, name in
            (line.split(maxsplit=1) for line in Path(__file__).with_name("stdout.sha256").read_text().splitlines())}
