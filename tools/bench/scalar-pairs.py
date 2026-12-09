#!/usr/bin/env python3
"""Run fresh-process, alternating scalar benchmark pairs on a single logical CPU."""

import argparse
import csv
import hashlib
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import time


def benchmark(command, guest, coremark, environment):
    start = time.perf_counter_ns()
    run = subprocess.run([*command, "--engine", "jit", "--", guest], capture_output=True,
                         env=environment, timeout=300)
    elapsed = time.perf_counter_ns() - start
    ticks = 0
    if run.returncode == 0 and coremark:
        output = run.stdout.decode()
        for field, value in [("Iterations", "50000"), ("seedcrc", "0xe9f5"),
                             ("crclist", "0xe714"), ("crcmatrix", "0x1fd7"),
                             ("crcstate", "0x8e3a"), ("crcfinal", "0xa14c")]:
            if not re.search(rf"{field}\s*:\s*{value}\s*$", output, re.MULTILINE):
                raise ValueError(f"invalid CoreMark {field}")
        ticks = int(re.search(r"Total ticks\s*:\s*(\d+)", output)[1])
        if ticks < 10000 or "Correct operation validated" not in output:
            raise ValueError("CoreMark duration or validation failed")
    return run.returncode, elapsed, ticks, run.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("baseline", "candidate", "gsf100", "gsf1", "coremark", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--baseline-arg", action="append", default=[])
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--qemu", default="qemu-riscv64")
    parser.add_argument("--sysroot", default="/usr/riscv64-linux-gnu")
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True, parents=True)
    os.sched_setaffinity(0, {args.cpu})
    env = {**os.environ, "CRAFT64_TEST_ISA": "rva23"}
    runner = [args.qemu, "-cpu", "max", "-L", args.sysroot]
    commands = {"baseline": [*runner, args.baseline.resolve(), *args.baseline_arg],
                "candidate": [*runner, args.candidate.resolve()]}
    workloads = (Path(__file__).resolve().parents[2] / "tests/embench/workloads.txt").read_text().split()
    inputs = [("coremark", "coremark", args.coremark)]
    inputs += [(scale, name, directory / name) for scale, directory in
               [("gsf100", args.gsf100), ("gsf1", args.gsf1)] for name in workloads]
    with (args.output / "inputs.sha256").open("w") as manifest:
        for scale, name, guest in [("runner", "candidate", args.candidate),
                                   ("runner", "baseline", args.baseline), *inputs]:
            print(hashlib.sha256(guest.read_bytes()).hexdigest(), f" {scale}/{name}", file=manifest)
    suites = {}
    with (args.output / "pairs.tsv").open("w") as raw, (args.output / "ratios.tsv").open("w") as summary:
        rows = csv.writer(raw, delimiter="\t", lineterminator="\n")
        ratios = csv.writer(summary, delimiter="\t", lineterminator="\n")
        rows.writerow(("suite", "workload", "pair", "order", "implementation", "elapsed_ns",
                       "coremark_ticks_ms", "exit"))
        ratios.writerow(("suite", "workload", "baseline_median", "candidate_median", "unit",
                         "median_paired_speedup"))
        for scale, name, guest in inputs:
            core = scale == "coremark"
            index = 0 if core else workloads.index(name)
            samples = {label: [] for label in commands}
            for pair in range(5):
                order = list(commands) if (index + pair) % 2 == 0 else list(reversed(commands))
                for position, label in enumerate(order, 1):
                    status, elapsed, ticks, stdout = benchmark(commands[label], guest, core, env)
                    rows.writerow((scale, name, pair + 1, position, label, elapsed, ticks, status))
                    raw.flush()
                    if status:
                        raise RuntimeError(f"{scale} {name} pair {pair + 1} {label} exited {status}")
                    if core:
                        (args.output / f"coremark-{pair + 1}-{label}.out").write_bytes(stdout)
                    samples[label].append(ticks if core else elapsed)
            base, current = samples.values()
            ratio = statistics.median(a / b for a, b in zip(base, current))
            suites.setdefault(scale, []).append(ratio)
            medians = [statistics.median(s) for s in (base, current)]
            values = [50000000 / n if core else n / 1e6 for n in medians]
            ratios.writerow((scale, name, *values, "iter/s" if core else "ms", f"{ratio:.9f}"))
            summary.flush()
        for scale in ("gsf100", "gsf1"):
            ratios.writerow((scale, "geomean", "", "", "", f"{math.prod(suites[scale]) ** (1/len(workloads)):.9f}"))


if __name__ == "__main__":
    main()
