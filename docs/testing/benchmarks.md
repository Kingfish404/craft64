# Release benchmarks

The root `bench` target builds the optimized RVA23 release and records four JSON datasets under `build/bench/results/`. The default source-tree run uses a single allowed CPU, one compiler worker and QEMU RV64 with VLEN 256. The packaged benchmark scripts and the cross-translator suite runner execute directly on RV64 Linux. Record the runner, ISA, binary identity and measurement interval when quoting a result. [Measurement runner](../../tests/bench/measure.py) / [5-engine suite runner](../../tests/bench/rv64-suite.py) / [Reference testbed logs](rv64-kit.md)

| Suite / File | Samples and validation |
| --- | --- |
| CoreMark (`coremark.json`) | Official EEMBC Linux port, 2K performance seeds, three runs by default (`>= 10 s`, verified CRCs `e9f5/e714/1fd7/8e3a` and `Correct operation validated`). [Harness](../../tests/coremark/Makefile) |
| Embench-IoT (`embench.json`) | All 19 FOSSI hosted workloads, three samples each at `GSF=100` (with `GSF=1` available for smoke/startup checks). Every self-check must exit zero with empty output; reports per-workload medians and geometric mean. [Harness](../../tests/embench/Makefile) |
| UnixBench (`v6.0.1`) | Official 12-workload System Index (`dhry2reg`, `whetstone-double`, `execl`, `fstime`/`fsbuffer`/`fsdisk`, `pipe`, `context1`, `spawn`, `shell1`/`shell8`, `syscall`) compiled with identical `-O3 -ffast-math -std=gnu89` flags, reporting 1-copy and multi-copy `Common Binary Index (9)`, `Binary Index (10)` and `System Benchmarks Index (12)` against upstream SPARCstation 20-61 baselines. [Harness](../../tests/unixbench/Makefile) |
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

On the reference 8-core RVA23 testbed (SpacemiT K3 `X100` at 2.4 GHz, all result digests verified):

- **Pinned single core (CPU 2):** `12,296.0` (1w) / `12,411.9` (2w) / `11,567.0` (8w) artifacts/s.
- **Full 8-core cluster (CPUs 0-7):** **14,914.5** (1w) -> **29,115.7** (2w, `1.95x`) -> **68,881.0** artifacts/s (8w, **4.62x** scaling; `0.93 ms` per 64-block wave).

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
| CoreMark | K3 | iter/s ^ | **10,302.52** | 2,472.62 | 10,140.27 | 7,556.68 | 13,529.77 | **4.17x** | **1.02x** | **1.36x** | **76.1%** |
| CoreMark | K1 | iter/s ^ | **3,577.70** | 846.06 | 3,091.51 | 2,367.89 | 5,596.67 | **4.23x** | **1.16x** | **1.51x** | **63.9%** |
| Embench-IoT Reused | K3 | ms v | **88.93** | 457.55 | 102.22 | 160.67 | 62.76 | **5.15x** | **1.15x** | **1.81x** | **70.6%** |
| Embench-IoT Reused | K1 | ms v | **302.84** | 1,286.26 | 309.41 | 458.85 | 167.93 | **4.25x** | **1.02x** | **1.52x** | **55.5%** |
| UnixBench 1C Binary / System | K3 | index ^ | **505.6 / 363.5** | 164.0* / - | 278.8 / - | 233.4 / - | 702.8 / 620.5 | **3.43x*** | **1.81x** | **2.17x** | **71.9% / 58.6%** |
| UnixBench 8C Binary / System | K3 | index ^ | **3,421.8 / 2,484.1** | 1,014.1* / - | 1,746.4 / - | 1,145.0 / - | 4,826.2 / 4,335.6 | **4.03x*** | **1.96x** | **2.99x** | **70.9% / 57.3%** |
| NEON `guest-long` / `steady` | K3 | ms v | **10.76 / 110.49** | 86.06 / 1,526.81 | - | - | 5.84 / 82.46 | **8.00x / 13.82x** | - | - | **54.3% / 74.6%** |
| NEON `guest-long` / `steady` | K1 | ms v | **32.35 / 295.07** | 224.56 / 3,926.45 | - | - | 15.81 / 191.13 | **6.94x / 13.31x** | - | - | **48.9% / 64.8%** |
| `mt` steady compute 8T | K3 | Mop/s ^ | **3,718.12** | 1,665.07 | 3,076.00 | 2,689.68 | 3,882.50 | **2.23x** | **1.21x** | **1.38x** | **95.8%** |
| `mt` steady compute 8T | K1 | Mop/s ^ | **491.27** | 282.08 | 444.70 | 422.68 | 504.14 | **1.74x** | **1.10x** | **1.16x** | **97.4%** |

Notes:
- Boards: K3 is 8x `X100` at 2.4 GHz; K1 is 8x `X60` at 1.6 GHz. CoreMark uses 2K seeds pinned to CPU 6; Embench-IoT is the 19-workload `GSF=100` geometric mean in reused mode.
- `*` QEMU's UnixBench score and `vs QEMU` ratio compare the 9-test Common Binary Index (`562.4` vs `164.0` at 1C; `4,083.4` vs `1,014.1` at 8C).

Non-RVV scalar RV64 boards (`SiFive Premier P550` and `UltraRISC UR-CP100`):

