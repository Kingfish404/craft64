# Release benchmarks

The root `bench` target builds the optimized RVA23 release and records four JSON datasets under `build/bench/results/`. The default source-tree run uses a single allowed CPU, one compiler worker and QEMU RV64 with VLEN 256. The packaged benchmark scripts and the cross-translator suite runner execute directly on RV64 Linux. Record the runner, ISA, binary identity and measurement interval when quoting a result. [Measurement runner](../../tests/bench/measure.py) / [5-engine suite runner](../../tests/bench/rv64-suite.py) / [Reference testbed logs](rv64-kit.md)

| Suite / File | Samples and validation |
| --- | --- |
| CoreMark (`coremark.json`) | Official EEMBC Linux port, 2K performance seeds, three runs by default (`>= 10 s`, verified CRCs `e9f5/e714/1fd7/8e3a` and `Correct operation validated`). [Harness](../../tests/coremark/Makefile) |
| Embench-IoT (`embench.json`) | All 19 FOSSI hosted workloads, three samples each at `GSF=100` (with `GSF=1` available for smoke/startup checks). Every self-check must exit zero with empty output; reports per-workload medians and geometric mean. [Harness](../../tests/embench/Makefile) |
| UnixBench (`v6.0.1`) | Official 12-workload System Index (`dhry2reg`, `whetstone-double`, `execl`, `fstime`/`fsbuffer`/`fsdisk`, `pipe`, `context1`, `spawn`, `shell1`/`shell8`, `syscall`) compiled with identical `-O3 -ffast-math -std=gnu89` flags, reporting 1-copy and 8-copy `Common Binary Index (9)`, `Binary Index (10)` and `System Benchmarks Index (12)` against upstream SPARCstation 20-61 baselines. [Harness](../../tests/unixbench/Makefile) |
| Sustained apps & games | Open-source steady-state C/Lua workloads (Lua 5.4.8, LZ4 1.10.0, xxHash 0.8.3) plus DOOM (`doomgeneric` + Freedoom 0.13.0 E1M6 600 frames RGBA with rolling/final SHA-256) and Vice 1.1 bitboard chess (`perft d4` 4,085,603 leaves + `search d6` `bestmove f1b5`). [Apps](../../tests/apps/Makefile) / [Games](../../tests/games/Makefile) |
| NEON / RVV (`neon.json`) | `guest-long` (64 independent inputs x 1,024 dependent integer + FP rounds, exact 6,144-byte output `f51ca554fe0b`) and `guest-steady` (1.31M chained 128-bit operations, exact output `6110887f97b4`) compared against native RVV intrinsics. [Harness](../../tests/neon/Makefile) |
| Startup & AOT (`startup.json`) | Three independent private cache directories recording cold AOT build, fresh index hit, and reused executions (`--loader-repeat`), plus parallel ELF AOT preparation on Lua across 1 and 8 workers. [Loader spec](../specs/loader-aot.md) |
| Concurrency & host thunks | Targeted shared-memory pthread/atomic contention (`tests/mt`) and vDSO / `SYS_futex` / host-library thunk parity (`tests/sysperf`, covering dimensions outside multi-process UnixBench). [MT](../../tests/mt/Makefile) / [Sysperf](../../tests/sysperf/Makefile) |

The JSON metadata records the runner and CPU model, CPU affinity, host platform, governor when available, toolchain versions, workers, measurement start time and SHA-256 identities of the launcher, worker, libraries and workload inputs. Distributions report a median and median absolute deviation in the stated units. Hosted Embench latency includes process startup in the fresh series; the reused series takes the second internal `run_ns` (`--loader-repeat 2 --loader-timing`).

## Inputs and controls

CoreMark uses seed/list/matrix/state CRCs `e9f5/e714/1fd7/8e3a` (and final CRC `a14c` for a fixed 50,000-iteration run). The default iteration count of zero lets the upstream program calibrate itself to at least `COREMARK_MIN_SECONDS` (10 seconds floor). Embench uses identical architecture-specific builds of the same sources, hosted board routines, and scalar compilation flags (`-O2 -fno-tree-vectorize -fno-tree-slp-vectorize -fno-tree-loop-distribute-patterns -fno-builtin`, with `EMBENCH_GSF=100` for hardware runs). The NEON kernel's input generator, guest assembly, scalar equations and RVV intrinsics share an explicit result layout. [CoreMark pin and checks](../../tests/coremark/Makefile) / [Embench workload list](../../tests/embench/workloads.txt) / [Kernel inputs](../../tests/neon/inputs.h)

