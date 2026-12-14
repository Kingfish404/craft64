# Release benchmarks

The root `bench` target builds the optimized RVA23 release and records four JSON datasets under `build/bench/results/`. The default source-tree run uses a single allowed CPU, one compiler worker and QEMU RV64 with VLEN 256. The packaged benchmark scripts and the cross-translator suite runner execute directly on RV64 Linux. Record the runner, ISA, binary identity and measurement interval when quoting a result. [Measurement code](../../tests/bench/measure.py) / [Suite launcher](../../tests/bench/record.sh) / [5-engine suite runner](../../tests/bench/rv64-suite.sh) / [Reference testbed logs](rv64-kit.md)

| Suite / File | Samples and validation |
| --- | --- |
| CoreMark (`coremark.json`) | Official Linux port, 2K performance seeds. Three runs by default. Store measured ticks, iteration count, CRCs (`e9f5/e714/1fd7/8e3a`), iterations/s and independent launcher wall time. Require at least 10 seconds and `Correct operation validated`. [Harness](../../tests/coremark/Makefile) |
| Embench-IoT (`embench.json`) | All 19 hosted workloads, three samples each at `GSF=1` and `GSF=100`. Every self-check must exit zero with empty output. Store per-workload medians and their geometric mean. [Harness](../../tests/embench/Makefile) |
| NEON / RVV (`neon.json`) | `guest-long` (64 independent inputs x 1,024 dependent integer + FP rounds, exact 6,144-byte output `f51ca554fe0b`) and `guest-steady` (1.31M chained 128-bit operations, exact output `6110887f97b4`) compared against native RVV intrinsics. [Harness](../../tests/neon/Makefile) |
| Startup & AOT (`startup.json`) | Three independent private cache directories recording cold AOT build, fresh index hit, and reused executions (`--loader-repeat`), plus parallel ELF AOT preparation on Lua across 1 and 8 workers. [Loader spec](../specs/loader-aot.md) |
| Dynamic apps | Ten dynamically linked glibc workloads (Lua 5.4.8, LZ4 1.10.0, xxHash 0.8.3, SQLite 3.49.1, C++17 exceptions, `dlopen` plugin) plus dynamic `hello-stdio` and sustained steady-state Lua/LZ4/XXH64 loops, verifying complete stdout SHA-256. [Harness](../../tests/apps/Makefile) |
| Single-player games | DOOM (`doomgeneric` + Freedoom 0.13.0 E1M6 600 frames RGBA with rolling/final SHA-256; headless `demo1` 210 indexed frames) and Vice 1.1 bitboard chess (`perft d4` 4,085,603 leaves + `search d6` `bestmove f1b5`). [Harness](../../tests/games/Makefile) |
| Multithreading & IPC | 1T-8T parallel compute scaling (`2B` iterations), contended `atomic_fetch_add`, mutex/condvar ping-pong, 8 MiB `pipe2` + `fork`, 4,000-round `socketpair`/`epoll`/`eventfd`, and 10x `fork` + `execve`. [MT](../../tests/mt/Makefile) / [IPC](../../tests/ipc/Makefile) |
| Syscalls, vDSO & host thunks | 15 self-checking workloads on 8x X100 cores covering forked-child `libc` thunks, multithreaded `memcpy`, native `SYS_futex` ping-pong, 4T contended barrier + async `SIGUSR1`, `fork` + `memfd` `MAP_SHARED` + `epoll` IPC, vDSO vs raw `svc` `clock_gettime`, zero-copy Direct-VA `pread`/`pwrite`, `libz`/`libzstd`/`libcrypto`/`libpixman` host thunks, and `libm` transcendentals. [Sysperf](../../tests/sysperf/Makefile) |

The JSON metadata gives the runner and CPU model, CPU affinity, host platform, governor when available, toolchain versions, workers, measurement start time and SHA-256 identities of the launcher, worker, libraries and workload inputs. Distributions report a median and median absolute deviation in the stated units. Wall and loader times are nanoseconds. CoreMark reports its own measured interval in milliseconds. Hosted Embench latency includes process startup in the fresh series. The reused series takes the second internal `run_ns` (`--loader-repeat 2 --loader-timing`). Keep both when interpreting small workloads.

## Inputs and controls

CoreMark uses seed/list/matrix/state CRCs `e9f5/e714/1fd7/8e3a`. A 50,000-iteration performance run also requires final CRC `a14c`. The default iteration count of zero asks the upstream program to calibrate itself. A fixed count must reach the minimum measured interval set by `COREMARK_MIN_SECONDS`, with a ten-second floor. Embench uses identical architecture-specific builds of the same sources, hosted board routines, and scalar compilation flags (`-O2 -fno-tree-vectorize -fno-tree-slp-vectorize -fno-tree-loop-distribute-patterns -fno-builtin`). `EMBENCH_GSF=100` is available for longer hardware runs. The NEON kernel's input generator, guest assembly, scalar equations and RVV intrinsics share an explicit result layout. [CoreMark pin and checks](../../tests/coremark/Makefile) / [Embench workload list](../../tests/embench/workloads.txt) / [Kernel inputs](../../tests/neon/inputs.h)

Use `BENCH_CPU`, `BENCH_WORKERS`, `COREMARK_RUNS`, `COREMARK_ITERATIONS`, `EMBENCH_RUNS`, `NEON_RUNS` and `STARTUP_RUNS` to control samples. `COREMARK_AARCH64_BIN` selects a guest binary. `COREMARK_TRANSLATED_ITERATIONS` overrides the general iteration count and `COREMARK_LIMIT` sets a guest instruction ceiling. Set `EMBENCH_GSF` when building the workload binaries. `RESULTS_DIR` selects the JSON destination. `BENCH_TIMEOUT` is the maximum time for a single invocation in seconds. The default suite measures production execution with disk caching disabled except in the startup series. The correctness gates use separate exact-counter runs.

The generic `ab.sh` entry accepts a guest and optional arguments. `BASELINE_BIN` and `CANDIDATE_BIN` select two executables. Their respective `_ARGS` and `_LABEL` variables describe their launch options and labels. The script pins a CPU, warms both, alternates run order over six pairs by default and verifies complete stdout. [Paired runner](../../tests/bench/ab.sh) / [Freestanding suite](../../tests/bench/scalar-pairs.py)

## Compilation

The `compiler-throughput` target warms local pools with 1, 2 and 8 workers. For each pool it submits 64 distinct frozen requests of 64 guest instructions, waits for each artifact and hashes the result digests in request order. Five rounds rotate the order of the pools. Each reported median and artifacts/s value refers to the timed submit/wait/digest interval. A mismatched digest fails the gate. [Compiler benchmark](../../tests/compiler/throughput.c)