| Workload | Unit | P550 `craft64` | P550 Native | P550 % Native | UR-CP100 `craft64` | UR-CP100 Native | UR-CP100 % Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| CoreMark | iter/s ^ | **8,514.59** | 11,063.31 | **77.0%** | **7,965.82** | 11,171.80 | **71.3%** |
| Embench-IoT Reused | ms v | **135.82** | 83.44 | **61.4%** | **129.22** | 67.74 | **52.4%** |
| UnixBench 1C Common9 / Binary10 | index ^ | **259.0 / 201.6** | 497.2 / 466.1 | **52.1% / 43.3%** | **374.4 / 294.5** | 716.2 / 673.9 | **52.3% / 43.7%** |
| NEON `guest-long` | ms v | **17.70** | - | - | **16.55** | - | - |
| NEON `guest-steady` | ms v | **208.64** | - | - | **199.34** | - | - |
| `mt` steady compute | Mop/s ^ | **1,418.17** | 1,653.12 | **85.8%** | **2,558.15** | 2,620.20 | **97.6%** |
| IPC `pipe2`+`fork` | MiB/s ^ | **249.19** | 315.47 | **79.0%** | **223.49** | 266.03 | **84.0%** |
| IPC `fork`+`exec` | op/s ^ | **44.83** | 1,007.75 | 4.4% | **47.37** | 1,002.13 | 4.7% |
| `sysperf` 15/15 total | ms v | **2,714.19** | 2,578.52 | **95.0%** | **1,989.77** | 1,801.06 | **90.5%** |
| Hardware GPU Route 1 | FPS ^ | **241.4** | 241.4 | **100.0%** | - | - | - |

Notes:
- P550 is 4-core scalar `rv64gc_zba_zbb` without RVV on `Sv48` with `Strict-Align` and PowerVR `AXM-8-256`; UR-CP100 is 8-core scalar RVA22 (`rv64gc_zba_zbb_zbs`) without RVV on `Sv48` with `Strict-Align` on a headless server with no GPU.
- `mt` steady compute runs 4T on 4-core P550 and 8T on 8-core UR-CP100. On P550, `craft64` beats QEMU by **4.51x** on CoreMark (`1,886.18` iter/s), **16.71x** on NEON `guest-steady` (`3,486.16` ms), and **2.58x** on 4T compute (`549.90` Mop/s).
- Both boards run all 15 `sysperf` workloads (including `libz`, `libzstd`, `libcrypto`, and `libpixman` host thunks, reaching `94.9%-104.2%` of native on P550). Hardware GPU Route 1 on P550 renders `800x600 x 200` shaded triangles over surfaceless PowerVR EGL 1.5 / GLES 3.2 (`60` frames in `248.51 ms` vs `248.54 ms` native, exact pixel `(51,204,128,255)`).

### UnixBench System Index

Measured on the reference SpacemiT K3 (`8x X100` at 2.4 GHz) using [tests/unixbench](../../tests/unixbench/Makefile) (`kdlucas/byte-unixbench` `v6.0.1`, compiled for AArch64, x86-64, and native RV64 with identical `-O3 -ffast-math -std=gnu89` flags) at full official durations (`10 s` / `30 s` / `60 s`, `--artifact-cache off` for `craft64`). Three geometric-mean indices against upstream SPARCstation 20-61 baselines are reported: **Common Binary Index** across 9 workloads (all engines), **Binary Index** across 10 workloads (`craft64`, `box64`, `felix86`, native), and **System Benchmarks Index** across all 12 workloads (`craft64`, native).

Why the reference translators cannot complete all 12 workloads under a fair cross-ISA setup (verified directly on the K3 testbed):

- **`qemu-aarch64` (`9/12`, skips `execl`, `shell1`, `shell8`)**: Stock user-mode `qemu-aarch64` (`10.2.1`, no `-execve` interception) forwards guest `execve()` calls directly to the host Linux kernel rather than re-entering `qemu-aarch64`. On `execl` (self-`execve`), this either fails with `ENOEXEC` on hosts without `binfmt_misc` or silently hands subsequent iterations off to whichever host `binfmt_misc` handler is registered (on the testbed, `craft64-aarch64`, which would measure `craft64` rather than QEMU). On `shell1`/`shell8` (`looper` -> `/bin/sh` -> `sort`/`od`/`grep`/`tee`/`wc`/`rm`), `QEMU_LD_PREFIX` only redirects dynamic libraries and does not virtualize `execve("/bin/sh")`, so `qemu-aarch64` falls through to the native RV64 host `/bin/sh` (`e_machine = EM_RISCV`, `uname -m = riscv64`) and native RV64 coreutils instead of translating AArch64 binaries.
- **`box64 v0.4.5` (`10/12`, passes `execl`, skips `shell1`, `shell8`)**: `box64` intercepts `execve()` for x86-64 ELFs (so `execl` stays inside `box64`), but operates directly on the host filesystem without a full guest rootfs path virtualizer. When `looper` runs `/bin/sh`, `box64` sees a native RV64 ELF and executes the host RV64 `/bin/sh` (`EM_RISCV`) and host RV64 coreutils natively (`BOX64_BASH` only covers `bash`, not `/bin/sh` and the full `sort`/`od`/`grep`/`tee`/`wc`/`rm` pipeline). Running `shell1`/`shell8` would therefore measure native RV64 utilities rather than x86-64 translation.
- **`felix86 26.12` (`10/12`, passes `execl`, skips `shell1`, `shell8`)**: `felix86` supports both `execve()` interception and a virtualized guest rootfs (`FELIX86_ROOTFS`), so `execl` runs under `felix86` and `/bin/sh` lookup is properly confined inside `FELIX86_ROOTFS`. However, the shared Ubuntu 24.04 x86-64 testbed sysroot used for `box64` and `felix86` is library-only (`lib/`, `lib64/`, `usr/lib/`) and contains no x86-64 `/bin/sh` or coreutils, so `looper` exits with `Command "/bin/sh" didn't exec` (`ENOENT`). `rv64-suite.py` detects `(X86_ROOTFS)/bin/sh` automatically and will run `shell1`/`shell8` on `felix86` if supplied a full x86-64 userland rootfs via `CRAFT64_X86_ROOTFS`.
- **`craft64` (`12/12`, full System Benchmarks Index)**: Default Linux mode with `--rootfs` virtualizes both `execve()` and filesystem paths inside the ARM64 Ubuntu 24.04 desktop rootfs, so `looper`, `/bin/sh` (`dash`), `sort`, `od`, `grep`, `tee`, `wc`, and `rm` all execute as translated AArch64 ELFs (`uname -m = aarch64`).

