#!/usr/bin/env python3
"""Build and run the CRaft64 physical RV64 cross-translator benchmark suite.

Compares CRaft64 against QEMU, Box64, Felix86, and Native RV64/RVV across
CoreMark, NEON/RVV, MT, IPC, Sysperf, and (optionally) Embench on any RV64
Linux host (e.g., SpacemiT K1/K3, SiFive P550, XuanTie C920).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import statistics
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[2]

REMOTE_RUNNER = r'''#!/usr/bin/env python3
import hashlib
import json
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import time

STAGE = Path(sys.argv[1])
SUITES = set(sys.argv[2].split(","))
TRIALS = int(sys.argv[3])
QUICK = sys.argv[4] == "1"
ENGINES = set(sys.argv[5].split(",")) if len(sys.argv) > 5 and sys.argv[5] else {"craft64", "qemu", "box64", "felix86", "native"}

NCPUS = os.cpu_count() or 1
SINGLE_CPU = os.environ.get("CRAFT64_BENCH_SINGLE_CPU") or str(min(6, NCPUS - 1))
MULTI_CPUS = os.environ.get("CRAFT64_BENCH_MULTI_CPUS") or (f"0-{min(7, NCPUS - 1)}" if NCPUS > 1 else "0")

def count_cpu_spec(spec):
    total = 0
    for part in spec.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-", 1)
            total += max(0, int(hi) - int(lo) + 1)
        else:
            total += 1
    return max(1, total)

MULTI_COUNT = count_cpu_spec(MULTI_CPUS)
MT_THREADS = [t for t in (1, 2, 4, 8) if t <= MULTI_COUNT] or [1]

def read_cpuinfo_isa():
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.lower().startswith("isa"):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return ""

HOME = Path.home()
BENCH_DIR = Path(os.environ.get("CRAFT64_BENCH_DIR", str(HOME / "bench")))
CRAFT64 = str(HOME / ".local/bin/craft64")
DESKTOP_ROOTFS = os.environ.get("CRAFT64_ROOTFS", str(HOME / "Applications/desktop-rootfs"))
ARM_ROOTFS = os.environ.get("CRAFT64_ARM_ROOTFS", DESKTOP_ROOTFS)
X86_ROOTFS = os.environ.get("CRAFT64_X86_ROOTFS", str(BENCH_DIR / "sysroot-x86_64"))
X86_EXTRA_LIBS = str(STAGE / "x86_64-libs")
BOX64 = os.environ.get("BOX64_BIN", str(BENCH_DIR / "bin/box64"))
FELIX86 = os.environ.get("FELIX86_BIN", str(BENCH_DIR / "felix86/felix86"))
QEMU_ARM = "qemu-aarch64"

BASE_ENV = {
    "LC_ALL": "C",
    "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
    "HOME": str(HOME),
}

def env_for(engine, extra_x86_libs=False, qemu_desktop=False):
    e = dict(BASE_ENV)
    if engine == "qemu" and qemu_desktop:
        e["QEMU_LD_PREFIX"] = DESKTOP_ROOTFS
    elif engine == "box64":
        e["BOX64_NOBANNER"] = "1"
        e["BOX64_LOG"] = "0"
        libs = [f"{X86_ROOTFS}/lib/x86_64-linux-gnu", f"{X86_ROOTFS}/usr/lib/x86_64-linux-gnu"]
        if extra_x86_libs and Path(X86_EXTRA_LIBS).exists():
            libs.insert(0, X86_EXTRA_LIBS)
        e["BOX64_LD_LIBRARY_PATH"] = ":".join(libs)
    elif engine == "felix86":
        e["FELIX86_NO_CONFIG_FILE"] = "1"
        e["FELIX86_ROOTFS"] = X86_ROOTFS
        if extra_x86_libs and Path(X86_EXTRA_LIBS).exists():
            e["LD_LIBRARY_PATH"] = X86_EXTRA_LIBS
    return e

def cmd_for(engine, binary, args, cpu=None, desktop=False, repeat=1, static_guest=False):
    cpu = SINGLE_CPU if cpu is None else cpu
    prefix = ["taskset", "-c", cpu]
    if engine == "craft64":
        c = [*prefix, CRAFT64, "--artifact-cache", "off"]
        if desktop:
            c += ["--desktop", "--rootfs", DESKTOP_ROOTFS]
        elif not static_guest:
            c += ["--compiler-workers", "1", "--rootfs", ARM_ROOTFS]
            if repeat > 1:
                c += ["--loader-repeat", str(repeat), "--loader-timing"]
        else:
            c += ["--compiler-workers", "1"]
            if repeat > 1:
                c += ["--loader-repeat", str(repeat), "--loader-timing"]
        return [*c, "--", str(binary), *args]
    if engine == "qemu":
        if static_guest:
            return [*prefix, QEMU_ARM, str(binary), *args]
        rf = DESKTOP_ROOTFS if desktop else ARM_ROOTFS
        return [*prefix, QEMU_ARM, "-L", rf, str(binary), *args]
    if engine == "box64":
        return [*prefix, BOX64, str(binary), *args]
    if engine == "felix86":
        return [*prefix, FELIX86, str(binary), *args]
    if engine == "native":
        return [*prefix, str(binary), *args]
    raise ValueError(engine)

def run_timed(cmd, env, timeout=180):
    t0 = time.monotonic()
    try:
        p = subprocess.run(cmd, env=env, capture_output=True, stdin=subprocess.DEVNULL, timeout=timeout)
        dt_ms = (time.monotonic() - t0) * 1000.0
        return p.returncode, dt_ms, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -1, (time.monotonic() - t0) * 1000.0, b"", b"TIMEOUT"

def save_partial():
    (STAGE / "results.json").write_text(json.dumps(results, indent=2))

def parse_reused_ms(stderr_bytes):
    matches = re.findall(rb"loader_run=(\d+)[^\n]*run_ns=(\d+)", stderr_bytes)
    if len(matches) >= 2:
        return int(matches[1][1]) / 1e6
    if matches:
        return int(matches[-1][1]) / 1e6
    return None

results = {
    "meta": {
        "craft64_sha256": hashlib.sha256(Path(CRAFT64).read_bytes()).hexdigest(),
        "time": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
        "trials": TRIALS,
        "quick": QUICK,
        "cpu_count": NCPUS,
        "single_cpu": SINGLE_CPU,
        "multi_cpus": MULTI_CPUS,
        "mt_threads": MT_THREADS,
        "isa": read_cpuinfo_isa(),
    }
}
print(
    f"[meta] craft64={results['meta']['craft64_sha256'][:16]} trials={TRIALS} quick={QUICK} "
    f"cpus={NCPUS} single={SINGLE_CPU} multi={MULTI_CPUS} isa={results['meta']['isa'] or 'unknown'}",
    flush=True,
)

# 1. CoreMark (single CPU, >= 10 s unless --quick)
if "coremark" in SUITES:
    print(f"\n=== CoreMark (CPU {SINGLE_CPU}) ===", flush=True)
    cm = {}
    cm_specs = {
        "craft64": (str(BENCH_DIR / "coremark/coremark-aarch64"), 110000 if not QUICK else 20000),
        "qemu": (str(BENCH_DIR / "coremark/coremark-aarch64"), 35000 if not QUICK else 10000),
        "box64": (str(BENCH_DIR / "coremark/coremark-x86_64"), 120000 if not QUICK else 20000),
        "felix86": (str(BENCH_DIR / "coremark/coremark-x86_64"), 120000 if not QUICK else 20000),
        "native": (str(BENCH_DIR / "coremark/coremark-rv64"), 180000 if not QUICK else 30000),
    }
    for eng, (bpath, iters) in cm_specs.items():
        if eng not in ENGINES or not Path(bpath).exists():
            continue
        scores = []
        valid_all = True
        for _ in range(TRIALS):
            rc, dt, out, err = run_timed(
                cmd_for(eng, bpath, ["0x0", "0x0", "0x66", str(iters), "7", "1", "2000"], cpu=SINGLE_CPU),
                env_for(eng),
                timeout=300,
            )
            txt = out.decode(errors="replace")
            m = re.search(r"Iterations/Sec\s*:\s*([0-9.]+)", txt)
            crc_ok = all(x in txt for x in ("0xe9f5", "0xe714", "0x1fd7", "0x8e3a"))
            if not QUICK and "Correct operation validated" not in txt:
                valid_all = False
            if rc == 0 and m and crc_ok:
                scores.append(float(m.group(1)))
            else:
                valid_all = False
        med = round(statistics.median(scores), 2) if scores else None
        cm[eng] = {"median": med, "samples": [round(x, 2) for x in scores], "iters": iters, "validated": valid_all}
        print(f"  {eng:8s}: {med} iter/s (samples={cm[eng]['samples']}, ok={valid_all})", flush=True)
    results["coremark"] = cm
    save_partial()

# 2. NEON / RVV (single CPU)
if "neon" in SUITES:
    print(f"\n=== NEON / RVV (CPU {SINGLE_CPU}) ===", flush=True)
    neon = {}
    for variant, gbin, nbin in [
        ("guest-long", STAGE / "neon/guest-long", STAGE / "neon/native-long"),
        ("guest-steady", STAGE / "neon/guest-steady", STAGE / "neon/native-steady"),
    ]:
        if not gbin.exists() or not nbin.exists():
            continue
        v_res = {}
        ref_sha = None
        for eng, bpath in [("native", nbin), ("craft64", gbin), ("qemu", gbin)]:
            if eng not in ENGINES:
                continue
            times = []
            shas = []
            for _ in range(TRIALS):
                rc, dt, out, err = run_timed(
                    cmd_for(eng, bpath, [], cpu=SINGLE_CPU, static_guest=(eng != "native")),
                    env_for(eng),
                    timeout=120,
                )
                if rc == 0:
                    times.append(dt)
                    shas.append(hashlib.sha256(out).hexdigest()[:12])
            if ref_sha is None and shas:
                ref_sha = shas[0]
            med = round(statistics.median(times), 2) if times else None
            v_res[eng] = {"median_ms": med, "sha": shas[0] if shas else None, "match": (shas[0] == ref_sha if shas and ref_sha else False)}
            print(f"  {variant:13s} {eng:8s}: {med} ms (sha={v_res[eng]['sha']} match={v_res[eng]['match']})", flush=True)
        neon[variant] = v_res
    results["neon"] = neon
    save_partial()

# 3. Embench-IoT GSF=100 (optional, single CPU)
if "embench" in SUITES:
    print(f"\n=== Embench-IoT GSF=100 (CPU {SINGLE_CPU}) ===", flush=True)
    wlist = [
        "aha-mont64", "crc32", "depthconv", "edn", "huffbench", "matmult-int",
        "md5sum", "nettle-aes", "nettle-sha256", "nsichneu", "picojpeg", "qrduino",
        "sglib-combined", "slre", "statemate", "tarfind", "ud", "wikisort", "xgboost",
    ]
    eb_root = HOME / "bench/embench"
    eb = {}
    for eng, arch_dir, reused in [
        ("craft64_fresh", "aarch64", False),
        ("craft64_reused", "aarch64", True),
        ("qemu", "aarch64", False),
        ("box64", "x86_64", False),
        ("felix86", "x86_64", False),
        ("native", "rv64", False),
    ]:
        e_base = "craft64" if eng.startswith("craft64") else eng
        if e_base not in ENGINES:
            continue
        per_w = {}
        for w in wlist:
            bpath = eb_root / arch_dir / f"{w}-100"
            if not bpath.exists():
                bpath = eb_root / arch_dir / w
            if not bpath.exists():
                continue
            vals = []
            for _ in range(TRIALS):
                cmd = cmd_for(e_base, bpath, [], cpu=SINGLE_CPU, repeat=(2 if reused else 1))
                rc, dt, out, err = run_timed(cmd, env_for(e_base), timeout=120)
                if rc == 0:
                    if reused:
                        rm = parse_reused_ms(err)
                        if rm is not None:
                            vals.append(rm)
                    else:
                        vals.append(dt)
            if vals:
                per_w[w] = round(statistics.median(vals), 2)
        gm = round(math.exp(sum(math.log(v) for v in per_w.values()) / len(per_w)), 2) if len(per_w) == len(wlist) else None
        eb[eng] = {"geomean_ms": gm, "count": len(per_w), "workloads": per_w}
        print(f"  {eng:15s}: geomean={gm} ms ({len(per_w)}/19)", flush=True)
    results["embench"] = eb

# 4. Multithreading (tests/mt, multi-core cluster)
if "mt" in SUITES:
    print(f"\n=== Multithreading (tests/mt, CPUs {MULTI_CPUS}) ===", flush=True)
    work_iters = os.environ.get("CRAFT64_MT_ITERS", "200000000" if QUICK else "2000000000")
    atom_iters = "100000" if QUICK else "200000"
    pp_iters = "2000" if QUICK else "5000"
    mt_bins = {
        "craft64": ("craft64", STAGE / "mt/mt-aarch64", True),
        "qemu": ("qemu", STAGE / "mt/mt-aarch64", True),
        "box64": ("box64", STAGE / "mt/mt-x86_64", False),
        "felix86": ("felix86", STAGE / "mt/mt-x86_64", False),
        "native": ("native", STAGE / "mt/mt-rv64", False),
    }
    mt = {}
    for eng, (e, bpath, dsk) in mt_bins.items():
        if eng not in ENGINES:
            continue
        eres = {}
        for th in MT_THREADS:
            comp_vals, atom_vals, pp_vals, chks = [], [], [], []
            for trial in range(TRIALS):
                rc, dt, out, err = run_timed(
                    cmd_for(e, bpath, [str(th), work_iters, atom_iters, pp_iters], cpu=MULTI_CPUS, desktop=dsk),
                    env_for(e, qemu_desktop=dsk),
                    timeout=240,
                )
                txt = out.decode(errors="replace")
                if rc == 0:
                    mc = re.search(r"compute_mops=([0-9.]+)\s+checksum=([0-9a-f]+)", txt)
                    ma = re.search(r"atomic_mops=([0-9.]+)", txt)
                    mp = re.search(r"pingpong_kops=([0-9.]+)", txt)
                    if mc and ma and mp:
                        comp_vals.append(float(mc.group(1)))
                        chks.append(mc.group(2))
                        atom_vals.append(float(ma.group(1)))
                        pp_vals.append(float(mp.group(1)))
                else:
                    print(f"    [warn] mt {eng} {th}T trial={trial+1} rc={rc} err={err.decode(errors='replace')[-100:].strip()}", flush=True)
            eres[f"{th}T"] = {
                "compute_mops": round(statistics.median(comp_vals), 2) if comp_vals else None,
                "atomic_mops": round(statistics.median(atom_vals), 2) if atom_vals else None,
                "pingpong_kops": round(statistics.median(pp_vals), 2) if pp_vals else None,
                "checksum": chks[0] if chks else None,
            }
            print(f"    {eng:8s} {th}T: comp={eres[f'{th}T']['compute_mops']} atom={eres[f'{th}T']['atomic_mops']} pp={eres[f'{th}T']['pingpong_kops']}", flush=True)
        mt[eng] = eres
        th_labels = "/".join(f"{t}T" for t in MT_THREADS)
        comp_str = "/".join(str(eres[f"{t}T"]["compute_mops"]) for t in MT_THREADS)
        max_th = f"{MT_THREADS[-1]}T"
        pp_th = "2T" if "2T" in eres else "1T"
        print(
            f"  {eng:8s}: comp({th_labels})={comp_str} Mop/s  "
            f"atom(1T/{max_th})={eres['1T']['atomic_mops']}/{eres[max_th]['atomic_mops']}  "
            f"pp({pp_th})={eres[pp_th]['pingpong_kops']} kop/s",
            flush=True,
        )
    results["mt"] = mt
    save_partial()

# 5. IPC (tests/ipc, multi-core cluster)
if "ipc" in SUITES:
    print(f"\n=== IPC (tests/ipc, CPUs {MULTI_CPUS}) ===", flush=True)
    ipc_bins = {
        "craft64": ("craft64", STAGE / "ipc/ipc-aarch64", True),
        "qemu": ("qemu", STAGE / "ipc/ipc-aarch64", True),
        "box64": ("box64", STAGE / "ipc/ipc-x86_64", False),
        "felix86": ("felix86", STAGE / "ipc/ipc-x86_64", False),
        "native": ("native", STAGE / "ipc/ipc-rv64", False),
    }
    ipc = {}
    for eng, (e, bpath, dsk) in ipc_bins.items():
        if eng not in ENGINES:
            continue
        pipe_v, sock_v, exec_v, pchk, echk = [], [], [], [], []
        for _ in range(TRIALS):
            rc, dt, out, err = run_timed(
                cmd_for(e, bpath, [], cpu=MULTI_CPUS, desktop=dsk),
                env_for(e, qemu_desktop=dsk),
                timeout=180,
            )
            txt = out.decode(errors="replace")
            if rc == 0:
                mp = re.search(r"pipe_mbs=([0-9.]+)\s+checksum=([0-9a-f]+)", txt)
                ms = re.search(r"epoll_kops=([0-9.]+)\s+checksum=([0-9a-f]+)", txt)
                me = re.search(r"exec_ops=([0-9.]+)", txt)
                if mp and ms and me:
                    pipe_v.append(float(mp.group(1)))
                    pchk.append(mp.group(2))
                    sock_v.append(float(ms.group(1)))
                    echk.append(ms.group(2))
                    exec_v.append(float(me.group(1)))
        ipc[eng] = {
            "pipe_mbs": round(statistics.median(pipe_v), 2) if pipe_v else None,
            "epoll_kops": round(statistics.median(sock_v), 2) if sock_v else None,
            "exec_ops": round(statistics.median(exec_v), 2) if exec_v else None,
            "pipe_chk": pchk[0] if pchk else None,
            "epoll_chk": echk[0] if echk else None,
        }
        print(
            f"  {eng:8s}: pipe={ipc[eng]['pipe_mbs']} MiB/s  epoll={ipc[eng]['epoll_kops']} kop/s  exec={ipc[eng]['exec_ops']} op/s",
            flush=True,
        )
    results["ipc"] = ipc
    save_partial()

# 6. Sysperf (tests/sysperf, multi-core cluster)
if "sysperf" in SUITES:
    print(f"\n=== Sysperf (tests/sysperf, CPUs {MULTI_CPUS}) ===", flush=True)
    sp_args = ["--quick"] if QUICK else []
    sp_bins = {
        "native": ("native", STAGE / "sysperf/sysperf-rv64", False),
        "craft64": ("craft64", STAGE / "sysperf/sysperf-aarch64", True),
        "qemu": ("qemu", STAGE / "sysperf/sysperf-aarch64", True),
        "box64": ("box64", STAGE / "sysperf/sysperf-x86_64", False),
        "felix86": ("felix86", STAGE / "sysperf/sysperf-x86_64", False),
    }
    sp = {}
    for eng, (e, bpath, dsk) in sp_bins.items():
        if eng not in ENGINES:
            continue
        per_case = {}
        chks = {}
        skips = {}
        for _ in range(TRIALS):
            rc, dt, out, err = run_timed(
                cmd_for(e, bpath, sp_args, cpu=MULTI_CPUS, desktop=dsk),
                env_for(e, extra_x86_libs=(e in ("box64", "felix86")), qemu_desktop=dsk),
                timeout=300,
            )
            txt = out.decode(errors="replace")
            if rc != 0:
                print(f"  [warn] sysperf {eng} rc={rc} stderr={err.decode(errors='replace')[-200:]}", flush=True)
                continue
            for line in txt.splitlines():
                m_ok = re.match(r"^(\S+)\s+([0-9.]+)\s+ms\s+chk=(\S+)", line)
                m_sk = re.match(r"^(\S+)\s+SKIP\s*(.*)", line)
                if m_ok:
                    name, val, chk = m_ok.group(1), float(m_ok.group(2)), m_ok.group(3)
                    per_case.setdefault(name, []).append(val)
                    chks[name] = chk
                elif m_sk:
                    skips[m_sk.group(1)] = m_sk.group(2).strip()
        sp[eng] = {
            "cases": {k: {"ms": round(statistics.median(v), 2), "chk": chks.get(k)} for k, v in per_case.items()},
            "skips": skips,
        }
        tot = round(sum(v["ms"] for v in sp[eng]["cases"].values()), 2)
        sp[eng]["total_ms"] = tot
        print(f"  {eng:8s}: {len(sp[eng]['cases'])} cases, total={tot} ms, skips={list(skips.keys())}", flush=True)
    results["sysperf"] = sp

out_path = STAGE / "results.json"
out_path.write_text(json.dumps(results, indent=2))
print(f"\n[done] wrote {out_path}", flush=True)
'''


def run_local(cmd: list[str], cwd: Path | None = None) -> None:
    print("+", " ".join(shlex.quote(c) for c in cmd), flush=True)
    subprocess.run(cmd, cwd=cwd, check=True)


def build_local_benchmarks(suites: set[str]) -> None:
    if "mt" in suites:
        run_local(["make", "-C", str(REPO_ROOT / "tests/mt"), "all", "x86_64"])
    if "ipc" in suites:
        run_local(["make", "-C", str(REPO_ROOT / "tests/ipc"), "all", "x86_64"])
    if "sysperf" in suites:
        run_local(["make", "-C", str(REPO_ROOT / "tests/sysperf"), "aarch64", "rv64", "x86_64"])
    if "neon" in suites:
        run_local([
            "make", "-C", str(REPO_ROOT / "tests/neon"),
            "AARCH64_CC=aarch64-linux-gnu-gcc",
            "RV64_CC=riscv64-linux-gnu-gcc-14",
            "build", "steady",
        ])


def fmt_ratio(num: float | None, den: float | None, higher_is_better: bool = False) -> str:
    if not num or not den:
        return "—"
    r = (num / den) if higher_is_better else (den / num)
    return f"{r:.2f}×"


def fmt_pct(val: float | None, native: float | None, higher_is_better: bool = False) -> str:
    if not val or not native:
        return "—"
    p = (val / native * 100.0) if higher_is_better else (native / val * 100.0)
    return f"{p:.1f}%"


def print_summary(data: dict) -> None:
    meta = data.get("meta", {})
    scpu = meta.get("single_cpu", "?")
    mcpus = meta.get("multi_cpus", "?")
    mt_threads = [f"{t}T" for t in meta.get("mt_threads", [1, 2, 4, 8])]
    print(f"\n=== RV64 Benchmark Summary (craft64={meta.get('craft64_sha256', '')[:16]}, {meta.get('time', '')}, isa={meta.get('isa', 'unknown')}) ===")

    if "coremark" in data:
        cm = data["coremark"]
        c64 = (cm.get("craft64") or {}).get("median")
        q = (cm.get("qemu") or {}).get("median")
        b = (cm.get("box64") or {}).get("median")
        f = (cm.get("felix86") or {}).get("median")
        n = (cm.get("native") or {}).get("median")
        print(f"\n#### CoreMark (CPU {scpu}, iter/s, higher is better)")
        print("| Metric | craft64 | QEMU | box64 | felix86 | Native RV64 | vs QEMU | vs box64 | vs felix86 | % Native |")
        print("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        print(
            f"| CoreMark | {c64} | {q} | {b} | {f} | {n} | "
            f"{fmt_ratio(c64, q, True)} | {fmt_ratio(c64, b, True)} | {fmt_ratio(c64, f, True)} | {fmt_pct(c64, n, True)} |"
        )

    if "neon" in data:
        print(f"\n#### NEON / RVV (CPU {scpu}, ms, lower is better)")
        print("| Kernel | craft64 | QEMU | Native RVV | vs QEMU | % Native |")
        print("| --- | ---: | ---: | ---: | ---: | ---: |")
        for k, v in data["neon"].items():
            c64 = (v.get("craft64") or {}).get("median_ms")
            q = (v.get("qemu") or {}).get("median_ms")
            n = (v.get("native") or {}).get("median_ms")
            print(f"| {k} | {c64} | {q} | {n} | {fmt_ratio(c64, q)} | {fmt_pct(c64, n)} |")

    if "mt" in data:
        mt = data["mt"]
        pp_threads = ["2T"] if "2T" in mt_threads else ["1T"]
        print(f"\n#### Multithreading (tests/mt, CPUs {mcpus}, higher is better)")
        print("| Workload | Unit | craft64 | QEMU | box64 | felix86 | Native RV64 | vs QEMU | vs box64 | vs felix86 | % Native |")
        print("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for metric, label, unit, threads in [
            ("compute_mops", "steady compute", "Mop/s", mt_threads),
            ("atomic_mops", "atomic fetch_add+CAS", "Mop/s", mt_threads),
            ("pingpong_kops", "mutex+condvar ping-pong", "kop/s", pp_threads),
        ]:
            for th in threads:
                vals = {e: ((mt.get(e) or {}).get(th) or {}).get(metric) for e in ("craft64", "qemu", "box64", "felix86", "native")}
                c64 = vals["craft64"]
                print(
                    f"| {label} {th} | {unit} | {c64} | {vals['qemu']} | {vals['box64']} | {vals['felix86']} | {vals['native']} | "
                    f"{fmt_ratio(c64, vals['qemu'], True)} | {fmt_ratio(c64, vals['box64'], True)} | {fmt_ratio(c64, vals['felix86'], True)} | {fmt_pct(c64, vals['native'], True)} |"
                )

    if "ipc" in data:
        ipc = data["ipc"]
        print(f"\n#### IPC (tests/ipc, CPUs {mcpus}, higher is better)")
        print("| Workload | Unit | craft64 | QEMU | box64 | felix86 | Native RV64 | vs QEMU | vs box64 | vs felix86 | % Native |")
        print("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for key, label, unit in [
            ("pipe_mbs", "pipe2 + fork (8 MiB)", "MiB/s"),
            ("epoll_kops", "socketpair + epoll + eventfd (4k)", "kop/s"),
            ("exec_ops", "fork + dup3 + execve (10x)", "op/s"),
        ]:
            vals = {e: (ipc.get(e) or {}).get(key) for e in ("craft64", "qemu", "box64", "felix86", "native")}
            c64 = vals["craft64"]
            print(
                f"| {label} | {unit} | {c64} | {vals['qemu']} | {vals['box64']} | {vals['felix86']} | {vals['native']} | "
                f"{fmt_ratio(c64, vals['qemu'], True)} | {fmt_ratio(c64, vals['box64'], True)} | {fmt_ratio(c64, vals['felix86'], True)} | {fmt_pct(c64, vals['native'], True)} |"
            )

    if "sysperf" in data:
        sp = data["sysperf"]
        native_cases = (sp.get("native") or {}).get("cases", {})
        order = list(native_cases.keys())
        print(f"\n#### Sysperf (tests/sysperf, CPUs {mcpus}, ms, lower is better)")
        print("| Workload | craft64 | QEMU | box64 | felix86 | Native RV64 | vs QEMU | vs box64 | vs felix86 | % Native |")
        print("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for name in order:
            vals = {}
            chks = set()
            for e in ("craft64", "qemu", "box64", "felix86", "native"):
                entry = ((sp.get(e) or {}).get("cases") or {}).get(name)
                vals[e] = entry["ms"] if entry else None
                if entry and entry.get("chk"):
                    chks.add(entry["chk"])
            c64 = vals["craft64"]
            warn = " (!chk)" if len(chks) > 1 else ""
            print(
                f"| {name}{warn} | {c64} | {vals['qemu']} | {vals['box64'] or 'SKIP'} | {vals['felix86'] or 'SKIP'} | {vals['native']} | "
                f"{fmt_ratio(c64, vals['qemu'])} | {fmt_ratio(c64, vals['box64'])} | {fmt_ratio(c64, vals['felix86'])} | {fmt_pct(c64, vals['native'])} |"
            )
        tots = {e: (sp.get(e) or {}).get("total_ms") for e in ("craft64", "qemu", "box64", "felix86", "native")}
        c64t = tots["craft64"]
        print(
            f"| **Total (all {len(order)})** | **{c64t}** | **{tots['qemu']}** | **{tots['box64']}** | **{tots['felix86']}** | **{tots['native']}** | "
            f"**{fmt_ratio(c64t, tots['qemu'])}** | **{fmt_ratio(c64t, tots['box64'])}** | **{fmt_ratio(c64t, tots['felix86'])}** | **{fmt_pct(c64t, tots['native'])}** |"
        )


def main() -> int:
    ap = argparse.ArgumentParser(description="Run CRaft64 physical RV64 cross-translator benchmarks.")
    ap.add_argument("--host", default=os.environ.get("RV64_HOST") or os.environ.get("K3_HOST", ""),
                    help="SSH host for physical RV64 board (or set RV64_HOST)")
    ap.add_argument("--suites", default="coremark,neon,mt,ipc,sysperf", help="Comma-separated suites (coremark,neon,embench,mt,ipc,sysperf)")
    ap.add_argument("--engines", default="craft64,qemu,box64,felix86,native", help="Comma-separated engines (craft64,qemu,box64,felix86,native)")
    ap.add_argument("--trials", type=int, default=3, help="Trials per benchmark (default: 3)")
    ap.add_argument("--quick", action="store_true", help="Short smoke mode")
    ap.add_argument("--no-build", action="store_true", help="Skip local benchmark compilation")
    ap.add_argument("--mt-iters", default="", help="Override tests/mt compute iterations")
    ap.add_argument("--single-cpu", default="", help="Pin single-core runs to this CPU ID (default: auto)")
    ap.add_argument("--multi-cpus", default="", help="Pin multi-core runs to this CPU list/range (default: auto)")
    ap.add_argument("--out", default=str(REPO_ROOT / "build/bench/rv64-suite-results.json"), help="Local JSON output path")
    args = ap.parse_args()
    if not args.host:
        ap.error("--host is required (or set RV64_HOST=<user@rv64-host>)")

    suites = {s.strip() for s in args.suites.split(",") if s.strip()}
    if not args.no_build:
        build_local_benchmarks(suites)

    remote_stage = "/tmp/c64-bench-suite"
    with tempfile.TemporaryDirectory(prefix="c64-suite-upload-") as td:
        td_path = Path(td)
        runner_path = td_path / "run_remote.py"
        runner_path.write_text(REMOTE_RUNNER)
        runner_path.chmod(0o755)

        run_local(["ssh", args.host, f"rm -rf {remote_stage} && mkdir -p {remote_stage}/mt {remote_stage}/ipc {remote_stage}/sysperf {remote_stage}/neon {remote_stage}/x86_64-libs"])
        run_local(["scp", "-q", str(runner_path), f"{args.host}:{remote_stage}/run_remote.py"])

        if "mt" in suites:
            run_local(["scp", "-q", *[str(REPO_ROOT / f"build/bench/mt/mt-{a}") for a in ("aarch64", "rv64", "x86_64")], f"{args.host}:{remote_stage}/mt/"])
        if "ipc" in suites:
            run_local(["scp", "-q", *[str(REPO_ROOT / f"build/bench/ipc/ipc-{a}") for a in ("aarch64", "rv64", "x86_64")], f"{args.host}:{remote_stage}/ipc/"])
        if "sysperf" in suites:
            run_local(["scp", "-q", *[str(REPO_ROOT / f"build/bench/sysperf/sysperf-{a}") for a in ("aarch64", "rv64", "x86_64")], f"{args.host}:{remote_stage}/sysperf/"])
            x86_libs = [
                Path("/usr/lib/x86_64-linux-gnu/libz.so.1"),
                Path("/usr/lib/x86_64-linux-gnu/libzstd.so.1"),
                Path("/usr/lib/x86_64-linux-gnu/libcrypto.so.3"),
                Path("/usr/lib/x86_64-linux-gnu/libpixman-1.so.0"),
            ]
            present = [str(p.resolve()) for p in x86_libs if p.exists()]
            if present:
                # Copy with exact SONAME filenames so dlopen("libz.so.1") etc. resolve cleanly.
                lib_stage = td_path / "x86_64-libs"
                lib_stage.mkdir()
                for p in x86_libs:
                    if p.exists():
                        (lib_stage / p.name).write_bytes(p.resolve().read_bytes())
                run_local(["scp", "-q", *[str(f) for f in lib_stage.iterdir()], f"{args.host}:{remote_stage}/x86_64-libs/"])
        if "neon" in suites:
            run_local(["scp", "-q", *[str(REPO_ROOT / f"build/neon/{b}") for b in ("guest-long", "guest-steady", "native-long", "native-steady")], f"{args.host}:{remote_stage}/neon/"])

    try:
        env_parts = []
        if args.mt_iters:
            env_parts.append(f"CRAFT64_MT_ITERS={shlex.quote(args.mt_iters)}")
        if args.single_cpu:
            env_parts.append(f"CRAFT64_BENCH_SINGLE_CPU={shlex.quote(args.single_cpu)}")
        if args.multi_cpus:
            env_parts.append(f"CRAFT64_BENCH_MULTI_CPUS={shlex.quote(args.multi_cpus)}")
        remote_env = (" ".join(env_parts) + " ") if env_parts else ""
        run_local([
            "ssh", "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=6", args.host,
            f"{remote_env}python3 -u {remote_stage}/run_remote.py {remote_stage} {shlex.quote(','.join(sorted(suites)))} {args.trials} {1 if args.quick else 0} {shlex.quote(args.engines)}",
        ])
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        run_local(["scp", "-q", f"{args.host}:{remote_stage}/results.json", str(out_path)])
    finally:
        subprocess.run(["ssh", args.host, f"rm -rf {remote_stage}"], check=False)

    data = json.loads(Path(args.out).read_text())
    print_summary(data)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
