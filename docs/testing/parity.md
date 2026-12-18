# Capability and verification ledger

CRaft64 (targeting Linux 6.6+ on `main` and the latest 3 tagged releases) is verified continuously on x86-64 Linux, RV64 Linux user-mode emulation (RV64GC, Zba/Zbb/Zbs/Zicond, and RVA23 RVV 1.0 VLEN 128/256/512/1024, plus formal SMT and 16384-bit VRF checks), and native RV64 Linux hardware (reference testbed: SpacemiT K3 X100 with VLEN=256 and `Zba`, `Zbb`, `Zbs`, `Zicond`). The runtime ABI is 11 and the relocatable artifact schema is 3.

## Evidence by configuration

Counts are from the main unit executable on each configuration. Architecture-specific test registration accounts for the different totals. Separate worker, cache, CLI, oracle and package invocations are listed below.

| Configuration | Main unit cases passed | Assertions | Execution evidence |
| --- | ---: | ---: | --- |
| x86-64 Linux | 1,361 / 1,361 | 99,285 | Interpreter, decoder, IR, encoder/model, ELF, VM, Linux ABI, compiler and IPC |
| x86-64 ASan + UBSan | 1,361 / 1,361 | 99,669 | Instrumented main suite and separate worker/cache probes, no sanitizer report |
| x86-64 TSan | 1,361 / 1,361 | 99,285 | Instrumented main suite, queue cancellation/rejoin, process worker and concurrent publication, no race report |
| QEMU U54 RV64GC | 1,391 / 1,391 | 102,157 | Generated scalar code, canonical SIMD helpers, budgets, links, faults |
| QEMU optional RVA23 scalar | 1,391 / 1,391 | 103,223 | Zba/Zbb/Zbs/Zicond enabled, RVV disabled |
| QEMU RVV 1.0, VLEN=128 | 1,403 / 1,403 | 103,363 | Vector code runs, 32 dirty Q registers recovered across a SEW change |
| QEMU RVV 1.0, VLEN=256 | 1,403 / 1,403 | 103,363 | Same complete guest observations and dirty-Q recovery at twice the vector length |
| Native RV64 (K3 X100), RVA23 | 1,403 / 1,403 | 103,352 | RV64 JIT, Direct-VA protection faults, SMC, RAS, 32 dirty Q registers, LSE atomics, thunks and desktop Linux calls |

Native RV64 and each emulated RV64 tier observed 1,096 interpreter/JIT comparisons at 1,140 instruction boundaries across 294/294 registered helper forms. The host and RV64 decoder registry dumps matched for all 73 scalar IDs. Each vector fault probe recorded one direct fault, two vector configuration changes and 33 retired guest instructions. [Unit harness](../../tests/unit/main.c) / [RVV probes](../../tests/unit/rvv.c) / [Cross configurations](cross.md)

## AArch64 ISA coverage matrix

Instruction coverage is audited against the ARM A-profile machine-readable ISA specification (`A64` XML / `opcodesDB`) and GNU binutils AArch64 opcodes, and advertised consistently via `AT_HWCAP = 0x0810a983`, `AT_HWCAP2 = 0x80`, and `ID_AA64ISAR0_EL1` / `ID_AA64ISAR1_EL1`. [ELF auxv](../../src/os/format/elf/stack.c) / [System registers](../../src/isa/aarch64/exec/system.c) / [Helper catalogue](../../src/isa/aarch64/decode/helper_forms.def)