Single-copy on K3:

| Workload | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Dhrystone 2 | lps | **13,908,585** | 1,694,658 | 7,073,892 | 8,018,558 | 20,829,783 | **8.21x** | **1.97x** / **1.73x** | **66.8%** |
| Double-Precision Whetstone | MWIPS | **2,897.66** | 213.09 | 1,503.60 | 1,417.90 | 3,738.82 | **13.60x** | **1.93x** / **2.04x** | **77.5%** |
| Execl Throughput | lps | **834.28** | - | 62.23 | 17.92 | 1,825.90 | - | **13.41x** / **46.56x** | 45.7% |
| File Copy 1024B | KBps | **389,878** | 210,666 | 383,119 | 362,751 | 415,308 | **1.85x** | **1.02x** / **1.07x** | **93.9%** |
| File Copy 256B | KBps | **128,553** | 62,260 | 124,824 | 118,457 | 143,405 | **2.06x** | **1.03x** / **1.09x** | **89.6%** |
| File Copy 4096B | KBps | **997,871** | 632,309 | 1,004,656 | 1,006,377 | 1,115,333 | **1.58x** | 0.99x / 0.99x | **89.5%** |
| Pipe Throughput | lps | **657,137** | 308,134 | 673,469 | 608,914 | 773,964 | **2.13x** | 0.98x / **1.08x** | **84.9%** |
| Pipe Context Switching | lps | **118,727** | 74,640 | 118,075 | 111,874 | 130,611 | **1.59x** | **1.01x** / **1.06x** | **90.9%** |
| Process Creation | lps | **928.46** | 147.10 | 184.56 | 179.27 | 4,316.63 | **6.31x** | **5.03x** / **5.18x** | 21.5% |
| Shell Scripts 1 | lpm | **311.76** | - | - | - | 1,438.13 | - | - | 21.7% |
| Shell Scripts 8 | lpm | **39.84** | - | - | - | 195.94 | - | - | 20.3% |
| System Call Overhead | lps | **883,961** | 194,869 | 600,153 | 440,472 | 704,118 | **4.54x** | **1.47x** / **2.01x** | **125.5%** |
| **Common Binary Index** | index | **562.4** | **164.0** | **387.3** | **365.1** | **743.3** | **3.43x** | **1.45x** / **1.54x** | **75.7%** |
| **Binary Index** | index | **505.6** | - | **278.8** | **233.4** | **702.8** | - | **1.81x** / **2.17x** | **71.9%** |
| **System Benchmarks Index** | index | **363.5** | - | - | - | **620.5** | - | - | **58.6%** |

Notes: Pinned single `X100` core at 2.4 GHz; `craft64` shows 3-trial medians on the latest release build against the matched K3 5-engine reference columns (`dhry2reg`, `whetstone-double`, `execl`, `fstime`/`fsbuffer`/`fsdisk`, `pipe`, `context1`, `spawn`, `shell1`/`shell8`, `syscall`). On single-copy K3, `craft64` surpasses `box64`, `felix86`, and QEMU across both aggregate indices (`Common Binary Index` **562.4** = **75.7%** native, **1.45x** `box64`; `Binary Index` **505.6** = **71.9%** native, **1.81x** `box64`; `System Benchmarks Index` **363.5** = **58.6%** native), leading on Dhrystone 2 (`1.97x` `box64`), Whetstone (`1.93x` `box64`, `77.5%` native), `execl` (`13.41x` `box64`, `45.7%` native), `spawn` (`5.03x` `box64`, `6.31x` QEMU), and `syscall` (`1.47x` `box64`, `125.5%` native via cached `getpid`/`getuid` fast paths), while fast-scalar cold interpretation lifts `shell1`/`shell8` by `2.56x`/`2.60x`.

Eight-copy on K3:

| Workload | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Dhrystone 2 | lps | **109,619,763** | 9,622,498 | 48,480,282 | 55,329,447 | 164,706,834 | **11.39x** | **2.26x** / **1.98x** | **66.6%** |
| Double-Precision Whetstone | MWIPS | **22,922.99** | 1,285.48 | 10,410.41 | 9,787.03 | 29,782.81 | **17.83x** | **2.20x** / **2.34x** | **77.0%** |
| Execl Throughput | lps | **2,997.68** | - | 356.89 | 115.85 | 7,951.59 | - | **8.40x** / **25.88x** | 37.7% |
| File Copy 1024B | KBps | **2,776,584** | 1,366,012 | 2,232,482 | 2,192,457 | 3,097,242 | **2.03x** | **1.24x** / **1.27x** | **89.6%** |
| File Copy 256B | KBps | **1,008,444** | 395,092 | 780,879 | 775,775 | 1,134,286 | **2.55x** | **1.29x** / **1.30x** | **88.9%** |
| File Copy 4096B | KBps | **6,556,607** | 3,964,717 | 5,540,062 | 3,578,422 | 7,063,009 | **1.65x** | **1.18x** / **1.83x** | **92.8%** |
| Pipe Throughput | lps | **5,252,282** | 2,104,984 | 4,576,655 | 1,527,276 | 6,122,109 | **2.50x** | **1.15x** / **3.44x** | **85.8%** |
| Pipe Context Switching | lps | **948,075** | 452,834 | 757,179 | 416,311 | 1,039,011 | **2.09x** | **1.25x** / **2.28x** | **91.2%** |
| Process Creation | lps | **4,500.78** | 827.89 | 1,051.92 | 551.26 | 19,592.54 | **5.44x** | **4.28x** / **8.16x** | 23.0% |
| Shell Scripts 1 | lpm | **2,189.33** | - | - | - | 11,269.40 | - | - | 19.4% |
| Shell Scripts 8 | lpm | **291.50** | - | - | - | 1,452.48 | - | - | 20.1% |
| System Call Overhead | lps | **7,005,666** | 1,246,269 | 4,107,036 | 2,855,620 | 5,607,989 | **5.62x** | **1.71x** / **2.45x** | **124.9%** |
| **Common Binary Index** | index | **4,083.4** | **1,014.1** | **2,450.0** | **1,736.8** | **5,369.1** | **4.03x** | **1.67x** / **2.35x** | **76.1%** |
| **Binary Index** | index | **3,421.8** | - | **1,746.4** | **1,145.0** | **4,826.2** | - | **1.96x** / **2.99x** | **70.9%** |
| **System Benchmarks Index** | index | **2,484.1** | - | - | - | **4,335.6** | - | - | **57.3%** |

Notes: CPUs 0-7 (8x `X100` at 2.4 GHz); `craft64` shows 3-trial medians on the latest release build against the matched K3 5-engine 8-core reference columns. `craft64` scales **7.26x** on Common9 (`562.4 -> 4,083.4`, **76.1%** native), **6.77x** on Binary10 (`505.6 -> 3,421.8`, **70.9%** native), and **6.83x** on System12 (`363.5 -> 2,484.1`, **57.3%** native), retaining virtually identical native efficiency from 1C to 8C and surpassing `box64`, `felix86`, and QEMU on every single benchmark at 8C.

Cross-microarchitecture UnixBench `v6.0.1` summary:

| Board | Copies | Whetstone % Nat | Pipe % Nat | Syscall % Nat | File Copy 4K % Nat | Common9 | Binary10 | System12 |
| --- | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| SpacemiT K3 | 1C | **77.5%** | **84.9%** | **125.5%** | **89.5%** | **562.4** | **505.6** | **363.5** |
| SpacemiT K3 | 8C | **77.0%** | **85.8%** | **124.9%** | **92.8%** | **4,083.4** | **3,421.8** | **2,484.1** |
| SpacemiT K1 | 1C | **49.8%** | **71.1%** | **77.3%** | **80.7%** | **149.8** | **111.0** | **65.5** |
| SpacemiT K1 | 4C | **49.4%** | **70.9%** | **60.6%** | **82.3%** | **415.0** | **295.0** | **174.2** |
| SiFive Premier P550 | 1C | **58.2%** | **83.1%** | **104.4%** | **91.6%** | **259.0** | **201.6** | - |
| UltraRISC UR-CP100 | 1C | **58.5%** | **90.5%** | **130.2%** | **86.5%** | **374.4** | **294.5** | **185.8** |
| UltraRISC UR-CP100 | 4C | **58.5%** | **90.8%** | **129.1%** | **93.2%** | **1,354.2** | **1,035.7** | **649.0** |

Notes: Latest release build paired against native RV64 on each host (`12/12` PASS on K3, K1, and UR-CP100; `10/12` PASS on P550 with a minimal library-only rootfs without `/bin/sh`).
- **SpacemiT K3**: `X100` RVA23 + RVV 1.0 `VLEN=256`; Whetstone `2,897.7 / 22,923.0 MWIPS` (1C / 8C), Common9 `75.7% / 76.1%`, Binary10 `71.9% / 70.9%`, System12 `58.6% / 57.3%` native.
- **SpacemiT K1**: `X60` RVA23 + RVV 1.0 `VLEN=256`, `Strict-Align`; Whetstone `1,039.2 / 3,257.3 MWIPS` (1C / 4C), Common9 `46.0% / 48.0%` native.
- **SiFive Premier P550**: 4-core scalar `rv64gc_zba_zbb`, no RVV, `Sv48`; 1C Whetstone `1,942.9 MWIPS`, Common9 `52.1%` / Binary10 `43.3%` native.
- **UltraRISC UR-CP100**: 8-core scalar RVA22, no RVV, `Sv48`; Whetstone `3,022.6 / 12,102.1 MWIPS` (1C / 4C), Common9 `52.3% / 54.4%` native.

### Embench-IoT `GSF=100` per-workload breakdown

All 19 programs passed self-checks across all five engines on both boards (`ms`, lower is better; per-workload rows shown for SpacemiT K3 single core, with both K3 and K1 geomeans at the bottom). Even cold (`Fresh`, zero disk cache), `craft64` (`109.27 ms`) beats QEMU and `felix86` on both boards, and in reused execution surpasses `box64`, `felix86`, and QEMU on both K3 (**88.93 ms**, **5.15x** QEMU, **1.15x** `box64`, **1.81x** `felix86`, **70.6%** native) and K1 (**302.84 ms**, **4.25x** QEMU, **1.02x** `box64`, **1.52x** `felix86`, **55.5%** native):