On the reference SpacemiT K3 testbed (RVA23 LTO build, all digests matched `3b6d58ca2bd3...`):

- **Pinned single X100 core (CPU 6, 2.4 GHz):** `10,220.4` (1w) / `10,238.9` (2w) / `10,158.8` (8w) artifacts/s.
- **Full 8x X100 cluster (CPUs 0-7, 2.4 GHz):** **12,333.9** (1w) -> **23,980.7** (2w, `1.94x`) -> **63,485.0** artifacts/s (8w, **5.15x** scaling; `1.01 ms` per 64-block wave).

## Native RV64 performance

Measured across two RV64 Linux boards with the identical 5-engine harness (`./tests/bench/rv64-suite.sh`):

- **SpacemiT K3 (`X100`)**: 8x X100 cores at 2.4 GHz (CPUs 0-7), RVA23 + RVV 1.0 `VLEN=256`, native GCC 15 PGO+LTO build (`-march=rv64gc_zba_zbb_zbs_zicond`), Linux `6.18.3`.
- **SpacemiT K1 (`X60`)**: 8x X60 cores at 1.6 GHz (CPUs 0-7), RVA22 + Zicond + RVV 1.0 `VLEN=256`, native GCC 13 PGO+LTO build (`-march=rv64gc_zba_zbb_zbs_zicond`), Linux `6.6`.

Single-core timings pin the launcher and all children to CPU 6 (`--single-cpu 6`) with one compiler worker (`--compiler-workers 1`) and report the median of three validated trials. Multi-core, IPC, and syscall suites run across CPUs 0-7.

Cross-translator comparison targets on each RV64 testbed:

- **`craft64`**: native PGO+LTO build (`--artifact-cache off` for `Fresh`, `--loader-repeat 2 --loader-timing` second run for `Reused`), executing AArch64 ELFs.
- **QEMU**: board `qemu-aarch64` (`10.2.1` / `11.1.1`), executing the identical AArch64 ELFs.
- **box64**: `Box64 riscv64 v0.4.5` with RV64 Dynarec (`BOX64_NOBANNER=1`), executing x86-64 ELFs compiled from the identical upstream sources and `-O2` flags against Ubuntu 24.04 glibc 2.39.
- **felix86**: `felix86 26.12` (release), executing the identical x86-64 ELFs against the same Ubuntu 24.04 x86-64 rootfs.
- **Native RV64 / RVV**: native RV64/RVV ELFs compiled from the identical sources.

Re-run the cross-translator suite on any RV64 board after an optimization pass with `./tests/bench/rv64-suite.sh --host <user@rv64-host> --suites coremark,neon,mt,ipc,sysperf` (add `,embench` for the 19-workload Embench sweep; pass `--single-cpu` / `--multi-cpus` to override automatic CPU pinning). [Hardware details and qualification](rv64-kit.md) / [Application inputs and hashes](../ecosystem.md)

### Multi-board summary (SpacemiT K3 & K1, PGO+LTO)

| Suite / Workload | Board | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 / RVV | vs QEMU | vs box64 | vs felix86 | % Native |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| CoreMark (2K, CPU 6) | K3 (`X100`) | iter/s ^ | **10,304.45** | 2,472.62 | 10,140.27 | 7,556.68 | 13,731.02 | **4.17x** | **1.02x** | **1.36x** | **75.0%** |
| CoreMark (2K, CPU 6) | K1 (`X60`) | iter/s ^ | **3,577.70** | 846.06 | 3,091.51 | 2,367.89 | 5,596.67 | **4.23x** | **1.16x** | **1.51x** | **63.9%** |
| Embench `GSF=100` (19, Reused) | K3 (`X100`) | ms v | **95.85** | 457.55 | 102.22 | 160.67 | 62.76 | **4.77x** | **1.07x** | **1.68x** | **65.5%** |
| Embench `GSF=100` (19, Reused) | K1 (`X60`) | ms v | **302.84** | 1,286.26 | 309.41 | 458.85 | 167.93 | **4.25x** | **1.02x** | **1.52x** | **55.5%** |
| NEON `guest-long` / `steady` | K3 (`X100`) | ms v | **13.07 / 150.18** | 86.06 / 1,526.81 | - | - | 6.20 / 83.01 | **6.58x / 10.17x** | - | - | **47.4% / 55.3%** |
| NEON `guest-long` / `steady` | K1 (`X60`) | ms v | **32.35 / 295.07** | 224.56 / 3,926.45 | - | - | 15.81 / 191.13 | **6.94x / 13.31x** | - | - | **48.9% / 64.8%** |
| `mt` steady compute 8T | K3 (`X100`) | Mop/s ^ | **3,555.55** | 1,665.07 | 3,076.00 | 2,689.68 | 3,924.69 | **2.14x** | **1.16x** | **1.32x** | **90.6%** |
| `mt` steady compute 8T | K1 (`X60`) | Mop/s ^ | **491.27** | 282.08 | 444.70 | 422.68 | 504.14 | **1.74x** | **1.10x** | **1.16x** | **97.4%** |
| `ipc` `pipe2` + `fork` (8 MiB) | K3 (`X100`) | MiB/s ^ | **341.92** | 145.43 | 338.28 | 313.99 | 432.15 | **2.35x** | **1.01x** | **1.09x** | **79.1%** |
| `ipc` `pipe2` + `fork` (8 MiB) | K1 (`X60`) | MiB/s ^ | **133.57** | 40.29 | 82.55 | 84.30 | 181.82 | **3.32x** | **1.62x** | **1.58x** | **73.5%** |
| `ipc` `fork` + `dup3` + `execve` (10x) | K3 (`X100`) | op/s ^ | **51.87** | 12.97 | 49.37 | 16.09 | 885.61 | **4.00x** | **1.05x** | **3.22x** | 5.9% |
| `ipc` `fork` + `dup3` + `execve` (10x) | K1 (`X60`) | op/s ^ | **18.51** | 6.25 | 18.63 | 7.01 | 345.41 | **2.96x** | 0.99x | **2.64x** | 5.4% |
| `sysperf` Total (15 cases) | K3 (`X100`) | ms v | **1,051.98** | 36,736.62 | 1,043.93 | 1,689.59 | 1,055.17 | **34.92x** | 0.99x | **1.61x** | **100.3%** |
| `sysperf` Total (15 cases) | K1 (`X60`) | ms v | **5,896.19** | 120,067.13 | 5,904.31 | 8,372.22 | 5,535.91 | **20.36x** | **1.00x** | **1.42x** | **93.9%** |

### Single-core overview (SpacemiT K3)