Use `BENCH_CPU`, `BENCH_WORKERS`, `COREMARK_RUNS`, `COREMARK_ITERATIONS`, `EMBENCH_RUNS`, `NEON_RUNS` and `STARTUP_RUNS` to control samples; `RESULTS_DIR` selects the JSON destination and `BENCH_TIMEOUT` sets the per-invocation ceiling. The default suite disables disk caching except in the startup series. For paired A/B comparisons of two binaries on a pinned CPU, use `tests/bench/measure.py ab` (`BASELINE_BIN`, `CANDIDATE_BIN`, `_ARGS`, `_LABEL`), which warms both binaries, alternates run order over six pairs by default, and verifies complete stdout.

## Compilation

The `compiler-throughput` target warms local pools with 1, 2 and 8 workers, submits 64 distinct frozen requests of 64 guest instructions per pool, waits for each artifact and hashes the result digests in request order over five rotated rounds. A mismatched digest fails the gate. [Compiler benchmark](../../tests/compiler/throughput.c)

On the reference 8-core RVA23 testbed (SpacemiT K3 `X100` at 2.4 GHz, all digests matched `3b6d58ca2bd3...`):

- **Pinned single core (CPU 6):** `10,220.4` (1w) / `10,238.9` (2w) / `10,158.8` (8w) artifacts/s.
- **Full 8-core cluster (CPUs 0-7):** **12,333.9** (1w) -> **23,980.7** (2w, `1.94x`) -> **63,485.0** artifacts/s (8w, **5.15x** scaling; `1.01 ms` per 64-block wave).

## Native RV64 performance

Measured across two physical RV64 Linux boards using the unified 5-engine harness (`./tests/bench/rv64-suite.py`):

- **SpacemiT K3 (`X100`)**: 8x X100 cores at 2.4 GHz (CPUs 0-7), RVA23 + RVV 1.0 `VLEN=256`, native GCC 15 release build (`-march=rv64gc_zba_zbb_zbs_zicond`), Linux `6.18.3`.
- **SpacemiT K1 (`X60`)**: 8x X60 cores at 1.6 GHz (CPUs 0-7), RVA22 + Zicond + RVV 1.0 `VLEN=256`, native GCC 13 release build (`-march=rv64gc_zba_zbb_zbs_zicond`), Linux `6.6`.

Single-core runs pin the launcher and all children to CPU 6 (`--single-cpu 6`) with one compiler worker (`--compiler-workers 1`). Multi-core runs use CPUs 0-7 (`--multi-cpus 0-7`). Cross-translator comparison targets:

- **`craft64`**: native release build (`--artifact-cache off` for `Fresh`, `--loader-repeat 2 --loader-timing` second run for `Reused`), executing AArch64 ELFs.
- **QEMU**: board `qemu-aarch64` (`10.2.1` / `11.1.1`), executing the identical AArch64 ELFs.
- **box64**: `Box64 riscv64 v0.4.5` with RV64 Dynarec (`BOX64_NOBANNER=1`), executing x86-64 ELFs compiled from identical upstream sources and flags against Ubuntu 24.04 glibc 2.39.
- **felix86**: `felix86 26.12` (release), executing the identical x86-64 ELFs against the same Ubuntu 24.04 x86-64 sysroot.
- **Native RV64 / RVV**: native RV64/RVV ELFs compiled from the identical sources.

Re-run the cross-translator suite on any RV64 board with `./tests/bench/rv64-suite.py --host <user@rv64-host> --suites coremark,unixbench,neon,mt,sysperf` (add `,embench` for the 19-workload Embench sweep; pass `--single-cpu` / `--multi-cpus` to override CPU pinning). [Hardware details and qualification](rv64-kit.md) / [Application inputs and hashes](../ecosystem.md)

### Multi-board summary