| Workload (`GSF=100`, ms) | `craft64` Fresh | `craft64` Reused | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | Reused vs QEMU | Reused vs box64 | % of Native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| aha-mont64 | 95.59 | **80.59** | 280.77 | 70.85 | 137.26 | 46.91 | 3.484x | 0.88x | 58.2% |
| crc32 | 98.57 | **83.87** | 765.90 | 179.62 | 299.37 | 81.16 | 9.132x | **2.14x** | 96.8% |
| depthconv | 102.31 | **87.21** | 308.79 | 85.04 | 147.04 | 57.89 | 3.541x | 0.98x | 66.4% |
| edn | 93.34 | **75.42** | 325.52 | 94.45 | 142.81 | 50.57 | 4.316x | **1.25x** | 67.1% |
| huffbench | 99.87 | **80.93** | 410.20 | 88.79 | 133.62 | 83.72 | 5.069x | **1.10x** | **103.4%** |
| matmult-int | 75.72 | **60.77** | 438.46 | 52.41 | 115.45 | 45.05 | 7.215x | 0.86x | 74.1% |
| md5sum | 78.88 | **62.24** | 383.52 | 90.32 | 130.60 | 50.67 | 6.162x | **1.45x** | 81.4% |
| nettle-aes | 98.03 | **79.58** | 244.61 | 84.70 | 119.12 | 63.19 | 3.074x | **1.06x** | 79.4% |
| nettle-sha256 | 92.84 | **66.29** | 252.72 | 83.35 | 140.01 | 66.91 | 3.812x | **1.26x** | **100.9%** |
| nsichneu | 149.59 | **117.92** | 2,667.20 | 142.20 | 275.11 | 77.88 | 22.619x | **1.21x** | 66.0% |
| picojpeg | 125.50 | **96.63** | 377.24 | 136.00 | 175.37 | 57.61 | 3.904x | **1.41x** | 59.6% |
| qrduino | 178.25 | **140.51** | 373.25 | 173.92 | 202.90 | 93.80 | 2.656x | **1.24x** | 66.8% |
| sglib-combined | 187.01 | **162.48** | 569.12 | 153.17 | 209.21 | 96.34 | 3.503x | 0.94x | 59.3% |
| slre | 129.18 | **108.53** | 753.63 | 115.11 | 172.34 | 56.96 | 6.944x | **1.06x** | 52.5% |
| statemate | 107.33 | **88.48** | 421.11 | 105.16 | 153.87 | 64.21 | 4.759x | **1.19x** | 72.6% |
| tarfind | 63.62 | **48.41** | 522.47 | 61.15 | 118.96 | 43.71 | 10.793x | **1.26x** | 90.3% |
| ud | 114.98 | **98.19** | 370.04 | 89.50 | 147.73 | 51.32 | 3.769x | 0.91x | 52.3% |
| wikisort | 87.71 | **69.06** | 787.48 | 90.65 | 159.63 | 37.29 | 11.403x | **1.31x** | 54.0% |
| xgboost | 198.05 | **182.92** | 371.26 | 161.72 | 185.09 | 128.27 | 2.030x | 0.88x | 70.1% |
| **Geomean K3** | **109.27** | **88.93** | **457.55** | **102.22** | **160.67** | **62.76** | **5.145x** | **1.15x** | **70.6%** |
| **Geomean K1** | **448.42** | **302.84** | **1,286.26** | **309.41** | **458.85** | **167.93** | **4.247x** | **1.02x** | **55.5%** |

### Sustained steady-state applications

Sustained single-core workloads on SpacemiT K3 amortize dynamic-linker startup and on-demand JIT compilation, isolating steady-state translated code quality:

| Workload | `craft64` Fresh | `craft64` Reused | QEMU 10.2.1 | box64 v0.4.5 | felix86 26.12 | Native RV64 | Reused vs QEMU | Reused vs box64 / felix86 | % Native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Lua 5.4.8 steady | 473.06 | **448.63** | 6,138.60 | 710.49 | 669.17 | 190.23 | **13.683x** | **1.584x** / **1.492x** | **42.4%** |
| LZ4 1.10.0 steady | 421.17 | **391.74** | 2,081.98 | 417.83 | 415.09 | 569.90* | **5.315x** | **1.067x** / **1.060x** | **145.5%*** |
| XXH64 steady | 105.38 | **90.96** | 248.26 | 119.55 | 169.95 | 106.49 | **2.729x** | **1.314x** / **1.868x** | **117.1%** |

Notes: All times are milliseconds, lower is better. Inputs: Lua runs 1.5M calls / 512 closures, LZ4 runs 4 MiB x 24 compress+decompress, XXH64 runs 128 x 4 MiB chained. Minimal cold dynamic-linker startup on `hello-stdio` is `18.54 ms` Fresh / `4.84 ms` Reused vs `18.49 ms` `box64` and `1.98 ms` native.
`*` On `lz4_bench`, `craft64` (`391.74 ms`) exceeds the scalar RV64 `-O2` control (`569.90 ms`) because the AArch64 guest delegates bulk `memcpy`/`memmove` via native `libc` thunks into RVV-accelerated host glibc while the translated inner loop matches RV64 scalar throughput.

### Single-player games

Measured on a pinned SpacemiT K3 `X100` core. `craft64`, `box64`, `felix86`, and native RV64 matched pixel-for-pixel on DOOM E1M6 (`final=f31f076d9481` across all 38.4M RGBA pixels) and node-for-node on Vice 1.1 (`4,085,603` leaves, `bestmove f1b5`).