CoreMark reports iterations/s from the official internal clock (`>= 10 s`, verified CRCs `e9f5/e714/1fd7/8e3a`). Every other row is wall or internal execution time in milliseconds (lower is better). Embench is the geometric mean of all 19 individual program medians. Board QEMU fails SQLite on RV64 with a SQL logic error (`FAIL`). NEON kernels execute AArch64 NEON assembly directly, so `box64`/`felix86` (x86-64) are marked ` - `.

| Workload (single core, K3) | `craft64` Fresh | `craft64` Reused | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 / RVV |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| CoreMark (iter/s) | **10,304.45** | **10,304.45** | 2,472.62 | 10,140.27 | 7,556.68 | 13,731.02 |
| Embench (19, `GSF=100`, ms) | 153.17 | **95.85** | 457.55 | 102.22 | 160.67 | 62.76 |
| NEON `guest-long` (64x1024, ms) | **13.07** | - | 86.06 | - | - | 6.20 |
| NEON `guest-steady` (1.31M ops, ms) | **150.18** | - | 1,526.81 | - | - | 83.01 |
| Embench (19, `GSF=1`, ms) | 85.65 | **33.42** | 61.29 | 21.39 | 58.43 | 2.76 |
| Lua 5.4.8 (ms) | 221.50 | **72.87** | 208.35 | 39.50 | 147.56 | 4.27 |
| LZ4 compress (ms) | 112.24 | **36.62** | 80.53 | 26.78 | 75.12 | 2.29 |
| LZ4 decompress (ms) | 110.82 | **35.92** | 79.86 | 27.47 | 73.48 | 2.22 |
| XXH32 (ms) | 102.46 | **34.24** | 74.05 | 21.01 | 69.92 | 2.14 |
| XXH64 (ms) | 102.85 | **34.45** | 73.98 | 21.06 | 70.39 | 2.16 |
| XXH3-64 (ms) | 104.51 | **34.38** | 77.38 | 24.67 | 70.75 | 2.15 |
| XXH3-128 (ms) | 104.81 | **34.49** | 76.98 | 24.58 | 71.74 | 2.13 |
| SQLite 3.49.1 (ms) | 358.35 | **98.32** | FAIL | 55.45 | 237.37 | 3.36 |
| Dynamic C++ (ms) | 219.44 | **108.13** | 170.01 | 214.45 | 104.37 | 3.44 |
| Plugin `dlopen` (ms) | 104.03 | **35.02** | 74.29 | 20.94 | 71.67 | 2.11 |
| Dynamic `hello-stdio` (ms) | 88.19 | **32.67** | 59.41 | 18.49 | 60.67 | 1.98 |

Relative throughput ratios on K3 compare `craft64` (`Fresh / Reused`, or `Fresh` for CoreMark and NEON) against each reference (`> 1.00x` means `craft64` is faster):

| Workload (K3) | vs QEMU | vs box64 v0.4.5 | vs felix86 26.12 | % of Native |
| --- | ---: | ---: | ---: | ---: |
| CoreMark | **4.167x** | **1.016x** | **1.364x** | **75.0%** |
| Embench (19, `GSF=100`) | **2.987x** / **4.774x** | 0.667x / **1.066x** | **1.049x** / **1.676x** | 41.0% / **65.5%** |
| NEON `guest-long` | **6.585x** | - | - | **47.4%** |
| NEON `guest-steady` | **10.167x** | - | - | **55.3%** |
| Embench (19, `GSF=1`) | 0.716x / **1.834x** | 0.250x / 0.640x | 0.682x / **1.748x** | 3.2% / 8.3% |
| Lua 5.4.8 | 0.941x / **2.859x** | 0.178x / 0.542x | 0.666x / **2.025x** | 1.9% / 5.9% |
| LZ4 compress | 0.717x / **2.199x** | 0.239x / 0.731x | 0.669x / **2.051x** | 2.0% / 6.3% |
| LZ4 decompress | 0.721x / **2.223x** | 0.248x / 0.765x | 0.663x / **2.046x** | 2.0% / 6.2% |
| XXH32 | 0.723x / **2.163x** | 0.205x / 0.614x | 0.682x / **2.042x** | 2.1% / 6.2% |
| XXH64 | 0.719x / **2.147x** | 0.205x / 0.611x | 0.684x / **2.043x** | 2.1% / 6.3% |
| XXH3-64 | 0.740x / **2.251x** | 0.236x / 0.718x | 0.677x / **2.058x** | 2.1% / 6.3% |
| XXH3-128 | 0.734x / **2.232x** | 0.235x / 0.713x | 0.684x / **2.080x** | 2.0% / 6.2% |
| SQLite 3.49.1 | - | 0.155x / 0.564x | 0.662x / **2.414x** | 0.9% / 3.4% |
| Dynamic C++ | 0.775x / **1.572x** | 0.977x / **1.983x** | 0.476x / 0.965x | 1.6% / 3.2% |
| Plugin `dlopen` | 0.714x / **2.121x** | 0.201x / 0.598x | 0.689x / **2.047x** | 2.0% / 6.0% |
| Dynamic `hello-stdio` | 0.674x / **1.818x** | 0.210x / 0.566x | 0.688x / **1.857x** | 2.2% / 6.1% |

### Sustained steady-state applications

Sustained workloads amortize dynamic-linker startup and on-demand JIT compilation, isolating steady-state translated code quality (milliseconds, lower is better):

| Steady-state workload (single core) | `craft64` Fresh | `craft64` Reused | QEMU 10.2.1 | box64 v0.4.5 | felix86 26.12 | Native RV64 | Reused vs QEMU | Reused vs box64 / felix86 | % of Native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Lua steady (1.5M calls / 512 closures) | 849.01 | **719.59** | 6,138.60 | 710.49 | 669.17 | 191.02 | **8.531x** | 0.987x / 0.930x | **26.5%** |
| LZ4 steady (4 MiB x 24 comp+decomp) | 567.82 | **501.20** | 2,081.98 | 417.83 | 415.09 | 583.93* | **4.154x** | 0.834x / 0.828x | **116.5%*** |
| XXH64 steady (128 x 4 MiB chained) | 185.71 | **126.28** | 248.26 | 119.55 | 169.95 | 106.62 | **1.966x** | 0.947x / **1.346x** | **84.4%** |

`*` On `lz4_bench`, `craft64` (`501.20 ms`) exceeds the scalar RV64 `-O2` control (`583.93 ms`) because the AArch64 guest delegates bulk `memcpy`/`memmove` via native `libc` thunks into RVV-accelerated host glibc while the translated inner loop matches RV64 scalar throughput.

### Embench-IoT `GSF=100` per-workload breakdown (SpacemiT K3 & K1)