| Suite / Workload | Board | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 / RVV | vs QEMU | vs box64 | vs felix86 | % Native |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| CoreMark (2K, CPU 6) | K3 (`X100`) | iter/s ^ | **10,304.45** | 2,472.62 | 10,140.27 | 7,556.68 | 13,731.02 | **4.17x** | **1.02x** | **1.36x** | **75.0%** |
| CoreMark (2K, CPU 6) | K1 (`X60`) | iter/s ^ | **3,577.70** | 846.06 | 3,091.51 | 2,367.89 | 5,596.67 | **4.23x** | **1.16x** | **1.51x** | **63.9%** |
| Embench `GSF=100` (19, Reused) | K3 (`X100`) | ms v | **95.85** | 457.55 | 102.22 | 160.67 | 62.76 | **4.77x** | **1.07x** | **1.68x** | **65.5%** |
| Embench `GSF=100` (19, Reused) | K1 (`X60`) | ms v | **302.84** | 1,286.26 | 309.41 | 458.85 | 167.93 | **4.25x** | **1.02x** | **1.52x** | **55.5%** |
| UnixBench 1C Binary / System Index | K3 (`X100`) | index ^ | **220.5 / 148.2** | 164.0* / - | 278.8 / - | 233.4 / - | 702.8 / 620.5 | **1.66x*** | 0.79x | 0.94x | **31.4% / 23.9%** |
| UnixBench 8C Binary / System Index | K3 (`X100`) | index ^ | **1,247.6 / 844.7** | 1,014.1* / - | 1,746.4 / - | 1,145.0 / - | 4,194.2 / 3,742.8 | **1.56x*** | 0.71x | **1.09x** | **29.7% / 22.6%** |
| NEON `guest-long` / `steady` | K3 (`X100`) | ms v | **13.07 / 150.18** | 86.06 / 1,526.81 | - | - | 6.20 / 83.01 | **6.58x / 10.17x** | - | - | **47.4% / 55.3%** |
| NEON `guest-long` / `steady` | K1 (`X60`) | ms v | **32.35 / 295.07** | 224.56 / 3,926.45 | - | - | 15.81 / 191.13 | **6.94x / 13.31x** | - | - | **48.9% / 64.8%** |
| `mt` steady compute 8T | K3 (`X100`) | Mop/s ^ | **3,555.55** | 1,665.07 | 3,076.00 | 2,689.68 | 3,924.69 | **2.14x** | **1.16x** | **1.32x** | **90.6%** |
| `mt` steady compute 8T | K1 (`X60`) | Mop/s ^ | **491.27** | 282.08 | 444.70 | 422.68 | 504.14 | **1.74x** | **1.10x** | **1.16x** | **97.4%** |

`*` QEMU's UnixBench score and `vs QEMU` ratio compare the 9-test Common Binary Index (`272.7` vs `164.0` at 1C; `1,585.4` vs `1,014.1` at 8C).

### UnixBench System Index

Measured on the reference SpacemiT K3 (`8x X100` at 2.4 GHz) using [tests/unixbench](../../tests/unixbench/Makefile) (`kdlucas/byte-unixbench` `v6.0.1`, compiled for AArch64, x86-64, and native RV64 with identical `-O3 -ffast-math -std=gnu89` flags) at full official durations (`10 s` / `30 s` / `60 s`, `--artifact-cache off` and `--desktop` for `craft64`). Three geometric-mean indices (upstream SPARCstation 20-61 baselines, higher is better) are reported: **Common Binary Index (9 tests)** (all engines), **Binary Index (10 tests)** (`craft64`, `box64`, `felix86`, native), and **System Benchmarks Index (12 tests)** (`craft64`, native).

Why the reference translators cannot complete all 12 workloads under a fair cross-ISA setup (verified directly on the K3 testbed):

- **`qemu-aarch64` (`9/12`, skips `execl`, `shell1`, `shell8`)**: Stock user-mode `qemu-aarch64` (`10.2.1`, no `-execve` interception) forwards guest `execve()` calls directly to the host Linux kernel rather than re-entering `qemu-aarch64`. On `execl` (self-`execve`), this either fails with `ENOEXEC` on hosts without `binfmt_misc` or silently hands subsequent iterations off to whichever host `binfmt_misc` handler is registered (on the testbed, `craft64-aarch64`, which would measure `craft64` rather than QEMU). On `shell1`/`shell8` (`looper` -> `/bin/sh` -> `sort`/`od`/`grep`/`tee`/`wc`/`rm`), `QEMU_LD_PREFIX` only redirects dynamic libraries and does not virtualize `execve("/bin/sh")`, so `qemu-aarch64` falls through to the native RV64 host `/bin/sh` (`e_machine = EM_RISCV`, `uname -m = riscv64`) and native RV64 coreutils instead of translating AArch64 binaries.
- **`box64 v0.4.5` (`10/12`, passes `execl`, skips `shell1`, `shell8`)**: `box64` intercepts `execve()` for x86-64 ELFs (so `execl` stays inside `box64`), but operates directly on the host filesystem without a full guest rootfs path virtualizer. When `looper` runs `/bin/sh`, `box64` sees a native RV64 ELF and executes the host RV64 `/bin/sh` (`EM_RISCV`) and host RV64 coreutils natively (`BOX64_BASH` only covers `bash`, not `/bin/sh` and the full `sort`/`od`/`grep`/`tee`/`wc`/`rm` pipeline). Running `shell1`/`shell8` would therefore measure native RV64 utilities rather than x86-64 translation.
- **`felix86 26.12` (`10/12`, passes `execl`, skips `shell1`, `shell8`)**: `felix86` supports both `execve()` interception and a virtualized guest rootfs (`FELIX86_ROOTFS`), so `execl` runs under `felix86` and `/bin/sh` lookup is properly confined inside `FELIX86_ROOTFS`. However, the shared Ubuntu 24.04 x86-64 testbed sysroot used for `box64` and `felix86` is library-only (`lib/`, `lib64/`, `usr/lib/`) and contains no x86-64 `/bin/sh` or coreutils, so `looper` exits with `Command "/bin/sh" didn't exec` (`ENOENT`). `rv64-suite.py` detects `(X86_ROOTFS)/bin/sh` automatically and will run `shell1`/`shell8` on `felix86` if supplied a full x86-64 userland rootfs via `CRAFT64_X86_ROOTFS`.
- **`craft64` (`12/12`, full System Benchmarks Index)**: `--desktop --rootfs` virtualizes both `execve()` and filesystem paths inside the ARM64 Ubuntu 24.04 desktop rootfs, so `looper`, `/bin/sh` (`dash`), `sort`, `od`, `grep`, `tee`, `wc`, and `rm` all execute as translated AArch64 ELFs (`uname -m = aarch64`).

