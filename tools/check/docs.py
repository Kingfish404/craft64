"""Resolve manual links, verify inventories and execute the published shell blocks."""
import csv
import hashlib
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
from urllib.parse import unquote, urlsplit

ROOT = Path(__file__).resolve().parents[2]
MANUAL = [ROOT / "README.md", *sorted((ROOT / "docs").rglob("*.md"))]
FENCE = re.compile(r"^(?P<fence>`{3,}|~{3,})(?P<lang>[^\n]*)\n(?P<body>.*?)^(?P=fence)\s*$", re.M | re.S)
INLINE = re.compile(r"!?\[[^\]\n]*\]\(\s*(?:<([^>]+)>|([^\s)]+))(?:\s+[\"'][^\"']*[\"'])?\s*\)")
DEFINITION = re.compile(r"^\s{0,3}\[([^\]]+)\]:\s*(?:<([^>]+)>|(\S+))", re.M)
REFERENCE = re.compile(r"\[([^\]\n]+)\]\[([^\]\n]*)\]")
CODE = re.compile(r"(`+)([^\n]*?)\1")
SHELL = {"sh", "bash", "shell", "console"}
BLOCK = re.compile(r"<!-- run: (host|rv64|kit) -->\s*$")


def prose(data):
    return FENCE.sub("", data)


def anchors(path):
    heads = set(re.findall(r'\b(?:name|id)="([^"]+)"', path.read_text()))
    for title in re.findall(r"^#{1,6}\s+(.+?)\s*#*\s*$", prose(path.read_text()), re.M):
        slug = re.sub(r"[^\w\- ]", "", title.lower()).replace(" ", "-")
        value, n = slug, 0
        while value in heads:
            n += 1
            value = f"{slug}-{n}"
        heads.add(value)
    return heads


def check_link(source, url):
    parsed = urlsplit(url)
    if parsed.scheme in ("http", "https", "mailto"):
        return
    path = (source.parent / unquote(parsed.path)).resolve() if parsed.path else source
    if parsed.scheme or not path.is_relative_to(ROOT) or not path.exists():
        raise ValueError(f"{source.relative_to(ROOT)}: broken link {url}")
    if parsed.fragment and path.suffix == ".md" and unquote(parsed.fragment) not in anchors(path):
        raise ValueError(f"{source.relative_to(ROOT)}: missing heading in {url}")


def wrapper(path, args):
    path.write_text('#!/bin/sh\nexec ' + shlex.join(map(str, args)) + ' "$@"\n')
    path.chmod(0o755)


def run_examples(blocks, temp, kit):
    host = Path(os.environ["HOST_CLI"])
    runner = shlex.split(os.environ["RV64_RUN"])
    env = {**os.environ, "CRAFT64_ARTIFACT_CACHE": "off", "TMPDIR": str(temp), "LC_ALL": "C"}
    for key in ("MAKEFLAGS", "MFLAGS", "GNUMAKEFLAGS", "CRAFT64_ARGS", "QEMU_CPU"):
        env.pop(key, None)
    for source, line, mode, body in blocks:
        prefix = temp / "bin"
        prefix.mkdir(exist_ok=True)
        cli = host if mode == "host" else Path(os.environ["RV64_CLI"])
        run = [] if mode == "host" else runner.copy()
        if mode == "kit":
            cli = kit / "bin/craft64"
            run = [runner[0], "-cpu", os.environ.get("QEMU_CPU", "sifive-u54"), "-L", str(kit / "host")]
        wrapper(prefix / "craft64", [*run, cli])
        options = {**env, "PATH": str(prefix) + os.pathsep + env["PATH"], "CRAFT64_BIN": str(prefix / "craft64")}
        # Resolve the manual's default build paths to the selected build root.
        body = body.replace("build/host/craft64", shlex.quote(str(host)))
        body = body.replace("qemu-riscv64 -L /usr/riscv64-linux-gnu -cpu sifive-u54 build/rv64/craft64",
                            shlex.join([*runner, os.environ["RV64_CLI"]]))
        body = body.replace("build/cross/aarch64-rootfs", shlex.quote(os.environ["AARCH64_ROOTFS"]))
        body = body.replace("build/cross/aarch64-linux/", shlex.quote(str(Path(env["BUILD_ROOT"]) / "cross/aarch64-linux")) + "/")
        result = subprocess.run(["bash", "-eu", "-o", "pipefail", "-c", body], capture_output=True,
                                cwd=kit if mode == "kit" else ROOT, env=options, timeout=180)
        if result.returncode:
            raise SystemExit(f"{source}:{line} ({mode}) exited {result.returncode}\n" +
                             (result.stdout + result.stderr).decode(errors="replace"))
        print(f"example {source}:{line} ({mode}) passed")