| Workload | Metric | `craft64` | QEMU 10.2.1 | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| DOOM E1M6 render | FPS ^ | **487.02** | 127.20* | 409.94 | 412.14 | 780.71 | **3.829x** | **1.188x** / **1.182x** | **62.4%** |
| DOOM E1M6 verified | FPS ^ | **217.11** | 65.34* | 200.37 | 177.93 | 253.02 | **3.323x** | **1.084x** / **1.220x** | **85.8%** |
| Vice 1.1 `perft d4` | Mnps ^ | **2.951** | 0.748 | 3.152 | 2.707 | 5.402 | **3.945x** | 0.936x / **1.090x** | **54.6%** |
| Vice 1.1 `search d6` | Mnps ^ | **0.920** | 0.272 | 0.977 | 0.928 | 1.584 | **3.382x** | 0.942x / 0.991x | **58.1%** |
| Vice 1.1 total wall | ms v | **2,233.7** | 8,327.5 | 2,097.8 | 2,401.3 | 1,238.4 | **3.728x** | 0.939x / **1.075x** | **55.4%** |

Notes: DOOM runs 600 frames of E1M6; `verified` includes rolling and final RGBA SHA-256 verification. `*` Board QEMU `10.2.1` rendered divergent E1M6 pixels on RV64 (`final=35e17c625924`); `craft64`, `box64`, and `felix86` matched native RV64 across all 38.4M RGBA pixels.

### Concurrency, synchronization and host thunks

Because UnixBench multi-copy scaling is process-based rather than shared-memory pthread-based, the targeted table below isolates contended AArch64 LSE/LL-SC atomics (`tests/mt`), raw `SYS_futex` + async-signal barriers, `memfd`+`epoll` IPC, vDSO `clock_gettime`, and dynamic host-library thunks (`tests/sysperf`), measured across 8x `X100` cores (CPUs 0-7, 3-trial medians, all checksums bit-identical across all five engines):

| Workload | Unit | `craft64` | QEMU | box64 v0.4.5 | felix86 26.12 | Native RV64 | vs QEMU | vs box64 / felix86 | % Native |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `mt` atomic 1T | Mop/s ^ | **37.67** | 9.78 | 26.30 | 24.41 | 84.36 | **3.85x** | **1.43x** / **1.54x** | 44.7% |
| `mt` atomic 4T | Mop/s ^ | **10.81** | 5.68 | 6.07 | 10.41 | 16.11 | **1.90x** | **1.78x** / **1.04x** | **67.1%** |
| `mt` atomic 8T | Mop/s ^ | **10.16** | 5.23 | 5.43 | 6.80 | 11.31 | **1.94x** | **1.87x** / **1.49x** | **89.8%** |
| `mt` mutex + condvar 2T | kop/s ^ | **103.38** | 6.58 | 146.10 | 105.56 | 167.26 | **15.71x** | 0.71x / 0.98x | **61.8%** |
| `mt_futex_pingpong` | ms v | **168.84** | 190.57 | 80.03 | 128.79 | 141.25 | **1.13x** | 0.47x / 0.76x | **83.7%** |
| `mt_futex_sig_contend` | ms v | **37.02** | 3,580.56 | 22.22 | 34.72 | 18.55 | **96.72x** | 0.60x / 0.94x | **50.1%** |
| `fork_shm_epoll_ipc` | ms v | **85.82** | 284.22 | 56.16 | 60.64 | 53.26 | **3.31x** | 0.65x / 0.71x | **62.1%** |
| `clock_gettime_libc` | ms v | **18.80** | 604.63 | 15.50 | 110.04 | 9.43 | **32.16x** | 0.82x / **5.85x** | **50.2%** |
| Host library thunks* | % Native ^ | **94.4%-99.7%** | 0.7%-17.0% | 94.5%-99.9% | 8.6%-114.3% | 100.0% | **5.6x-143.1x** | **0.94x-1.01x** / **0.82x-11.46x** | **94.4%-99.7%** |

Notes:
- `mt` atomic executes contended `fetch_add` + CAS; `mt` mutex + condvar runs 5k ping-pong rounds; `mt_futex_pingpong` runs 2T raw `SYS_futex` for 10k rounds; `mt_futex_sig_contend` runs a 4T barrier under `SIGUSR1`; `fork_shm_epoll_ipc` uses `memfd` `MAP_SHARED` + `epoll`; `clock_gettime_libc` executes 200k glibc calls via the vDSO thunk.
- On K3, IPC `pipe2`+`fork` reaches **370.2 MiB/s** (**87.0%** native, **1.10x** `box64`) and `fork`+`exec` reaches **111.4 op/s** (**12.6%** native, **2.25x** `box64`, **6.90x** `felix86`); summing all 15 `sysperf` workloads totals **1,177.65 ms** (**89.1%** native against `1,048.79 ms`, **31.2x** QEMU, **1.44x** `felix86`).
- `*` Across all six `sysperf` shared-library workloads (`libz` CRC32/compress, `libzstd`, `libcrypto` SHA-256/AES-256, `libpixman` 1080p fill+blt), `craft64` bridges guest calls directly into native RV64 libraries at near-native throughput (`94.4%-99.7%` native on K3; `93.9%` overall `sysperf` parity on K1).

### Desktop ARM64 applications

Evaluated on the reference SpacemiT K3 X11 desktop (`1920x1080`) with the Ubuntu 24.04 ARM64 desktop rootfs, Direct-VA + `hi_tlb` (`>1 TiB` V8/FEX arenas), native host library/graphics thunks, and full V8 JIT enabled:

| Application | Verified milestone | Measured results |
| --- | --- | --- |
| Steam Client | Logged-in interactive UI across 13-14 live pages & native dragging | Cold `1280x800` window in **70.2 s**, **3.46 GiB PSS / 5.40 GiB RSS** across 10 processes, warmed CDP RTT **4.0-9.0 ms** median / **11.3 ms** p95, **60 FPS VSync**, Skia 2D 10x alpha-blend **55-61 ms**, zero crashes. |
| Stardew Valley | Fullscreen `1920x1080` OpenGL game via Steam + `FEX-Emu` | Launches unmodified ARM64 Steam pipeline through `fex-compat-tool`, `SteamLinuxRuntime_soldier`, and `FEX-Emu`; completes `fossilize_replay` in 3 s and renders the fullscreen title screen with zero crashes. |
| WPS Office / Writer | Login-free `1920x1050` Writer workspace & EULA dialog | First window maps in **8.96 s**, Writer workspace steady at **1.87 GiB RSS**, native titlebar dragging, zero crashes. |
| EasyEDA Pro 4.1.126 | Electron 36.3.1 / Chromium 136 IDE & live WebGL GPU acceleration | Software mode: splash **91.6 s**, editor + CDP **113.7-116.5 s**, **7.05 GiB RSS**, CDP RTT **5.2-7.6 ms**, **60.0 FPS VSync**, 2D canvas **9.43 ms**. GPU `virgl` mode: live `1920x1050` WebGL, 60 offscreen frames in **4.83 ms**, **4.40 GiB RSS** (**-37.6%**). |

Notes: All four apps run ARM64 binaries on K3 X11 (`1920x1080`). Steam idle zygote is `88 MiB` PSS, VSync `rAF` is `16.7 ms`, and Skia Canvas 2D test size is `700x500`. Stardew Valley (`AppID 413150`) runs x86-64 `.NET 6` + `MonoGame` + `SDL2` + `llvmpipe` + PipeWire/OpenAL + Steamworks IPC through `pressure-vessel-arm64` + `srt-bwrap`. WPS Office first window (`524x317`) maps in `10.51 s` with `WPS_APP=wps`. EasyEDA GPU mode (`CRAFT64_GPU_MODE=virgl`, `EASYEDA_GPU=1`) runs on `ANGLE (Mesa, virgl (PowerVR B-Series BXM-4-64), OpenGL 3.3)` with exact offscreen `800x600 x 200 tris` pixel readback `(51,204,128,255)`.

### Hardware GPU acceleration

Evaluated on SpacemiT K3 (PowerVR B-Series BXM-4-64 over X11) and SiFive Premier P550 (PowerVR A-Series AXM-8-256 over surfaceless EGL 1.5 / OpenGL ES 3.2), rendering `800x600 x 200` shaded triangles per frame with pixel-verified readback:

- **Route 1 (Host EGL 1.5 + GLES 3.2 Thunk)**: [graphics_thunk.c](../../src/bridge/graphics/graphics_thunk.c) bridges host EGL 1.5 and GL/GLES 3.0-3.2 symbols via `dlopen`, with X11 `Display*` bridging, automatic virtual-X11 Pbuffer-to-`XPutImage` presentation, high-VA (`>1 TiB`) bounce buffers, and zero-copy `glMapBufferRange` mapping.
- **Route 2 (Mesa `virpipe` / `virgl_test_server` Unix-Socket Passthrough)**: Auto-started by [craft64_app_pkg.py](../../tools/app/craft64_app_pkg.py), native RV64 `virgl_test_server` over `/tmp/.virgl_test` backed by surfaceless PowerVR EGL/GLES 3.2 allows both ARM64 desktop guests and x86-64 `fex-mesa` (Mesa `25.2.8` `virpipe`) to stream OpenGL 3.3 and GLES 3.2 commands directly to the host GPU.

| Graphics path | API / Renderer | Throughput | Frame time | Speedup vs `llvmpipe` / Native |
| --- | --- | ---: | ---: | ---: |
| **Route 1: ARM64 `craft64` -> Host EGL/GLES3 Thunk** | EGL 1.5 / GLES 3.2, PowerVR BXM-4-64, K3 | **111.0 FPS** | **9.01 ms/f** | **405x** |
| **Route 1: ARM64 `craft64` -> Host EGL/GLES3 Thunk** | EGL 1.5 / GLES 3.2, PowerVR AXM-8-256, P550 | **241.4 FPS** | **4.14 ms/f** | **100.0% native** |
| **Route 2A: ARM64 `craft64` -> Mesa `virpipe` GLX** | OpenGL 3.3, `virgl` on PowerVR, K3 | **79.8 FPS** | **12.53 ms/f** | **~290x** |
| **Route 2A: ARM64 `craft64` -> Mesa `virpipe` GLES3** | EGL 1.5 / GLES 3.2, `virgl` on PowerVR, K3 | **51.1 FPS** | **19.56 ms/f** | **186x** |
| **Route 2B: x86-64 -> `FEX-Emu` -> `craft64` -> `virpipe`** | OpenGL 3.3, double-translated `virgl`, K3 | **11.2 FPS** | **89.06 ms/f** | **>400x*** |
| Baseline: ARM64 `craft64` -> Mesa `llvmpipe` | EGL / GLES 3.2, `llvmpipe` 4T, K3 | `0.27 FPS` | `3,644.9 ms/f` | `1.0x` |
| Baseline: x86-64 -> `FEX-Emu` -> `craft64` -> `llvmpipe` | OpenGL 3.3, double-translated `llvmpipe`, K3 | `< 0.03 FPS` | `>36,000 ms/f` | - |
| Control: Native RV64 -> Mesa `virpipe` / `llvmpipe` | OpenGL 3.3, native `virgl` vs `llvmpipe`, K3 | `84.1 / 6.5 FPS` | `11.89 ms/f` | - |
| Control: Native RV64 -> PowerVR EGL/GLES3 | EGL 1.5 / GLES 3.2, PowerVR AXM-8-256, P550 | `241.4 FPS` | `4.14 ms/f` | - |