Single-copy (CPU 6):

| Workload (1C) | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Dhrystone 2 (`dhry2reg`) | lps | **6,171,944** | 1,694,658 | 7,073,892 | 8,018,558 | 20,829,783 | **3.64x** | 0.87x / 0.77x | 29.6% |
| Double-Precision Whetstone | MWIPS | **790.25** | 213.09 | 1,503.60 | 1,417.90 | 3,738.82 | **3.71x** | 0.53x / 0.56x | 21.1% |
| Execl Throughput (`execl`) | lps | **139.75** | - | 62.23 | 17.92 | 1,825.90 | - | **2.25x** / **7.80x** | 7.7% |
| File Copy 1024B (`fstime`) | KBps | **289,002** | 210,666 | 383,119 | 362,751 | 415,308 | **1.37x** | 0.75x / 0.80x | **69.6%** |
| File Copy 256B (`fsbuffer`) | KBps | **92,618** | 62,260 | 124,824 | 118,457 | 143,405 | **1.49x** | 0.74x / 0.78x | **64.6%** |
| File Copy 4096B (`fsdisk`) | KBps | **841,821** | 632,309 | 1,004,656 | 1,006,377 | 1,115,333 | **1.33x** | 0.84x / 0.84x | **75.5%** |
| Pipe Throughput (`pipe`) | lps | **445,594** | 308,134 | 673,469 | 608,914 | 773,964 | **1.45x** | 0.66x / 0.73x | **57.6%** |
| Pipe Context Switching (`context1`) | lps | **95,773** | 74,640 | 118,075 | 111,874 | 130,611 | **1.28x** | 0.81x / 0.86x | **73.3%** |
| Process Creation (`spawn`) | lps | **101.42** | 147.10 | 184.56 | 179.27 | 4,316.63 | 0.69x | 0.55x / 0.57x | 2.3% |
| Shell Scripts 1 (`shell1`) | lpm | **92.22** | - | - | - | 1,438.13 | - | - | 6.4% |
| Shell Scripts 8 (`shell8`) | lpm | **11.43** | - | - | - | 195.94 | - | - | 5.8% |
| System Call Overhead (`syscall`) | lps | **402,547** | 194,869 | 600,153 | 440,472 | 704,118 | **2.07x** | 0.67x / 0.91x | **57.2%** |
| **Common Binary Index (9 tests)** | index | **272.7** | **164.0** | **387.3** | **365.1** | **743.3** | **1.66x** | 0.70x / 0.75x | **36.7%** |
| **Binary Index (10 tests)** | index | **220.5** | - | **278.8** | **233.4** | **702.8** | - | 0.79x / 0.94x | **31.4%** |
| **System Benchmarks Index (12 tests)** | index | **148.2** | - | - | - | **620.5** | - | - | **23.9%** |

Eight-copy (CPUs 0-7):