def main():
    blocks = []
    count = 0
    help_text = subprocess.check_output([os.environ["HOST_CLI"], "--help"], text=True)
    public = set(re.findall(r"^  (--[\w-]+)\s", help_text, re.M))
    cli_doc = (ROOT / "docs/cli.md").read_text()
    documented = set(re.findall(r"`(--[\w-]+)`", cli_doc))
    if documented != public:
        raise SystemExit(f"CLI manual/help option mismatch: {sorted(documented ^ public)}")
    for source in MANUAL:
        data = source.read_text()
        for block in FENCE.finditer(data):
            lang = block["lang"].strip()
            if lang in SHELL:
                marker = BLOCK.search(data[:block.start()])
                mode = marker[1] if marker else "host"
                blocks.append((source.relative_to(ROOT), data.count("\n", 0, block.start()) + 1, mode, block["body"]))
            elif re.search(r"^\s*(?:\$\s*)?(?:make\s|(?:\S*/)?craft64\s)", block["body"], re.M):
                raise ValueError(f"{source}: put command examples in a shell fence")
        body = prose(data)
        for _, snippet in CODE.findall(body):
            if re.match(r"(?:\S*/)?(?:craft64|make|qemu-riscv64|qemu-aarch64)\s", snippet) and snippet != "craft64 [OPTIONS] [--] PROGRAM [ARG ...]":
                raise ValueError(f"{source}: executable CLI examples must use a shell fence")
        body = CODE.sub("", body)
        defs = {label.casefold(): a or b for label, a, b in DEFINITION.findall(body)}
        for label, ref in REFERENCE.findall(body):
            if (ref or label).casefold() not in defs:
                raise ValueError(f"{source}: undefined reference {ref or label}")
        for url in [*(a or b for a, b in INLINE.findall(body)), *defs.values()]:
            check_link(source, url)
            count += 1
    unit = Path(os.environ["HOST_CLI"]).with_name("unit-tests")
    evidence = subprocess.check_output([unit, "--evidence"], cwd=ROOT)
    if evidence != (ROOT / "docs/testing/instructions.tsv").read_bytes():
        raise SystemExit("instruction ledger differs from the corpus/classifier output")
    with (ROOT / "docs/testing/contracts.tsv").open() as f:
        contracts = list(csv.DictReader(f, delimiter="\t"))
    dispatched = set(re.findall(r"\[\d+\] = \w+", (ROOT / "src/linux/syscall.c").read_text()))
    recorded = [row["source_anchor"] for row in contracts if row["group"] == "Linux syscall"]
    if set(recorded) != dispatched or len(recorded) != len(dispatched):
        raise SystemExit("syscall ledger differs from the dispatch table")
    for row in contracts:
        source = (ROOT / row["source"]).read_text()
        test = (ROOT / row["test"]).read_bytes()
        if (row["source_anchor"] not in source or row["test_anchor"] not in test.decode()
                or hashlib.sha256(test).hexdigest() != row["test_source_sha256"]):
            raise SystemExit(f"stale contract evidence: {row['capability']}")
    # The native examples use the same verified archive a reader would unpack.
    with tempfile.TemporaryDirectory() as scratch:
        temp = Path(scratch)
        version = subprocess.check_output([os.environ["HOST_CLI"], "--version"], text=True).split()[1]
        name = f"craft64-{version}-rv64gc"
        archive = Path(os.environ["PACKAGE_DIR"]) / (name + ".tar.gz")
        subprocess.run(["tar", "-xzf", archive, "-C", temp], check=True)
        run_examples(blocks, temp, temp / name)
    print(f"Documentation passed: {len(MANUAL)} pages, {count} links, {len(public)} options, "
          f"{len(blocks)} executed shell blocks, {len(evidence.splitlines()) - 1} instruction rows, "
          f"{len(contracts)} contract rows")


if __name__ == "__main__":
    main()