All 19 programs passed self-checks across all five engines (`ms`, lower is better). Even cold (`Fresh`, zero disk cache), `craft64` beats both QEMU and `felix86` on both boards (`153.17` vs `160.67 ms` on K3; `448.42` vs `458.85 ms` on K1), and in reused execution surpasses `box64`, `felix86`, and QEMU on both K3 (**95.85 ms**, **4.77x** QEMU, **1.07x** `box64`, **1.68x** `felix86`, **65.5%** native) and K1 (**302.84 ms**, **4.25x** QEMU, **1.02x** `box64`, **1.52x** `felix86`, **55.5%** native):

| Workload (`GSF=100`, K3, ms) | `craft64` Fresh | `craft64` Reused | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | Reused vs QEMU | Reused vs box64 | % of Native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| aha-mont64 | 137.00 | **84.81** | 280.77 | 70.85 | 137.26 | 46.91 | 3.311x | 0.84x | 55.3% |
| crc32 | 130.25 | **78.42** | 765.90 | 179.62 | 299.37 | 81.16 | 9.767x | **2.29x** | **103.5%** |
| depthconv | 144.66 | **93.57** | 308.79 | 85.04 | 147.04 | 57.89 | 3.300x | 0.91x | 61.9% |
| edn | 137.36 | **82.61** | 325.52 | 94.45 | 142.81 | 50.57 | 3.940x | **1.14x** | 61.2% |
| huffbench | 140.44 | **85.35** | 410.20 | 88.79 | 133.62 | 83.72 | 4.806x | **1.04x** | 98.1% |
| matmult-int | 118.13 | **65.54** | 438.46 | 52.41 | 115.45 | 45.05 | 6.690x | 0.80x | 68.7% |
| md5sum | 119.57 | **65.99** | 383.52 | 90.32 | 130.60 | 50.67 | 5.812x | **1.37x** | 76.8% |
| nettle-aes | 138.67 | **83.15** | 244.61 | 84.70 | 119.12 | 63.19 | 2.942x | **1.02x** | 76.0% |
| nettle-sha256 | 130.74 | **75.68** | 252.72 | 83.35 | 140.01 | 66.91 | 3.339x | **1.10x** | 88.4% |
| nsichneu | 230.66 | **159.61** | 2,667.20 | 142.20 | 275.11 | 77.88 | 16.711x | 0.89x | 48.8% |
| picojpeg | 169.55 | **108.61** | 377.24 | 136.00 | 175.37 | 57.61 | 3.473x | **1.25x** | 53.0% |
| qrduino | 211.64 | **144.68** | 373.25 | 173.92 | 202.90 | 93.80 | 2.580x | **1.20x** | 64.8% |
| sglib-combined | 227.58 | **168.89** | 569.12 | 153.17 | 209.21 | 96.34 | 3.370x | 0.91x | 57.0% |
| slre | 183.65 | **128.07** | 753.63 | 115.11 | 172.34 | 56.96 | 5.885x | 0.90x | 44.5% |
| statemate | 149.90 | **95.31** | 421.11 | 105.16 | 153.87 | 64.21 | 4.418x | **1.10x** | 67.4% |
| tarfind | 103.08 | **51.02** | 522.47 | 61.15 | 118.96 | 43.71 | 10.240x | **1.20x** | 85.7% |
| ud | 155.84 | **102.46** | 370.04 | 89.50 | 147.73 | 51.32 | 3.612x | 0.87x | 50.1% |
| wikisort | 127.50 | **72.71** | 787.48 | 90.65 | 159.63 | 37.29 | 10.830x | **1.25x** | 51.3% |
| xgboost | 243.61 | **190.48** | 371.26 | 161.72 | 185.09 | 128.27 | 1.949x | 0.85x | 67.3% |
| **Geomean (K3)** | **153.17** | **95.85** | **457.55** | **102.22** | **160.67** | **62.76** | **4.774x** | **1.07x** | **65.5%** |
| **Geomean (K1)** | **448.42** | **302.84** | **1,286.26** | **309.41** | **458.85** | **167.93** | **4.247x** | **1.02x** | **55.5%** |

### Single-player games

`craft64`, `box64`, `felix86`, and native RV64 matched pixel-for-pixel on DOOM E1M6 (`final=f31f076d9481` across all 38.4M RGBA pixels) and node-for-node on Vice 1.1 (`4,085,603` leaves, `bestmove f1b5`). Board QEMU `10.2.1` diverged on DOOM E1M6 (`final=35e17c625924`).

| Game workload (single core) | Metric | `craft64` | QEMU 10.2.1 | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| DOOM E1M6 (600f, render) | FPS | **376.36** | 127.20* | 409.94 | 412.14 | 793.01 | **2.959x** | 0.918x / 0.913x | **47.5%** |
| DOOM E1M6 (600f, verified incl. SHA-256) | FPS | **154.62** | 65.34* | 200.37 | 177.93 | 253.98 | **2.366x** | 0.772x / 0.869x | **60.9%** |
| Headless DOOM `demo1` (210f, fresh) | FPS | **406.32** | 193.80 | 810.78 | 529.99 | 1,554.62 | **2.097x** | 0.501x / 0.767x | 26.1% |
| Headless DOOM `demo1` (210f, reused) | FPS | **645.79** | 193.80 | 810.78 | 529.99 | 1,554.62 | **3.332x** | 0.797x / **1.218x** | **41.5%** |
| Vice 1.1 `long` (`perft d4`) | Mnps | **2.080** | 0.748 | 3.152 | 2.707 | 5.390 | **2.781x** | 0.660x / 0.768x | **38.6%** |
| Vice 1.1 `long` (`search d6`) | Mnps | **0.623** | 0.272 | 0.977 | 0.928 | 1.583 | **2.290x** | 0.638x / 0.671x | **39.4%** |
| Vice 1.1 `long` (total wall) | ms | **3,292.0** | 8,327.5 | 2,097.8 | 2,401.3 | 1,238.4 | **2.530x** | 0.637x / 0.729x | **37.6%** |

`*` Board QEMU `10.2.1` rendered divergent E1M6 pixels on RV64; `craft64`, `box64`, and `felix86` matched native RV64 across all 38.4M RGBA pixels.

### Multithreading and IPC scaling (8 cores, SpacemiT K3 & K1)

All five engines execute binaries compiled with identical GCC `-std=c11 -O2` scalar flags (`--desktop` for `craft64`; `QEMU_LD_PREFIX` set for QEMU IPC self-exec; 3-trial medians). All runs produced bit-identical checksums (`792e403d0aa8d949` compute, `293be39822e8e425` pipe, `68372d0af654e275` epoll).

SpacemiT K3 (8x X100, CPUs 0-7):