| Workload (8C) | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Dhrystone 2 (`dhry2reg`) | lps | **42,631,095** | 9,622,498 | 48,480,282 | 55,329,447 | 141,208,329 | **4.43x** | 0.88x / 0.77x | 30.2% |
| Double-Precision Whetstone | MWIPS | **5,237.90** | 1,285.48 | 10,410.41 | 9,787.03 | 26,506.28 | **4.07x** | 0.50x / 0.54x | 19.8% |
| Execl Throughput (`execl`) | lps | **621.13** | - | 356.89 | 115.85 | 6,961.21 | - | **1.74x** / **5.36x** | 8.9% |
| File Copy 1024B (`fstime`) | KBps | **1,649,244** | 1,366,012 | 2,232,482 | 2,192,457 | 2,648,746 | **1.21x** | 0.74x / 0.75x | **62.3%** |
| File Copy 256B (`fsbuffer`) | KBps | **529,051** | 395,092 | 780,879 | 775,775 | 989,692 | **1.34x** | 0.68x / 0.68x | **53.5%** |
| File Copy 4096B (`fsdisk`) | KBps | **4,093,509** | 3,964,717 | 5,540,062 | 3,578,422 | 6,541,442 | **1.03x** | 0.74x / **1.14x** | **62.6%** |
| Pipe Throughput (`pipe`) | lps | **2,765,879** | 2,104,984 | 4,576,655 | 1,527,276 | 5,251,846 | **1.31x** | 0.60x / **1.81x** | **52.7%** |
| Pipe Context Switching (`context1`) | lps | **495,501** | 452,834 | 757,179 | 416,311 | 876,800 | **1.09x** | 0.65x / **1.19x** | **56.5%** |
| Process Creation (`spawn`) | lps | **576.13** | 827.89 | 1,051.92 | 551.26 | 16,751.39 | 0.70x | 0.55x / **1.05x** | 3.4% |
| Shell Scripts 1 (`shell1`) | lpm | **524.59** | - | - | - | 9,361.82 | - | - | 5.6% |
| Shell Scripts 8 (`shell8`) | lpm | **70.02** | - | - | - | 1,218.93 | - | - | 5.7% |
| System Call Overhead (`syscall`) | lps | **2,304,972** | 1,246,269 | 4,107,036 | 2,855,620 | 4,822,447 | **1.85x** | 0.56x / 0.81x | **47.8%** |
| **Common Binary Index (9 tests)** | index | **1,585.4** | **1,014.1** | **2,450.0** | **1,736.8** | **4,662.1** | **1.56x** | 0.65x / 0.91x | **34.0%** |
| **Binary Index (10 tests)** | index | **1,247.6** | - | **1,746.4** | **1,145.0** | **4,194.2** | - | 0.71x / **1.09x** | **29.7%** |
| **System Benchmarks Index (12 tests)** | index | **844.7** | - | - | - | **3,742.8** | - | - | **22.6%** |

Across 8 cores, `craft64` scales **5.70x** (`148.2 -> 844.7` System Index), leads `felix86` on 8C Binary Index (**1.09x**, winning `execl` **5.36x**, `pipe` **1.81x**, `context1` **1.19x**, `fsdisk` **1.14x**, and `spawn` **1.05x**), and leads `box64` on `execl` (**2.25x** 1C / **1.74x** 8C).

### Embench-IoT `GSF=100` per-workload breakdown

All 19 programs passed self-checks across all five engines on both boards (`ms`, lower is better; per-workload rows shown for SpacemiT K3 CPU 6, with both K3 and K1 geomeans at the bottom). Even cold (`Fresh`, zero disk cache), `craft64` beats QEMU and `felix86` on both boards, and in reused execution surpasses `box64`, `felix86`, and QEMU on both K3 (**95.85 ms**, **4.77x** QEMU, **1.07x** `box64`, **1.68x** `felix86`, **65.5%** native) and K1 (**302.84 ms**, **4.25x** QEMU, **1.02x** `box64`, **1.52x** `felix86`, **55.5%** native):

| Workload (`GSF=100`, ms) | `craft64` Fresh | `craft64` Reused | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | Reused vs QEMU | Reused vs box64 | % of Native |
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
| **Geomean (K3 `X100`)** | **153.17** | **95.85** | **457.55** | **102.22** | **160.67** | **62.76** | **4.774x** | **1.07x** | **65.5%** |
| **Geomean (K1 `X60`)** | **448.42** | **302.84** | **1,286.26** | **309.41** | **458.85** | **167.93** | **4.247x** | **1.02x** | **55.5%** |

### Sustained steady-state applications

Sustained workloads on SpacemiT K3 (CPU 6) amortize dynamic-linker startup and on-demand JIT compilation, isolating steady-state translated code quality (milliseconds, lower is better; for reference, minimal cold dynamic-linker startup on `hello-stdio` is `88.19 ms` Fresh / `32.67 ms` Reused vs `18.49 ms` `box64` and `1.98 ms` native):

