"""Verify every archive, then atomically publish its versioned source tree."""
import fcntl
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

out = Path(sys.argv[1]).resolve()
cache = out / "downloads"
cache.mkdir(parents=True, exist_ok=True)
with (out / ".sources.lock").open("a") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    for line in Path(__file__).with_name("sources.tsv").read_text().splitlines():
        filename, digest, url = line.split("\t")
        archive = cache / filename
        with tempfile.TemporaryDirectory(dir=out) as scratch:
            tmp = Path(scratch)
            source = archive if archive.exists() else tmp / filename
            if source != archive:
                subprocess.run(["curl", "-fsSL", "--retry", "3", url, "-o", source], check=True)
            if hashlib.sha256(source.read_bytes()).hexdigest() != digest:
                sys.exit(f"{source}: SHA-256 mismatch")
            if source != archive:
                source.replace(archive)
            name = filename.removesuffix(".tar.gz").removesuffix(".zip")
            dest = out / name
            stamp = dest / ".verified"
            if stamp.is_file() and stamp.read_text().strip() == digest:
                continue
            command = (["unzip", "-q", archive] if filename.endswith(".zip")
                       else ["tar", "xzf", archive, "--no-same-owner"])
            subprocess.run(command, cwd=tmp, check=True)
            (tmp / name / ".verified").write_text(digest + "\n")
            if dest.exists():
                dest.rename(tmp / "previous")
            (tmp / name).rename(dest)