| ISA group / extension | Feature flag | Status | Verified instructions / notes |
| --- | --- | --- | --- |
| ARMv8.0 Base Integer & Control | baseline | Complete | All 73 scalar opcodes (branches, `ADR`/`ADRP`, `ADD`/`SUB`/`ADC`/`SBC`, bitfield, shifts, `MADD`/`MSUB`/`SMULH`/`UMULH`/`SDIV`/`UDIV`, `CSEL`/`CCMP`, `CLZ`/`CLS`/`RBIT`/`REV*`, `LDR`/`STR`, `LDP`/`STP`/`LDPSW`, integer `LDNP`/`STNP`, literal `LDR`/`LDRSW`/`PRFM`, `PRFUM`/`PRFM` reg, `SVC`/`BRK`/`HLT`, `DMB`/`DSB`/`ISB`/`HINT`) |
| ARMv8.0 Exclusive Load/Store | baseline | Complete | `LDXR`/`LDAXR`/`STXR`/`STLXR` (`B`/`H`/`W`/`X`), `LDXP`/`LDAXP`/`STXP`/`STLXP` (64/128-bit pairs), `CLREX`, `LDAR`/`STLR` (`B`/`H`/`W`/`X`) |
| ARMv8.0 Scalar FP & Advanced SIMD (NEON) | `FP`, `ASIMD` | Broad EL0 | Scalar/vector FP arithmetic, `FMA`/`FMIN`/`FMAX`/`FMINNM`/`FMAXNM`, pairwise/across-vector reductions, `FRINT*`, `FCVT*`/`SCVTF`/`UCVTF`, `LDR`/`STR`/`LDNP`/`STNP` `B/H/S/D/Q`, `VLDR` literal, `LD1..4`/`ST1..4` multi/single-lane/replicate, `TBL`/`TBX`, `ZIP`/`UZP`/`TRN`, `EXT`, `REV*`, `BIT`/`BIF`/`BSL`, `CNT`, saturating/widening/narrowing/rounding shifts & arithmetic, `PMULL` 8-bit |
| ARMv8.1 LSE Atomics (`FEAT_LSE`) | `ATOMICS` | Complete | `LDADD`, `LDCLR`, `LDEOR`, `LDSET`, `LDSMAX`, `LDSMIN`, `LDUMAX`, `LDUMIN`, `SWP`, `CAS`, `CASP` across 1/2/4/8-byte (and 8/16-byte pair) widths and all acquire/release orderings |
| ARMv8.0/8.1 `FEAT_CRC32` | `CRC32` | Complete | Table-driven `CRC32{B,H,W,X}` and `CRC32C{B,H,W,X}` |
| ARMv8.2 `FEAT_DotProd` | `ASIMDDP` | Complete | `SDOT` and `UDOT` vector and indexed-element forms (`.2s`/`.4s`) |
| ARMv8.3 `FEAT_LRCPC` | `LRCPC` | Complete | `LDAPR`, `LDAPRH`, `LDAPRB` release-consistent acquire loads |
| ARMv8.3 `FEAT_JSCVT` | `JSCVT` | Complete | `FJCVTZS` exact JavaScript double-to-int32 conversion with `NZCV` flags |
| ARMv8.4/8.5 `FEAT_FlagM` & `FEAT_FlagM2` | `FLAGM`, `FLAGM2` | Complete | `CFINV`, `RMIF`, `SETF8`, `SETF16`, `AXFLAG`, `XAFLAG` |
| ARMv8.5 `FEAT_FRINTTS` & `FEAT_SB` | baseline / `SB` | Complete | `FRINT32Z`/`FRINT32X`/`FRINT64Z`/`FRINT64X` and `SB` speculation barrier |
| EL0 System Registers (`FEAT_IDST`) | `CPUID` | EL0 subset | `TPIDR_EL0`, `CTR_EL0`, `DCZID_EL0`, `CNTFRQ_EL0`, `CNTVCT_EL0`, `FPCR`, `FPSR`, `NZCV`, `MIDR_EL1`, `ID_AA64{PFR0,ISAR0,ISAR1,MMFR0}_EL1`, `DC ZVA`/`CVAU`/`CIVAC`/`CVAC`/`CVAP`, `IC IVAU` |
| Out-of-profile extensions | unadvertised | Not enabled | `SVE`/`SVE2`/`SME`, `AES`/`SHA1`/`SHA2`/`SHA3`/`PMULL128` crypto, `FP16`/`BF16`, `PAC`/`BTI`/`MTE`, `FEAT_LRCPC2` (`LDAPUR`/`STLUR`), `FEAT_LSE2` |

## Per-capability records

The instruction ledger contains one row per corpus word. Use the case name to find initial-state overrides, assembly and the specified observation in the corpus. The row records encoding, scalar ID or helper form, native eligibility, IR operation sequence, exit tag and full expected observation SHA-256. D0 declares an expected classification. D1/D2 rows share the digest of the complete case, including the commit frontier. These execution observations were verified on x86-64, the four emulated RV64 tiers and native RV64 hardware. A helper fallback is included in those end-to-end results. [1,208 instruction rows](instructions.tsv) / [Input corpus](../../tests/oracle/corpus.tsv) / [Source classifiers](../../src/compile/frontend/aarch64/lift.c)

The contract ledger indexes individual IR operations and terminators, dispatched syscall numbers, CLI controls, native encodings, recovery paths and IPC/disk formats. Each row names its source, test anchor, expected behavior, executed tiers and test-source SHA-256. Encoder rows have an encoding/model result. The RV64 execution evidence comes from the native boundary suites and guest workloads. The documentation gate regenerates the instruction inventory, checks the contract anchors and verifies the test-source hashes. [Contract ledger](contracts.tsv) / [IR numbering](../specs/decode-ir.md) / [CLI details](../cli.md)

The corpus SHA-256 is `1cadd6e86c605e26b2321aff9efa8f1e1537601e3a40f9f82a9d0ff17ddb296f`. The kernel's one-round output SHA-256 is `f32b9861c70bd5a6b3dd380fd16a791cd6d59d60ce0e319f7f3868ff5fd746c1`. The 1,024-round output is `f51ca554fe0b41401c857a1304d02e008c56d2e8f1c1cd1ea213b1efec761925`. Compiler pools with 1, 2 and 8 workers produced `3b6d58ca2bd34083c40258983fde52e7ee6dd81e9f766d254743b265a0388c9d` for the same 64 frozen requests. [Oracle method](oracle.md) / [Compiler workload](../../tests/compiler/throughput.c)

## Integration and release evidence