| Steady-state workload (single core) | `craft64` Fresh | `craft64` Reused | QEMU 10.2.1 | box64 v0.4.5 | felix86 26.12 | Native RV64 | Reused vs QEMU | Reused vs box64 / felix86 | % of Native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Lua 5.4.8 steady (1.5M calls / 512 closures) | 849.01 | **719.59** | 6,138.60 | 710.49 | 669.17 | 191.02 | **8.531x** | 0.987x / 0.930x | **26.5%** |
| LZ4 1.10.0 steady (4 MiB x 24 comp+decomp) | 567.82 | **501.20** | 2,081.98 | 417.83 | 415.09 | 583.93* | **4.154x** | 0.834x / 0.828x | **116.5%*** |
| XXH64 steady (128 x 4 MiB chained) | 185.71 | **126.28** | 248.26 | 119.55 | 169.95 | 106.62 | **1.966x** | 0.947x / **1.346x** | **84.4%** |

`*` On `lz4_bench`, `craft64` (`501.20 ms`) exceeds the scalar RV64 `-O2` control (`583.93 ms`) because the AArch64 guest delegates bulk `memcpy`/`memmove` via native `libc` thunks into RVV-accelerated host glibc while the translated inner loop matches RV64 scalar throughput.

### Single-player games

Measured on SpacemiT K3 (CPU 6). `craft64`, `box64`, `felix86`, and native RV64 matched pixel-for-pixel on DOOM E1M6 (`final=f31f076d9481` across all 38.4M RGBA pixels) and node-for-node on Vice 1.1 (`4,085,603` leaves, `bestmove f1b5`). Board QEMU `10.2.1` diverged on DOOM E1M6 (`final=35e17c625924`).

| Game workload (single core) | Metric | `craft64` | QEMU 10.2.1 | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| DOOM E1M6 (600f, render) | FPS ^ | **376.36** | 127.20* | 409.94 | 412.14 | 793.01 | **2.959x** | 0.918x / 0.913x | **47.5%** |
| DOOM E1M6 (600f, verified incl. SHA-256) | FPS ^ | **154.62** | 65.34* | 200.37 | 177.93 | 253.98 | **2.366x** | 0.772x / 0.869x | **60.9%** |
| Vice 1.1 `long` (`perft d4`) | Mnps ^ | **2.080** | 0.748 | 3.152 | 2.707 | 5.390 | **2.781x** | 0.660x / 0.768x | **38.6%** |
| Vice 1.1 `long` (`search d6`) | Mnps ^ | **0.623** | 0.272 | 0.977 | 0.928 | 1.583 | **2.290x** | 0.638x / 0.671x | **39.4%** |
| Vice 1.1 `long` (total wall) | ms v | **3,292.0** | 8,327.5 | 2,097.8 | 2,401.3 | 1,238.4 | **2.530x** | 0.637x / 0.729x | **37.6%** |

`*` Board QEMU `10.2.1` rendered divergent E1M6 pixels on RV64; `craft64`, `box64`, and `felix86` matched native RV64 across all 38.4M RGBA pixels.

### Concurrency, synchronization and host thunks

Because UnixBench multi-copy scaling is process-based rather than shared-memory pthread-based, the targeted table below isolates only the dimensions UnixBench does not cover: contended AArch64 LSE/LL-SC atomics (`tests/mt`), raw `SYS_futex` + async-signal barriers, `memfd`+`epoll` IPC, vDSO `clock_gettime`, and dynamic host-library thunks (`tests/sysperf`), measured across 8x X100 cores (CPUs 0-7, 3-trial medians, all checksums bit-identical across all five engines):

| Workload (8 cores, K3) | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % of Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `mt` atomic (`fetch_add` + CAS) 1T | Mop/s ^ | **56.70** | 9.78 | 26.30 | 24.41 | 84.62 | **5.80x** | **2.16x** / **2.32x** | **67.0%** |
| `mt` atomic (`fetch_add` + CAS) 4T | Mop/s ^ | **13.16** | 5.68 | 6.07 | 10.41 | 15.68 | **2.32x** | **2.17x** / **1.26x** | **83.9%** |
| `mt` atomic (`fetch_add` + CAS) 8T | Mop/s ^ | **7.95** | 5.23 | 5.43 | 6.80 | 13.13 | **1.52x** | **1.46x** / **1.17x** | **60.5%** |
| `mt` mutex + condvar ping-pong (2T, 5k) | kop/s ^ | **103.00** | 6.58 | 146.10 | 105.56 | 183.61 | **15.65x** | 0.70x / 0.98x | **56.1%** |
| `mt_futex_pingpong` (2T raw `SYS_futex`, 10k) | ms v | **77.14** | 190.57 | 80.03 | 128.79 | 158.52 | **2.47x** | **1.04x** / **1.67x** | **205.5%** |
| `mt_futex_sig_contend` (4T barrier + `SIGUSR1`) | ms v | **39.15** | 3,580.56 | 22.22 | 34.72 | 19.12 | **91.46x** | 0.57x / 0.89x | 48.8% |
| `fork_shm_epoll_ipc` (`memfd` `MAP_SHARED` + `epoll`) | ms v | **67.52** | 284.22 | 56.16 | 60.64 | 53.22 | **4.21x** | 0.83x / 0.90x | **78.8%** |
| `clock_gettime_libc` (200k glibc calls, vDSO thunk) | ms v | **16.97** | 604.63 | 15.50 | 110.04 | 9.11 | **35.63x** | 0.91x / **6.48x** | **53.7%** |
| Host library thunks (`libz`, `libzstd`, `libcrypto`, `libpixman`)* | % Native ^ | **92.8%-99.3%** | 0.7%-17.0% | 94.5%-99.9% | 8.6%-114.3% | 100.0% | **5.6x-143.1x** | **0.94x-1.01x** / **0.82x-11.46x** | **92.8%-99.3%** |