Notes: All paths render `800x600 x 200` shaded triangles per frame with pixel-verified readback `(51,204,128,255)`. On K3 (PowerVR B-Series BXM-4-64, Mesa `25.2.8` `virpipe` / `fex-mesa`), Route 1 ran 60 frames in `540.5 ms` with `glMapBufferRange` and `>1 TiB` texture upload; Route 2A GLX ran 30 frames in `375.9 ms` (`94.9%` of native RV64 `virpipe` `84.1 FPS`, `12.95x` native `llvmpipe`); Route 2A GLES3 ran 60 frames in `1,173.6 ms`; ARM64 `llvmpipe` (`LP_NUM_THREADS=4`) ran 5 frames in `18,224.5 ms`. On P550 (PowerVR A-Series AXM-8-256, surfaceless EGL 1.5 / GLES 3.2), Route 1 ran 60 frames in `248.51 ms` (`241.44 FPS`) vs `248.54 ms` (`241.41 FPS`) native RV64 (`100.0%` native, 3-trial medians).
`*` On double-translated x86-64 OpenGL (`FEX-Emu` under `craft64`), `fex-mesa` `llvmpipe` timed out at `>180 s` without completing 5 frames due to double-translated LLVM shader compilation, whereas Route 2B `virpipe` completed 2 warmup frames (`10.22 s`) plus 30 steady frames in `2,671.7 ms` (`11.2 FPS` steady-state, exact pixel readback `(83,102,147,255)`).

### Hardware counter and hotspot profile

User-space PMU counters (`perf stat -e cycles:u,instructions:u,branches:u,branch-misses:u,L1-icache-load-misses:u,L1-dcache-load-misses:u`) and CPU-clock sampling (`perf record -e cpu-clock:u -F 199` with `CRAFT64_JIT_PERF_MAP=1`) pinned to a single X100 core quantify steady-state cycle breakdown:

| Workload | Cycles | Retired insns | IPC | Branch miss | L1I MPKI | L1D MPKI | Sampled execution split |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| CoreMark `craft64` | `25.67B` | `58.77B` | **2.29** | **0.44%** | **0.01** | **0.37** | ~100% JIT RX, ~0% compiler/runtime |
| CoreMark native RV64 | `31.98B` | `64.64B` | 2.02 | 0.46% | 0.001 | 0.01 | 100% native ELF |
| Lua steady `craft64` | `1.08B` | `2.42B` | **2.25** | **0.55%** | **0.41** | 2.50 | Steady JIT RX + fast cold interp |
| DOOM E1M6 `craft64` | `7.11B` | `19.27B` | **2.71** | **1.19%** | **0.31** | **0.50** | Sustained rendering + SHA-256 |

Notes: Single-core runs on a pinned 2.4 GHz `X100` core: CoreMark `craft64` 110k iterations (`534.2k` host insns/iter in `memfd:craft64-rx`) vs native RV64 180k iterations (`359.1k` insns/iter, `1.49x` ratio, down from `1.84x`); Lua steady 1.5M calls; DOOM E1M6 600 verified frames. On CoreMark, `craft64` achieves higher IPC (**2.29** vs `2.02` native) with negligible L1I miss rate (`0.01` MPKI), narrowing the dynamic instruction ratio to `1.49x` host instructions per iteration; on Lua steady, fast-scalar cold interpretation and megamorphic PIC dispatch cut total cycles nearly in half (`2.12B -> 1.08B`), lifting IPC from `1.34` to `2.25` and lowering branch misses from `2.09%` to `0.55%`.

## Current performance gaps

Based on the standard benchmark suites (CoreMark, Embench-IoT, UnixBench) and real applications above, the top remaining engineering gaps are:

1. **Multi-stage shell-pipeline process creation (UnixBench `shell1` `311.8 lpm` = `21.7%` native, `shell8` `39.8 lpm` = `20.3%` native).** Fast-scalar cold interpretation and Tier-1 JIT lifted `shell1`/`shell8` by `2.56x`/`2.60x` and pushed 1C `Common Binary Index` / `Binary Index` / `System Benchmarks Index` to `75.7%` / `71.9%` / `58.6%` of native (`execl` `834.3 lps` = `45.7%` native, `13.41x` `box64`; `spawn` `928.5 lps` = `21.5%` native, `5.03x` `box64`), leaving short-lived `/bin/sh` + coreutils (`sort`/`od`/`grep`/`tee`/`wc`/`rm`) pipeline startup as the remaining System12 drag.
2. **Large multi-core code-footprint and media/AI microkernels.** Narrow integer media NEON, `FP16`/`I8MM`/`DotProd` microkernels, and multi-thread cold-compile contention on large C++ binaries remain the main gap on heavy multi-workload suites.
3. **Steady-state dynamic instruction count and indirect-branch dispatch (CoreMark `76.1%` native at `1.49x` retired instructions; Lua steady `42.4%` native; Vice chess `55.4%` native).** Wider cross-block register allocation, superblock fusion, and shorter indirect-branch dispatch are the primary levers to push steady-state scalar workloads past `80%` of native.
4. **Double-translated FEX startup and hardware Vulkan (`Venus`) offload.** Accelerating `FEX-Emu`'s AArch64 dynamic-code invalidation (`ic ivau` + high-VA TSO blocks) and enabling `virgl_test_server --venus` for `libvulkan_virtio.so` passthrough remain the primary desktop/gaming roadmap targets.