| Workload (`tests/mt`, `tests/ipc`, K3) | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `mt` steady compute 1T (2B iters) | Mop/s | **480.20** | 217.47 | 405.04 | 344.67 | 503.72 | **2.21x** | **1.19x** / **1.39x** | **95.3%** |
| `mt` steady compute 2T (2B iters) | Mop/s | **958.35** | 434.13 | 802.69 | 689.17 | 1,007.47 | **2.21x** | **1.19x** / **1.39x** | **95.1%** |
| `mt` steady compute 4T (2B iters) | Mop/s | **1,901.47** | 865.23 | 1,615.91 | 1,373.28 | 2,015.10 | **2.20x** | **1.18x** / **1.38x** | **94.4%** |
| `mt` steady compute 8T (2B iters) | Mop/s | **3,555.55** | 1,665.07 | 3,076.00 | 2,689.68 | 3,924.69 | **2.14x** | **1.16x** / **1.32x** | **90.6%** |
| `mt` atomic (`fetch_add` + CAS) 1T | Mop/s | **56.70** | 9.78 | 26.30 | 24.41 | 84.62 | **5.80x** | **2.16x** / **2.32x** | **67.0%** |
| `mt` atomic (`fetch_add` + CAS) 2T | Mop/s | **7.78** | 5.58 | 7.15 | 13.79 | 24.74 | **1.39x** | **1.09x** / 0.56x | 31.4% |
| `mt` atomic (`fetch_add` + CAS) 4T | Mop/s | **13.16** | 5.68 | 6.07 | 10.41 | 15.68 | **2.32x** | **2.17x** / **1.26x** | **83.9%** |
| `mt` atomic (`fetch_add` + CAS) 8T | Mop/s | **7.95** | 5.23 | 5.43 | 6.80 | 13.13 | **1.52x** | **1.46x** / **1.17x** | **60.5%** |
| `mt` mutex + condvar ping-pong (2T, 5k) | kop/s | **103.00** | 6.58 | 146.10 | 105.56 | 183.61 | **15.65x** | 0.70x / 0.98x | **56.1%** |
| `ipc` `pipe2` + `fork` (8 MiB) | MiB/s | **341.92** | 145.43 | 338.28 | 313.99 | 432.15 | **2.35x** | **1.01x** / **1.09x** | **79.1%** |
| `ipc` `socketpair` + `epoll` + `eventfd` (4k) | kop/s | **42.40** | 28.67 | 45.39 | 42.93 | 49.14 | **1.48x** | 0.93x / 0.99x | **86.3%** |
| `ipc` `fork` + `dup3` + `execve` (10x) | op/s | **51.87** | 12.97 | 49.37 | 16.09 | 885.61 | **4.00x** | **1.05x** / **3.22x** | 5.9% |

SpacemiT K1 (8x X60, CPUs 0-7):

| Workload (`tests/mt`, `tests/ipc`, K1) | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `mt` steady compute 1T (2B iters) | Mop/s | **69.18** | 39.77 | 61.24 | 58.92 | 69.24 | **1.74x** | **1.13x** / **1.17x** | **99.9%** |
| `mt` steady compute 2T (2B iters) | Mop/s | **138.30** | 79.54 | 122.39 | 117.85 | 138.22 | **1.74x** | **1.13x** / **1.17x** | **100.1%** |
| `mt` steady compute 4T (2B iters) | Mop/s | **275.62** | 158.29 | 244.64 | 234.66 | 276.84 | **1.74x** | **1.13x** / **1.17x** | **99.6%** |
| `mt` steady compute 8T (2B iters) | Mop/s | **491.27** | 282.08 | 444.70 | 422.68 | 504.14 | **1.74x** | **1.10x** / **1.16x** | **97.4%** |
| `mt` atomic (`fetch_add` + CAS) 1T / 2T | Mop/s | **33.08 / 9.60** | 3.89 / 2.94 | 36.76 / 6.02 | 15.36 / 10.12 | 95.05 / 24.50 | **8.50x / 3.27x** | 0.90x / **1.59x** | 34.8% / 39.2% |
| `mt` mutex + condvar ping-pong (2T, 5k) | kop/s | **49.91** | 1.56 | 57.73 | 45.71 | 63.10 | **31.99x** | 0.86x / **1.09x** | **79.1%** |
| `ipc` `pipe2` + `fork` (8 MiB) | MiB/s | **133.57** | 40.29 | 82.55 | 84.30 | 181.82 | **3.32x** | **1.62x** / **1.58x** | **73.5%** |
| `ipc` `socketpair` + `epoll` + `eventfd` (4k) | kop/s | **13.45** | 11.04 | 17.11 | 15.50 | 23.41 | **1.22x** | 0.79x / 0.87x | 57.5% |
| `ipc` `fork` + `dup3` + `execve` (10x) | op/s | **18.51** | 6.25 | 18.63 | 7.01 | 345.41 | **2.96x** | 0.99x / **2.64x** | 5.4% |

With asynchronous `SIGURG`-driven single-instruction loop preemption (`C64_ASYNC_IRQ`), 64-byte hot loop alignment, `MUL` destination coalescing, CoW JIT arena inheritance + direct `_exit` for forked children, dynamic `512`-set growing block caches with O(1) lazy per-slab rebind and 64-byte `table_pages` filtering across `execve`, and inline host `rseq` CPU reads, `craft64` reaches **90.6%-95.3%** of native RV64 across 1T-8T compute on K3 (**97.4%-100.1%** on K1), leads both `box64` and `felix86` on 1T-8T compute and `pipe2`+`fork` on both boards, and surpasses both on `fork`+`execve` on K3 (**51.87 op/s**, **1.05x** `box64`, **3.22x** `felix86`).

### Syscalls, vDSO and host-library thunks (8 cores, SpacemiT K3 & K1)

Measured across 8 cores (CPUs 0-7) using [tests/sysperf](../../tests/sysperf/Makefile) (3-trial medians; `--desktop` for `craft64`; identical Ubuntu 24.04 x86-64 shared libraries supplied to `box64` and `felix86`). All 15 workloads produced bit-identical checksums across all five engines (`ms`, lower is better).

SpacemiT K3 (8x X100, CPUs 0-7):