`*` Across all six `sysperf` shared-library workloads (`libz` CRC32/compress, `libzstd`, `libcrypto` SHA-256/AES-256, `libpixman` 1080p fill+blt), `craft64` bridges guest calls directly into native RV64 libraries at near-native throughput (`92.8%-99.3%` native on K3; `93.9%` overall `sysperf` parity on K1).

### Desktop ARM64 applications

Evaluated on the reference SpacemiT K3 X11 desktop (`1920x1080`) with the Ubuntu 24.04 ARM64 desktop rootfs, Direct-VA + `hi_tlb` (`>1 TiB` V8/FEX arenas), native host library/graphics thunks, and full V8 JIT enabled:

| Application | Verified milestone | Measured results |
| --- | --- | --- |
| Steam Client (ARM64) | Logged-in interactive Steam UI (13-14 live pages) & native window dragging | Cold launch maps `1280x800` main window in **70.2 s**, steady footprint **3.46 GiB PSS / 5.40 GiB RSS** across 10 processes (idle zygote `88 MiB` PSS), warmed CDP RTT **4.0-9.0 ms** median (**11.3 ms** p95), **60 FPS VSync (`16.7 ms` `rAF`)**, Skia Canvas 2D 10x alpha-blend (`700x500`) **55-61 ms**, zero crashes. |
| Stardew Valley (`AppID 413150`, via Steam + `FEX-Emu`) | Fullscreen `1920x1080` OpenGL game window via unmodified Steam ARM64 runtime pipeline | Launched via `craft64-steam` through `steam-launch-wrapper` -> `fex-compat-tool` -> `SteamLinuxRuntime_soldier` (`pressure-vessel-arm64` + `srt-bwrap`) -> `FEX-Emu` -> x86-64 `.NET 6` + `MonoGame` + `SDL2` + `llvmpipe` + PipeWire/OpenAL + Steamworks IPC; completes `fossilize_replay` (3 s) and renders the fullscreen title screen with zero `SIGILL` or crashes. |
| WPS Office / Writer (ARM64) | Login-free WPS Writer editor (`1920x1050`) & EULA dialog | Cold launch maps first window (`524x317`) in **8.96 s** (`10.51 s` with `WPS_APP=wps`), opens the `1920x1050` Writer workspace (`1.87 GiB` steady RSS), native titlebar dragging, zero crashes. |
| EasyEDA Pro 4.1.126 (ARM64) | Electron `36.3.1` / Chromium `136` desktop IDE & live WebGL GPU acceleration | Software mode: splash **91.6 s**, main `1280x720` editor + CDP **113.7-116.5 s**, **7.05 GiB** RSS (8 processes), **5.2-7.6 ms** median CDP RTT, **60.0 FPS VSync**, **9.43 ms** 2D canvas 10x alpha-blend. Hardware GPU mode (`CRAFT64_GPU_MODE=virgl`, `EASYEDA_GPU=1`): live `1920x1050` UI & WebGL on `ANGLE (Mesa, virgl (PowerVR B-Series BXM-4-64), OpenGL 3.3)` (**4.83 ms** for 60 offscreen `800x600 x 200 tris` frames, exact pixel `(51,204,128,255)`), cutting total RSS to **4.40 GiB** (**-37.6%**). |

### Hardware GPU acceleration

Evaluated on the reference SpacemiT K3 board (PowerVR B-Series BXM-4-64, native EGL 1.5 + OpenGL ES 3.2) over X11 (`800x600 x 200` shaded triangles per frame, pixel-verified readback):