| Gate or capability | Observed result | Reproduction source |
| --- | --- | --- |
| Strict host and release builds | Library, CLI and sibling worker linked with the selected C23 driver | [Root Makefile](../../Makefile) |
| D0-D2 oracle | 75 assembled decode cases, 1,070 D1 and 26 D2 comparisons, 294/294 helper forms, 1,094 exact observations and two specified pair frontiers | [Oracle driver](../../tests/oracle/main.c) |
| RVV arithmetic, memory and immediates | 73 Q arrangements plus 73 overlap cases, 40 Q-memory forms and 12 immediate masks | [RVV catalogue check](../../tests/unit/rvv.c) |
| Profile limits | Single guest task, rooted file inputs, bounded scratch writes, implemented AArch64 EL0 subset. Guest threads, full Linux signals, SVE and SME outside profile. | [Guest profile](../guest-profile.md) |
| Linux ELF fixtures | 12/12 matched golden exit and both streams on AArch64 QEMU, x86 interpreter and RV64 interp/JIT/auto, 60 executions | [Fixture checks](../../tests/integration/fixtures.sh) |
| Local/process compiler x local/process executor | Four dynamic ABI executions passed, including fixed mremap, page discard, pipe I/O, TLS, entropy and output | [Mode matrix](../../tests/integration/modes.sh) |
| Worker lifecycle and IPC | Killed and timed-out workers replaced. Sealed result, generation/ID mismatch, truncated payload, stale mapping and disconnect paths exercised. | [Worker probes](../../tests/integration/worker.sh) |
| Persistent packs | 16 writers completed 320 validated publications. Budget pruning, corrupt header, repair, fresh hit and disabled cache exercised. | [Cache checks](../../tests/integration/cache.sh) |
| AOT and warm loader | Six byte-identical bundles across two compiler transports and 1/2/8 workers. Fresh dynamic hit used zero compile requests, a lazy member failure rebuilt cleanly, and repeated images observed the original initializer. | [AOT checks](../../tests/integration/aot.sh) |
| Region and profiler diagnostics | Demand successors and region outcome reached stderr. Each perf-map symbol had a raw code file matching its advertised size. | [Diagnostic check](../../tests/integration/diagnostics.sh) |
| Dynamic applications | Lua, LZ4, four xxHash modes, SQLite, dynamic C++ and a runtime-loaded plugin matched all streams and status on 40/40 runs. All four frontier probes produced their expected results. | [Application evidence](../ecosystem.md) |
| CoreMark and Embench | Official duration and CRCs passed on four tiers. All 19 hosted workloads returned zero with identical streams on all four. | [Scalar workloads](benchmarks.md) |
| Kernel | 6,144 bytes equal across seven execution modes against a separately built scalar result. GC recorded zero vector instructions and both RVV modes issued vector instructions. | [NEON gate](../../tests/neon/Makefile) |
| Standalone timings | Validated release measurements for CoreMark, all Embench rows, the chained vector kernel and cold/fresh/reused startup | [Benchmark methodology](benchmarks.md) |
| Offline archives | RV64GC, RVA22, and RVA23 kits verified individually. Static/dynamic launchers, packaged worker, fixtures, private AOT, native/translated workloads and damaged-manifest rejection passed. | [Clean-directory test](../../tests/integration/package.sh) |
| Documentation and names | Executed manual examples, resolved internal links and checked the instruction and contract ledgers. The distribution audit also scans file names, archive members, manifests and binary strings. | [Documentation checker](../../tools/check/docs.py) / [Name checker](../../tools/check/names.sh) |

A second build started with an empty output directory using Clang 18 and the RV64 GCC 14 cross toolchain. The release build, host, sanitizer, oracle, native-code, cross-fixture and kernel checks passed. A separate check relinked each packaged launcher from its shipped objects and library, ran the hello guest and executed the packaged vector and startup benchmarks using the kit's own RV64 library prefix.

The application matrix records the full output hashes, guest library dependencies and measured limits for guest threads, signals, process creation and sockets. The hot-path measurements compare the optimized release with the earlier build on the same emulated CPU. The native RV64 sweep used the same distributable workload inputs. [Ecosystem results](../ecosystem.md) / [Native qualification procedure](rv64-kit.md)

On the reference board, 12/12 ELF fixtures matched their stdout, stderr and exit status across native GCC and Clang builds. All 19 Embench programs passed. The kernel matched all 6,144 reference bytes. The ten application output digests cover Lua, LZ4 compression and decompression, four xxHash modes, SQLite, the C++ exception test and a dynamically loaded plugin. Native RV64 unit runs exercised the shim with local and process executors. Both native GCC and Clang builds passed all 1,144 unit cases. The separately linked native oracle passed 75 D0 classifications, 841 D1 and 17 D2 cases with 856 exact observations, two specified pair-fault frontiers and 170/170 helper entries. The reference used a reserved 4 GiB guest address range for the corpus observation mappings. [Hardware record](rv64-kit.md) / [Application hashes](../../tests/apps/stdout.sha256)