| Workload (`tests/sysperf`, K3) | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `fork_child_libc` (`memcpy`/`memcmp`/`memset`/`strlen`) | **84.73** | 2,361.06 | 93.96 | 111.54 | 94.22 | **27.87x** | **1.11x** / **1.32x** | **111.2%** |
| `mt_memcpy_bounded` (MT + signal handler `memcpy`) | **20.05** | 63.15 | 18.37 | 19.86 | 16.54 | **3.15x** | 0.92x / 0.99x | **82.5%** |
| `mt_futex_pingpong` (2T raw `SYS_futex`, 10k) | **77.14** | 190.57 | 80.03 | 128.79 | 158.52 | **2.47x** | **1.04x** / **1.67x** | **205.5%** |
| `mt_futex_sig_contend` (4T barrier + `SIGUSR1` + clock) | **39.15** | 3,580.56 | 22.22 | 34.72 | 19.12 | **91.46x** | 0.57x / 0.89x | 48.8% |
| `fork_shm_epoll_ipc` (`fork` + `memfd` `MAP_SHARED` + `epoll`)* | **67.52** | 284.22 | 56.16 | 60.64 | 53.22 | **4.21x** | 0.83x / 0.90x | **78.8%** |
| `clock_gettime_libc` (200k glibc calls, vDSO thunk) | **16.97** | 604.63 | 15.50 | 110.04 | 9.11 | **35.63x** | 0.91x / **6.48x** | **53.7%** |
| `clock_gettime_sys` (100k raw `svc #0`) | **24.61** | 81.89 | 48.16 | 52.99 | 38.92 | **3.33x** | **1.96x** / **2.15x** | **158.1%** |
| `file_io_zero_copy` (256 MiB Direct-VA `pwrite`/`pread`) | **46.52** | 66.08 | 45.23 | 45.22 | 44.88 | **1.42x** | 0.97x / 0.97x | **96.5%** |
| `libz_crc32` (`libz.so.1` `crc32`, 16 MiB) | **12.50** | 531.53 | 12.40 | 16.46 | 12.41 | **42.52x** | 0.99x / **1.32x** | **99.3%** |
| `libz_comp_uncomp` (`libz.so.1` `compress2`+`uncompress`, 12x512 KiB) | **222.48** | 5,734.67 | 221.41 | 501.40 | 220.85 | **25.78x** | **1.00x** / **2.25x** | **99.3%** |
| `libzstd_comp_dec` (`libzstd.so.1` `ZSTD_compress`/`decompress`, 20x512 KiB) | **118.65** | 11,749.36 | 112.91 | 168.73 | 110.14 | **99.03x** | 0.95x / **1.42x** | **92.8%** |
| `libcrypto_sha256` (`libcrypto.so.3` `SHA256`, 16 MiB) | **11.79** | 1,687.36 | 11.90 | 135.13 | 11.63 | **143.12x** | **1.01x** / **11.46x** | **98.6%** |
| `libcrypto_aes256` (`libcrypto.so.3` `AES-256-CBC`, 8 MiB) | **96.23** | 6,703.68 | 90.90 | 78.45 | 89.67 | **69.66x** | 0.94x / 0.82x | **93.2%** |
| `libpixman_fill_blt` (`libpixman-1.so.0` `fill`+`blt`, 80x1080p) | **165.64** | 928.96 | 160.85 | 157.48 | 157.48 | **5.61x** | 0.97x / 0.95x | **95.1%** |
| `libm_transcendental` (100k `sin`+`cos`+`exp`+`log`+`pow`) | **48.00** | 2,168.90 | 53.93 | 68.14 | 18.46 | **45.19x** | **1.12x** / **1.42x** | 38.5% |
| **Total (K3, all 15)** | **1,051.98** | **36,736.62** | **1,043.93** | **1,689.59** | **1,055.17** | **34.92x** | 0.99x / **1.61x** | **100.3%** |
| **Total (K1, all 15)** | **5,896.19** | **120,067.13** | **5,904.31** | **8,372.22** | **5,535.91** | **20.36x** | **1.00x** / **1.42x** | **93.9%** |

`*` `fork_shm_epoll_ipc` uses `memfd_create` + `MAP_SHARED` identically across all five engines. On K1, `craft64` (`5,896.19 ms`) beats `box64` (`5,904.31 ms`), `felix86` (`8,372.22 ms`, **1.42x**), and QEMU (`120,067.13 ms`, **20.36x**), reaching **93.9%** of native RV64 (`5,535.91 ms`), with notable wins on `mt_futex_pingpong` (`152.04` vs `227.22 ms` `box64`), `clock_gettime_sys` (`55.61` vs `82.16 ms`), `libm_transcendental` (`85.31` vs `142.66 ms`), and `mt_memcpy_bounded` (`91.29` vs `97.44 ms`, **99.0%** native).

### Desktop ARM64 applications

Evaluated on the reference SpacemiT K3 X11 desktop (`1920x1080`) with the Ubuntu 24.04 ARM64 desktop sysroot, 32 GiB Direct-VA aperture with lightweight `direct_only` anonymous and demand-paged `MAP_PRIVATE` ELF pages (including `.bss` tails and `SEEK_DATA`/`SEEK_HOLE` sparse fork copies), per-thread 4,096-entry inline `hi_tlb` for >1 TiB high-VA V8/FEX arenas, per-thread lock-free asymmetric `exec_gate`, AArch64 ARMv8.0-8.5 extensions (`AT_HWCAP=0x0810a983`, `AT_HWCAP2=0x80`), multithreaded superblocks + 65,536-slot XOR-folded chain table + RVV 1.0 vector loop register pinning, zero-invalidation non-overlapping `PROT_EXEC` mapping with bloom-filtered `c64_chain_sync` and `c64_vm_map_shared`, compact `160 B` block metadata and `80 B` link cells, `16 KiB` packed `local_tlb`, `32 MiB` `mmap`-slab translation memo with zero-CoW `MADV_DONTNEED`/`munmap` fork reset, tiered `1 MiB` main / `256 KiB` worker executable arenas with 1-bit set-CLOCK and Probation-CLOCK epoch GC, lock-free IFUNC/thunk bloom filters, compact 4,096-bucket helper classification, stop-the-world-free Direct-VA `madvise` hole-punching, direct zero-copy `fast_direct_ptr` syscall I/O, expanded native Linux syscall forwarding + in-dispatch fast paths (`FUTEX_WAIT`/`futex_waitv`/`epoll_pwait`/`ppoll`/Direct-VA `read`/`write`/`sendto`/`recvfrom`/`close`/hot `ioctl`/`*sockopt`), `openat2` (`RESOLVE_IN_ROOT`/`RESOLVE_BENEATH`), direct FP-register `libm` trampolines, zero-copy `sendmsg`/`recvmsg`/`readv`/`writev` IPC, and full V8 JIT enabled:

| Application | Verified milestone | Measured results |
| --- | --- | --- |
| Steam Client (ARM64) | Logged-in interactive Steam UI (13-14 live pages: Store, Library, Friends List, menus) & native window dragging | Cold launch maps the logged-in `1280x800` main Steam window in **70.2 s**, total steady footprint **3.46 GiB PSS / 5.40 GiB RSS** across 10 processes (idle zygote `88 MiB` PSS - **-66.9% PSS** vs `10.46 GiB` prior), warmed CDP `Runtime.evaluate` RTT **4.0-9.0 ms** median (**11.3 ms** p95), **60 FPS VSync (`16.7 ms` median `rAF`)**, Skia Canvas 2D 10x alpha-blend (`700x500`) **55-61 ms** warmed, zero crashes / zero `Tab Killed`, and native titlebar dragging via [craft64-wm-decor](../../tools/desktop/craft64-wm-decor) + Openbox `<decor>yes</decor>` rules. |
| Stardew Valley (`AppID 413150`, via unmodified Steam + `FEX-Emu`) | Fullscreen `1920x1080` OpenGL game window launched via Steam's unmodified ARM64 runtime pipeline | Launched directly via `craft64-steam "steam://rungameid/413150"` through Valve's unmodified `steam-launch-wrapper` -> `pw-audio-namespace` -> `reaper` -> `fex-compat-tool` -> `SteamLinuxRuntime_soldier` (`pressure-vessel-arm64` + `srt-bwrap` + `pv-adverb` container re-exec) -> `FEX-Emu` -> x86-64 `.NET 6` + `MonoGame` + `SDL2` + `llvmpipe` OpenGL + PipeWire/OpenAL audio + live Steamworks IPC. Completed `fossilize_replay` (3 s), `SaveGame` `XmlSerializer`, and `Game1.LoadContent()`, rendering the `1920x1080` fullscreen `Developed by ConcernedApe` splash, title screen, custom cursor, and audio/fullscreen UI icons with zero `SIGILL` and zero `craft64` crashes. |
| WPS Office / Writer (ARM64) | Login-free WPS Writer desktop editor window (`1920x1050`) & EULA dialog | Cold launch maps the first window (`524x317`) in **8.96 s** (`10.51 s` with `WPS_APP=wps`), opens the `1920x1050` WPS Office / Writer editor workspace (`1.87 GiB` steady Writer RSS), and supports native titlebar dragging with zero crashes and zero `SIGILL`. |
| EasyEDA Pro 4.1.126 (ARM64) | Desktop IDE (`Start Page`, toolbar, libraries, Service Worker + 3 Web Workers) & live WebGL GPU acceleration | Electron `36.3.1` / Chromium `136` (V8 >1 TiB sandbox via per-thread 4,096-entry inline `hi_tlb`, high-VA-safe `libpixman` host thunks, `sendmmsg`/`recvmmsg` DNS, BoringSSL `ADC`/`SBC` JIT lowering cutting `tls.createSecureContext()` **17.8x** to **508 ms**): in software mode, splash mapped in **91.6 s**, main `1280x720` editor + CDP ready in **113.7-116.5 s**, **7.05 GiB** RSS across 8 processes, **5.2-7.6 ms** median CDP RTT (**8.0 ms** p95), **60.0 FPS VSync (`16.68 ms`)**, **9.43 ms** 2D canvas 10x alpha-blend (`700x500`); in hardware GPU mode (`CRAFT64_GPU_MODE=virgl`, `EASYEDA_GPU=1`), Chromium's GPU process renders live `1920x1050` UI and WebGL via **`ANGLE (Mesa, virgl (PowerVR B-Series BXM-4-64), OpenGL 3.3)`** (**4.83 ms** for 60 offscreen `800x600 x 200 tris` WebGL frames, exact pixel `(51,204,128,255)`) while reducing total footprint to **4.40 GiB RSS** (**-37.6%**). |
| WeChat / Weixin (ARM64) | Visible `280x380` login / QR window | Cold launch maps window, paints UI, and renders a scannable login QR without crashes (see account-ban risk notice in [app/weixin.md](../../app/weixin.md)). |

### Hardware GPU acceleration

Evaluated on the reference SpacemiT K3 RV64 board (PowerVR B-Series BXM-4-64, native EGL 1.5 + OpenGL ES 3.2) over X11 (`800x600 x 200` shaded triangles per frame, pixel-verified readback):

- **Route 1 (Host EGL 1.5 + GLES 3.2 Thunk)**: [graphics_thunk.c](../../src/bridge/graphics/graphics_thunk.c) bridges **59 EGL 1.5** and **312 GL/GLES 3.0-3.2** symbols via dynamic `dlopen`, with X11 `Display*` bridging, automatic virtual-X11 Pbuffer-to-`XPutImage` presentation on TigerVNC, high-VA (`> 1 TiB`) bounce buffers, and zero-copy `glMapBufferRange` host-buffer mapping (`c64_vm_map_host_buffer`).
- **Route 2 (Mesa `virpipe` / `virgl_test_server` Unix-Socket Passthrough)**: [craft64-virgl-server](../../tools/desktop/craft64-virgl-server) serves native RV64 `virgl_test_server` over `/tmp/.virgl_test` backed by surfaceless PowerVR EGL/GLES 3.2, allowing both ARM64 `desktop-rootfs` and x86-64 `fex-mesa` (Ubuntu 24.04 `noble-updates` Mesa `25.2.8` `virpipe`) to stream OpenGL 3.3 and GLES 3.2 commands directly to the host GPU.

| Graphics path (`800x600 x 200` tris) | API / Renderer | Measured throughput | Frame time | Speedup vs `llvmpipe` |
| --- | --- | ---: | ---: | ---: |
| **Route 1: ARM64 `craft64` -> Host EGL/GLES3 Thunk** | EGL 1.5 / GLES 3.2 (`PowerVR B-Series BXM-4-64`), `glMapBufferRange` + `>1 TiB` texture upload | **111.0 FPS** (60f in `540.5 ms`) | **9.01 ms/f** | **405x** |
| **Route 2A: ARM64 `craft64` -> Mesa `25.2.8` `virpipe`** (GLX steady) | OpenGL 3.3 (`virgl (PowerVR B-Series BXM-4-64)`) | **79.8 FPS** (30f in `375.9 ms`, 94.9% of native RV64 `virpipe` `84.1 FPS`) | **12.53 ms/f** | **~290x** |
| **Route 2A: ARM64 `craft64` -> Mesa `25.2.8` `virpipe`** (GLES3) | EGL 1.5 / GLES 3.2 (`virgl (PowerVR B-Series BXM-4-64)`) | **51.1 FPS** (60f in `1,173.6 ms`) | **19.56 ms/f** | **186x** |
| **Route 2B: x86-64 -> `FEX-Emu` -> `craft64` -> `fex-mesa` `25.2.8` `virpipe`** | OpenGL 3.3 (`virgl (PowerVR B-Series BXM-4-64)`), double-translated | **11.2 FPS** (30f steady in `2,671.7 ms`, 2f warmup `10.22 s`) | **89.06 ms/f** | **>400x*** |
| Baseline: ARM64 `craft64` -> Mesa `llvmpipe` (`LP_NUM_THREADS=4`) | EGL / GLES 3.2 (`llvmpipe`) | `0.27 FPS` (5f in `18,224.5 ms`) | `3,644.9 ms/f` | `1.0x` |
| Baseline: x86-64 -> `FEX-Emu` -> `craft64` -> `fex-mesa` `llvmpipe` | OpenGL 3.3 (`llvmpipe`), double-translated | `< 0.03 FPS` (timed out at `>180 s` on 2+3 frames) | `>36,000 ms/f` | - |
| Control: Native RV64 -> Mesa `virpipe` vs `llvmpipe` | OpenGL 3.3 (`virgl` vs `llvmpipe`) | `84.1 FPS` vs `6.5 FPS` (`12.95x`) | `11.89 ms/f` | - |