- **Route 1 (Host EGL 1.5 + GLES 3.2 Thunk)**: [graphics_thunk.c](../../src/bridge/graphics/graphics_thunk.c) bridges **59 EGL 1.5** and **312 GL/GLES 3.0-3.2** symbols via `dlopen`, with X11 `Display*` bridging, automatic virtual-X11 Pbuffer-to-`XPutImage` presentation, high-VA (`>1 TiB`) bounce buffers, and zero-copy `glMapBufferRange` mapping.
- **Route 2 (Mesa `virpipe` / `virgl_test_server` Unix-Socket Passthrough)**: [craft64-virgl-server](../../tools/desktop/craft64-virgl-server) serves native RV64 `virgl_test_server` over `/tmp/.virgl_test` backed by surfaceless PowerVR EGL/GLES 3.2, allowing both ARM64 desktop guests and x86-64 `fex-mesa` (Mesa `25.2.8` `virpipe`) to stream OpenGL 3.3 and GLES 3.2 commands directly to the host GPU.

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

User-space PMU counters (`perf stat -e cycles:u,instructions:u,branches:u,branch-misses:u,L1-icache-load-misses:u,L1-dcache-load-misses:u`) and CPU-clock sampling (`perf record -e cpu-clock:u -F 199` with `CRAFT64_JIT_PERF_MAP=1`) pinned to a single X100 core quantify steady-state cycle breakdown:

| Workload (single core) | Cycles | Retired insns | IPC | Branch miss | L1I MPKI | L1D MPKI | Sampled execution split |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| CoreMark `craft64` (110k iters) | `30.47B` | `72.77B` | **2.39** | **0.36%** | **0.06** | **0.10** | ~100% JIT RX (`memfd:craft64-rx`), ~0% compiler/runtime |
| CoreMark native RV64 (180k iters) | `31.42B` | `64.63B` | 2.06 | 0.44% | 0.001 | 0.03 | 100% native ELF (`359.0k` insns/iter vs `661.5k` JIT = `1.84x`) |
| Lua steady `craft64` (1.5M calls) | `2.13B` | `3.09B` | **1.45** | **1.49%** | 0.98 | 1.47 | ~90% JIT RX, ~9.8% one-time cold JIT (`c64_jit_lower` 4.9%, `rv_allocate`/`coalesce`/`install` 4.9%) |
| DOOM E1M6 `craft64` (600f verified) | `10.06B` | `24.58B` | **2.44** | **1.10%** | 0.43 | 0.81 | Sustained translated rendering + in-guest SHA-256 verification |

On CoreMark, `craft64` achieves higher IPC (**2.39** vs `2.06` native) and lower branch-miss rate (**0.36%** vs `0.44%`) with negligible L1I/L1D miss rates (`0.06` / `0.10` MPKI), isolating the remaining gap to native RV64 directly to dynamic instruction count (`1.84x` host instructions per iteration).

## Current performance gaps

Based on the standard benchmark suites (CoreMark, Embench-IoT, UnixBench) and real applications above, the top remaining engineering gaps are:

1. **Double-precision FP and `libm` loop overhead (UnixBench `whetstone-double`: `790.25 MWIPS`, `0.53x` `box64`, `21.1%` native).** Tight mixed scalar-FP + transcendental math loops still pay excessive call-boundary and FP register-shuffling overhead compared to native RV64 and `box64`.
2. **Short-lived `fork`+`_exit` and minimal `svc #0` dispatch latency (UnixBench `spawn` `101.42 lps` = `0.55x` `box64`; `syscall` `402.5k lps` = `0.67x` `box64`; `pipe` `445.6k lps` = `0.66x` `box64`).** While `execl` leads both `box64` (`2.25x`) and `felix86` (`7.80x`), immediate `fork`+`_exit` child teardown and minimal `read`/`write`/`getpid`/`close` syscall round-trips remain heavier than native and `box64`.
3. **Steady-state dynamic instruction count and indirect-branch dispatch (CoreMark `75.0%` native at `1.84x` retired instructions; Lua steady `26.5%` native; Vice chess `37.6%` native).** Wider cross-block register allocation, superblock fusion, and shorter indirect-branch dispatch are the primary levers to push steady-state scalar workloads past `80%` of native.
4. **Double-translated FEX startup and hardware Vulkan (`Venus`) offload.** Accelerating `FEX-Emu`'s AArch64 dynamic-code invalidation (`ic ivau` + high-VA TSO blocks) and enabling `virgl_test_server --venus` for `libvulkan_virtio.so` passthrough remain the primary desktop/gaming roadmap targets.
