"""Measure validated release workloads. All durations are monotonic nanoseconds."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import statistics
import subprocess
import tempfile
import time


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def positive(name, default):
    n = int(os.environ.get(name, default))
    if n < 1:
        raise ValueError(f"{name} must be positive")
    return n


def distribution(values):
    median = statistics.median(values)
    return {"median": median, "mad": statistics.median(abs(x - median) for x in values),
            "min": min(values), "max": max(values)}


def execute(command, env):
    start = time.perf_counter_ns()
    run = subprocess.run(command, env=env, capture_output=True, stdin=subprocess.DEVNULL,
                         timeout=positive("BENCH_TIMEOUT", 600))
    wall = time.perf_counter_ns() - start
    if run.returncode:
        raise RuntimeError(f"{shlex.join(map(str, command))} exited {run.returncode}: "
                           + run.stderr.decode(errors="replace")[-2000:])
    return wall, run.stdout, run.stderr


def loader_stats(stderr):
    result = []
    for line in stderr.decode().splitlines():
        if not line.startswith("craft64: loader_"):
            raise ValueError(f"unexpected diagnostic: {line}")
        result.append({key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)})
    return result


def compiler_version(variable, known):
    if known:
        return known
    command = os.getenv(variable)
    if command:
        return subprocess.check_output([*shlex.split(command), "--version"], text=True).splitlines()[0]
    return None


class Bench:
    def __init__(self):
        self.repo = Path(__file__).resolve().parents[2]
        kit = (self.repo / "BUILD-INFO").is_file()
        self.build = Path(os.getenv("BUILD_ROOT", self.repo if kit else self.repo / "build")).resolve()
        self.inputs = self.build / "bench"
        self.fixtures = self.build / ("fixtures" if kit else "cross/aarch64-linux")
        self.rootfs = Path(os.getenv("AARCH64_ROOTFS", self.build / ("rootfs" if kit else "cross/aarch64-rootfs")))
        self.names = (self.build / "bench/embench/workloads.txt" if kit else
                      self.repo / "tests/embench/workloads.txt").read_text().split()
        self.cli = Path(os.getenv("CRAFT64_BIN", self.build / ("bin/craft64" if kit else "release-rva23/craft64")))
        self.info = dict(line.split("=", 1) for line in (self.repo / "BUILD-INFO").read_text().splitlines()
                         if "=" in line) if kit else {}
        self.results = Path(os.getenv("RESULTS_DIR", self.build / "bench/results"))
        self.results.mkdir(parents=True, exist_ok=True)
        self.env = os.environ.copy()
        self.env.pop("QEMU_CPU", None)
        for name in ("SYSCALL_TRACE", "JIT_REGION_DIAGNOSTICS", "JIT_HOT_MESH_DIAGNOSTICS", "JIT_PERF_MAP", "JIT_PERF_DUMP"):
            self.env.pop("CRAFT64_" + name, None)
        self.env["LC_ALL"] = "C"
        self.env["CRAFT64_ARTIFACT_CACHE"] = "off"
        self.runner = []
        default_model = "" if platform.machine() == "riscv64" else (
            "sifive-u54" if self.info.get("tier") == "rv64gc" else
            "rv64,zba=true,zbb=true,zbs=true,zicond=true,v=true,vext_spec=v1.0,vlen=256")
        self.model = os.getenv("BENCH_CPU_MODEL", default_model)
        if self.model:
            self.runner = [os.getenv("QEMU_RISCV64", "qemu-riscv64"), "-L",
                           os.getenv("QEMU_LD_PREFIX", str(self.build / "host") if kit else "/usr/riscv64-linux-gnu"),
                           "-cpu", self.model]
            self.env["CRAFT64_TEST_ISA"] = "gc" if self.model == "sifive-u54" else "rva23"
        self.extra = shlex.split(os.getenv("CRAFT64_ARGS", ""))
        self.workers = positive("BENCH_WORKERS", 1)
        self.hashes = {}

    def run(self, guest, *args, options=(), cache="off"):
        key = str(guest.relative_to(self.build)) if guest.is_relative_to(self.build) else str(guest)
        if key not in self.hashes:
            self.hashes[key] = digest(guest)
        if "--jit-stats" in (*self.extra, *options):
            raise ValueError("exact instrumentation changes the measured code")
        cmd = [*self.runner, self.cli, *self.extra, *options, "--engine", "jit", "--compiler-workers", str(self.workers),
               "--artifact-cache", cache, "--rootfs", self.rootfs, "--", guest, *args]
        return execute(cmd, self.env)

    def coremark(self):
        guest = Path(os.getenv("COREMARK_AARCH64_BIN", self.inputs / "coremark/aarch64/coremark.exe")).resolve()
        count = str(int(os.getenv("COREMARK_TRANSLATED_ITERATIONS", os.getenv("COREMARK_ITERATIONS", "0"))))
        options = shlex.split(os.getenv("COREMARK_CRAFT64_ARGS", ""))
        if limit := os.getenv("COREMARK_LIMIT"):
            options.extend(["--max-instructions", limit])
        rows = []
        for _ in range(positive("COREMARK_RUNS", 3)):
            wall, out, err = self.run(guest, "0", "0", "0x66", count, "7", "1", "2000",
                                      options=options)
            if err:
                raise ValueError(err.decode())
            fields = coremark_fields(out)
            if count != "0" and fields["iterations"] != int(count):
                raise ValueError("CoreMark iteration count differs")
            rows.append({"wall_ns": wall, **fields})
        return {"samples": rows, "iterations_per_second": distribution([r["iter_per_s"] for r in rows])}

    def embench(self):
        if len(self.names) != 19 or len(set(self.names)) != 19:
            raise ValueError("expected 19 distinct workload names")
        result = {}
        for name in self.names:
            guest = self.inputs / "embench/aarch64/src" / name / name
            rows = []
            for _ in range(positive("EMBENCH_RUNS", 3)):
                wall, out, err = self.run(guest)
                if out or err:
                    raise ValueError(f"{name} wrote unexpected output")
                _, out, err = self.run(guest, options=["--loader-repeat", "2", "--loader-timing"])
                prepare, first, reused = loader_stats(err)
                if out or reused["loader_run"] != 2 or first["loader_run"] != 1:
                    raise ValueError(f"{name} did not complete two fresh images")
                rows.append({"fresh_wall_ns": wall, **prepare, "first_run_ns": first["run_ns"],
                             "reused_run_ns": reused["run_ns"]})
            result[name] = {"samples": rows, **{key: distribution([r[key] for r in rows])
                                                for key in ("fresh_wall_ns", "reused_run_ns")}}
        return {"gsf": int(os.getenv("EMBENCH_GSF", self.info.get("embench_gsf", "1"))), "workloads": result,
                "geomean_of_median_ns": {key: math.exp(statistics.mean(math.log(r[key]["median"])
                                         for r in result.values())) for key in ("fresh_wall_ns", "reused_run_ns")}}

    def neon(self):
        expected = (self.build / "neon/expected-long").read_bytes()
        if len(expected) != 6144:
            raise ValueError("invalid scalar result size")
        guest = self.build / "neon/guest-long"
        inputs = self.repo / ("source/craft64/tests/neon/inputs.h" if self.info else "tests/neon/inputs.h")
        self.hashes["tests/neon/inputs.h"] = digest(inputs)
        rows = []
        for i in range(positive("NEON_RUNS", 5) + 1):
            wall, out, err = self.run(guest)
            if out != expected or err:
                raise ValueError("vector kernel output differs from the scalar result")
            if i:
                rows.append(wall)
        return {"samples": 64, "rounds_per_sample": 1024, "output_bytes": len(expected),
                "output_sha256": hashlib.sha256(expected).hexdigest(),
                "fresh_wall_ns": rows, "distribution_ns": distribution(rows)}

    def startup(self):
        guest = self.fixtures / "hello-stdio"
        rows = []
        for _ in range(positive("STARTUP_RUNS", 3)):
            with tempfile.TemporaryDirectory() as temp:
                sample = {}
                for phase, repeat in (("cold", 1), ("fresh_hit", 1), ("reuse", 3)):
                    wall, out, err = self.run(guest, cache=temp, options=["--sandbox",
                                              "--jit-pretranslate", "aot",
                                              "--loader-repeat", str(repeat), "--loader-timing"])
                    prepare, *runs = loader_stats(err)
                    if out != b"Hello, World!\n" or len(runs) != repeat:
                        raise ValueError("incorrect loader result")
                    first = runs[0]
                    if phase == "cold":
                        if not first["aot_requests"] or first["aot_index_hits"]:
                            raise ValueError("cold preparation did not build the bundle")
                    elif first["compile_requests"] or not first["aot_index_hits"] or not first["aot_installs"]:
                        raise ValueError("expected a fresh index hit and lazy installations")
                    sample[phase] = {"wall_ns": wall, **prepare, "runs": runs}
                rows.append(sample)
        return {"samples": rows}

    def record(self, suite):
        suites = ["coremark", "embench", "neon", "startup"] if suite == "all" else [suite]
        self.hashes["craft64"] = digest(self.cli)
        self.hashes["craft64-compiler-worker"] = digest(self.cli.with_name("craft64-compiler-worker"))
        for path in ("lib/ld-linux-aarch64.so.1", "lib/aarch64-linux-gnu/libc.so.6"):
            self.hashes["rootfs/" + path] = digest(self.rootfs / path)
        governor = Path(f"/sys/devices/system/cpu/cpu{min(os.sched_getaffinity(0))}/cpufreq/scaling_governor")
        meta = {"schema": 1, "started_utc": datetime.now(timezone.utc).isoformat(), "platform": platform.platform(),
                "cpu_affinity": sorted(os.sched_getaffinity(0)),
                "cpu_governor": governor.read_text().strip() if governor.is_file() else None,
                "rv64_cc": compiler_version("BENCH_RV64_CC", self.info.get("rv64_cc")),
                "guest_cc": compiler_version("BENCH_AARCH64_CC", self.info.get("aarch64_cc")),
                "runner": self.runner or ["native"], "workers": self.workers, "engine": "jit",
                "build_flags": os.getenv("BENCH_FLAGS", self.info.get("flags")), "instrumented": False,
                "launcher_args": self.extra,
                "version": subprocess.check_output([*self.runner, self.cli, "--version"], text=True).strip()}
        if self.runner:
            meta["qemu_version"] = subprocess.check_output([self.runner[0], "--version"], text=True).splitlines()[0]
            for name in ("libc.so.6", "libm.so.6", "ld-linux-riscv64-lp64d.so.1"):
                self.hashes["host/lib/" + name] = digest(Path(self.runner[2]) / "lib" / name)
        common = self.hashes.copy()
        for name in suites:
            self.hashes = common.copy()
            data = getattr(self, name)()
            with tempfile.NamedTemporaryFile(dir=self.results, mode="w", delete=False) as f:
                json.dump({"metadata": {**meta, "sha256": self.hashes}, "suite": name, **data}, f, indent=2)
                f.write("\n")
            target = self.results / (name + ".json")
            os.replace(f.name, target)
            print(f"{name} measurements passed -> {target}", flush=True)


def coremark_fields(out, pilot=False):
    data = out.decode()
    def field(key):
        return re.search(r"^" + key + r"\s*:\s*(\S+)", data, re.MULTILINE)[1]
    crcs = [field(k) for k in ("seedcrc", r"\[0\]crclist", r"\[0\]crcmatrix", r"\[0\]crcstate", r"\[0\]crcfinal")]
    ticks, iterations = int(field("Total ticks")), int(field("Iterations"))
    if crcs[:4] != ["0xe9f5", "0xe714", "0x1fd7", "0x8e3a"]:
        raise ValueError("CoreMark CRC mismatch")
    minimum = max(10, positive("COREMARK_MIN_SECONDS", 10)) * 1000
    if ticks <= 0 or iterations <= 0 or (iterations == 50000 and crcs[4] != "0xa14c"):
        raise ValueError("invalid CoreMark ticks, iterations or final CRC")
    if not pilot and (ticks < minimum or "Correct operation validated" not in data):
        raise ValueError("CoreMark duration or final validation failed")
    return {"ticks_ms": ticks, "iterations": iterations, "iter_per_s": iterations * 1000 / ticks, "crcs": crcs}


def pairs(guest, args):
    env = {**os.environ, "CRAFT64_ARTIFACT_CACHE": "off"}
    labels = ("baseline", "candidate")
    commands = {}
    calibration = {}
    is_core = os.getenv("AB_WORKLOAD") == "coremark"
    if is_core and not args:
        args = ["0", "0", "0x66", "0", "7", "1", "2000"]
    for label in labels:
        key = label.upper()
        binary = shutil.which(os.environ[key + "_BIN"])
        if binary is None:
            raise ValueError(f"{key}_BIN is unavailable")
        launcher = [binary, *shlex.split(os.getenv(key + "_ARGS", "")), guest]
        run_args = list(args)
        if is_core and key + "_CALIBRATION_ITERATIONS" in os.environ:
            if len(run_args) < 4:
                raise ValueError("CoreMark calibration needs the three seeds and iteration argument")
            pilot = list(args)
            pilot[3] = str(positive(key + "_CALIBRATION_ITERATIONS", 1))
            _, out, err = execute([*launcher, *pilot], env)
            if err:
                raise ValueError(err.decode())
            observation = coremark_fields(out, pilot=True)
            if observation["iterations"] != int(pilot[3]):
                raise ValueError("CoreMark calibration iteration count differs")
            calibration[label] = observation
            if int(run_args[3]) == 0:
                seconds = max(10, positive("COREMARK_MIN_SECONDS", 10))
                run_args[3] = str(math.ceil(observation["iter_per_s"] * seconds * 1.2))
        commands[label] = [*launcher, *run_args]
    rows, ratios = [], []
    expected = None
    for i in range(max(5, positive("AB_RUNS", 6)) + 1):
        values = {}
        for label in labels if i % 2 else reversed(labels):
            wall, out, err = execute(commands[label], env)
            if err:
                raise ValueError(err.decode())
            if is_core:
                value = coremark_fields(out)["iter_per_s"]
            else:
                if expected is None:
                    expected = out
                if out != expected:
                    raise ValueError("paired guest output differs")
                value = wall
            values[label] = value
            if i:
                rows.append({"pair": i, "label": label, "wall_ns": wall, "value": value})
        if i:
            ratio = values["candidate"] / values["baseline"]
            ratios.append(ratio if is_core else 1 / ratio)
    ordered = sorted(ratios)
    interval = None
    for k in range(len(ordered) // 2):
        coverage = 1 - 2 * sum(math.comb(len(ordered), j) for j in range(k + 1)) / 2**len(ordered)
        if coverage < 0.95:
            break
        interval = {"lower": ordered[k], "upper": ordered[-k-1], "coverage": coverage}
    print(json.dumps({"title": os.getenv("AB_TITLE", guest.name), "guest_sha256": digest(guest),
                      "platform": platform.platform(), "cpu_affinity": sorted(os.sched_getaffinity(0)),
                      "programs": {k: {"argv": list(map(str, v)), "label": os.getenv(k.upper() + "_LABEL", k),
                                       "sha256": digest(Path(v[0]))} for k, v in commands.items()},
                      "unit": "iter/s" if is_core else "ns", "calibration": calibration, "samples": rows,
                      "paired_speedup": distribution(ratios), "median_interval_95": interval}, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", choices=["all", "coremark", "embench", "neon", "startup", "ab"])
    parser.add_argument("guest", nargs="?", type=Path)
    parser.add_argument("guest_args", nargs=argparse.REMAINDER)
    opts = parser.parse_args()
    cpu = int(os.getenv("BENCH_CPU", min(os.sched_getaffinity(0))))
    os.sched_setaffinity(0, {cpu})
    if opts.suite == "ab":
        if not opts.guest:
            parser.error("ab requires a guest program")
        pairs(opts.guest, opts.guest_args)
    else:
        Bench().record(opts.suite)