`*` On double-translated x86-64 OpenGL (`FEX-Emu` under `craft64`), `fex-mesa` `llvmpipe` exceeded `180 s` without completing 5 frames due to double-translated LLVM shader compilation, whereas Route 2B `virpipe` completed 2 warmup + 30 steady frames in `12.9 s` total (`11.2 FPS` steady-state, exact pixel readback `(83,102,147,255)`).

### Hardware counter and hotspot profile

User-space PMU counters (`perf stat -e cycles:u,instructions:u,branches:u,branch-misses:u,L1-icache-load-misses:u,L1-dcache-load-misses:u`) and CPU-clock sampling (`perf record -e cpu-clock:u -F 199` with `CRAFT64_JIT_PERF_MAP=1`) pinned to a single X100 core quantify where cycles go in steady-state execution:

| Workload (single core) | Cycles | Retired insns | IPC | Branch miss | L1I MPKI | L1D MPKI | Sampled execution split |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| CoreMark `craft64` (110k iters) | `30.47B` | `72.77B` | **2.39** | **0.36%** | **0.06** | **0.10** | ~100% JIT RX (`memfd:craft64-rx`), ~0% compiler/runtime |
| CoreMark native RV64 (180k iters) | `31.42B` | `64.63B` | 2.06 | 0.44% | 0.001 | 0.03 | 100% native ELF (`359.0k` insns/iter vs `661.5k` JIT = `1.84x`) |
| Lua steady `craft64` (1.5M calls) | `2.13B` | `3.09B` | **1.45** | **1.49%** | 0.98 | 1.47 | ~90% JIT RX, ~9.8% one-time cold JIT (`c64_jit_lower` 4.9%, `rv_allocate`/`coalesce`/`install` 4.9%) |
| DOOM E1M6 `craft64` (600f verified) | `10.06B` | `24.58B` | **2.44** | **1.10%** | 0.43 | 0.81 | Sustained translated rendering + in-guest SHA-256 verification |

On CoreMark, `craft64` achieves higher IPC (**2.39** vs `2.06` native) and lower branch-miss rate (**0.36%** vs `0.44%`) with negligible L1I/L1D miss rates (`0.06` / `0.10` MPKI), isolating the remaining gap to native RV64 directly to dynamic instruction count (`1.84x` host instructions per iteration).

## Bottleneck analysis and optimization targets

Across both SpacemiT K3 (`X100`) and SpacemiT K1 (`X60`), native PGO+LTO `craft64` surpasses QEMU, `box64 v0.4.5`, and `felix86 26.12` on CoreMark (**10,304.45** on K3 / **3,577.70** on K1), Embench-IoT `GSF=100` reused (**95.85 ms** on K3 / **302.84 ms** on K1), 1T-8T multithreaded compute (**3,555.55 Mop/s** = **90.6%** native on K3; **491.27 Mop/s** = **97.4%** native on K1), `pipe2` + `fork` (**341.92 MiB/s** on K3 / **133.57 MiB/s** on K1), K3 `fork` + `execve` (**51.87 op/s**), and K1 `sysperf` total (**5,896.19 ms** = **93.9%** native; **1,051.98 ms** = **100.3%** native on K3). Remaining targets for further improvement:

1. **Short-process launch and dynamic-linker warmup (`Embench GSF=1`).** Dynamic `512`-set growing block caches, O(1) lazy per-slab rebind, 64-byte `table_pages` filtering, and Direct-VA aperture transfer across `execve` lifted K3 `fork`+`execve` **5.76x** (`9.01 -> 51.87 op/s`, surpassing `box64`), while cold single-process `Embench GSF=1` still pays first-run `ld-linux-aarch64.so.1` translation when `--artifact-cache` is off. A zero-copy `mmap`-backed AOT bundle index for system libraries can bring cold short-CLI startup closer to reused latency.
2. **Contended futex barrier & `epoll` round-trip (`mt_futex_sig_contend`, `ipc epoll`, `mt` ping-pong).** Inline host `rseq` CPU reads, lock-free `FUTEX_WAIT` registration, and zero-copy LP64 `epoll_pwait` lifted `ipc epoll` to `42.40 kop/s` (`86.3%` native) and `fork_shm_epoll_ipc` to `67.52 ms` (`78.8%` native). Reducing per-thread cold compilation overlap in `c64_memo` when 4+ worker threads start simultaneously and tightening contended mutex/condvar wakeup latency remain the top remaining MT/IPC targets.
3. **Scalar register allocation and superblock fusion (`CoreMark`, `Embench`, `Lua steady`).** `MUL` destination coalescing, 64-byte loop alignment, and RVA23 `Zicond` lowering lifted CoreMark to `10,304.45 iter/s` (`75.0%` native) on K3 and `3,577.70 iter/s` (`63.9%` native) on K1, and cut Embench `GSF=100` to `95.85 ms` (`65.5%` native) on K3 and `302.84 ms` (`55.5%` native) on K1. Further widening register allocation across multi-block loops and shortening indirect-branch dispatch can push steady-state scalar execution past `80%` of native.
4. **Double-translated FEX game startup latency and Vulkan (`Venus`) offload.** Both direct Host EGL 1.5 / GLES 3.2 thunking (`111.0 FPS`, `405x` vs `llvmpipe`) and Mesa `virpipe` / `virgl_test_server` passthrough (`79.8 FPS` ARM64, `11.2 FPS` double-translated x86-64, live WebGL in EasyEDA Pro) are active on PowerVR B-Series BXM-4-64. Next targets are accelerating FEX's AArch64 dynamic-code translation (`ic ivau` + high-VA TSO `LDAR`/`STLR` blocks) and enabling `virgl_test_server --venus` for hardware Vulkan passthrough via `libvulkan_virtio.so`.
