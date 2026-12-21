# Capability and verification ledger

CRaft64 (targeting Linux 6.6+ on `main` and the latest 3 tagged releases) is verified continuously on x86-64 Linux, RV64 Linux user-mode emulation (RV64GC, Zba/Zbb/Zbs/Zicond, and RVA23 RVV 1.0 VLEN 128/256/512/1024, plus formal SMT and 16384-bit VRF checks), and native RV64 Linux hardware (reference testbed: SpacemiT K3 X100 with VLEN=256 and `Zba`, `Zbb`, `Zbs`, `Zicond`).

## Evidence by configuration

All registered unit, sanitizer, oracle, worker, cache, CLI, and package suites must pass with zero failures across each tier:

| Configuration | Execution evidence |
| --- | --- |
| x86-64 Linux | Interpreter, decoder, IR, encoder/model, ELF, VM, Linux ABI, compiler and IPC |
| x86-64 ASan + UBSan | Instrumented main suite and separate worker/cache probes, no sanitizer report |
| x86-64 TSan | Instrumented main suite, queue cancellation/rejoin, process worker and concurrent publication, no race report |
| QEMU U54 RV64GC | Generated scalar code, canonical SIMD helpers, budgets, links, faults |
| QEMU optional RVA23 scalar | Zba/Zbb/Zbs/Zicond enabled, RVV disabled |
| QEMU RVV 1.0 (VLEN 128..1024) | Vector code runs, 32 dirty Q registers recovered across SEW changes, wide-VLEN poison/small-mem probes |
| Native RV64 (K3 X100), RVA23 | RV64 JIT, Direct-VA protection faults, SMC, RAS, 32 dirty Q registers, LSE atomics, thunks and desktop Linux calls |

Native RV64 and every emulated RV64 tier verify interpreter/JIT equivalence across all registered scalar opcodes and helper forms, plus vector fault recovery. [Unit harness](../../tests/unit/main.c) / [RVV probes](../../tests/unit/rvv.c) / [Cross configurations](cross.md)

## AArch64 ISA coverage matrix

Instruction coverage is audited against the ARM A-profile machine-readable ISA specification (`A64` XML / `opcodesDB`) and GNU binutils AArch64 opcodes, and advertised consistently via `AT_HWCAP`, `AT_HWCAP2`, and `ID_AA64ISAR0_EL1` / `ID_AA64ISAR1_EL1`. [ELF auxv](../../src/os/format/elf/stack.c) / [System registers](../../src/isa/aarch64/exec/system.c) / [Helper catalogue](../../src/isa/aarch64/decode/helper_forms.def)

| ISA group / extension | Feature flag | Status | Verified instructions / notes |
| --- | --- | --- | --- |
| ARMv8.0 Base Integer & Control | baseline | Complete | Full base scalar set (branches, `ADR`/`ADRP`, `ADD`/`SUB`/`ADC`/`SBC`, bitfield, shifts, `MADD`/`MSUB`/`SMULH`/`UMULH`/`SDIV`/`UDIV`, `CSEL`/`CCMP`, `CLZ`/`CLS`/`RBIT`/`REV*`, `LDR`/`STR`, `LDP`/`STP`/`LDPSW`, integer `LDNP`/`STNP`, literal `LDR`/`LDRSW`/`PRFM`, `PRFUM`/`PRFM` reg, `SVC`/`BRK`/`HLT`, `DMB`/`DSB`/`ISB`/`HINT`) |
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

The instruction ledger contains one row per corpus word. Use the case name to find initial-state overrides, assembly and the specified observation in the corpus. The row records encoding, scalar ID or helper form, native eligibility, IR operation sequence, exit tag and full expected observation SHA-256. D0 declares an expected classification. D1/D2 rows share the digest of the complete case, including the commit frontier. These execution observations were verified on x86-64, the emulated RV64 tiers and native RV64 hardware. [Instruction ledger](instructions.tsv) / [Input corpus](../../tests/oracle/corpus.tsv) / [Source classifiers](../../src/compile/frontend/aarch64/lift.c)

The contract ledger indexes individual IR operations and terminators, dispatched syscall numbers, CLI controls, native encodings, recovery paths and IPC/disk formats. Each row names its source, test anchor, expected behavior, executed tiers and test-source SHA-256. The documentation gate regenerates the instruction inventory, checks the contract anchors and verifies the test-source hashes. [Contract ledger](contracts.tsv) / [IR numbering](../specs/decode-ir.md) / [CLI details](../cli.md)

## Integration and release evidence

| Gate or capability | Observed result | Reproduction source |
| --- | --- | --- |
| Strict host and release builds | Library, CLI and sibling worker linked with the selected C23 driver | [Root Makefile](../../Makefile) |
| D0-D2 oracle | All D0 decode classifications, D1/D2 observations, pair frontiers, and registered helper forms verified against QEMU | [Oracle driver](../../tests/oracle/main.c) |
| RVV arithmetic, memory and immediates | All vector Q arrangements, overlap cases, Q-memory forms and immediate masks verified | [RVV catalogue check](../../tests/unit/rvv.c) |
| Profile limits | Single guest task, rooted file inputs, bounded scratch writes, implemented AArch64 EL0 subset in `--sandbox` mode. | [Guest profile](../guest-profile.md) |
| Linux ELF fixtures | All fixtures matched golden exit and stdout/stderr across AArch64 QEMU, x86 interpreter and RV64 interp/JIT/auto | [Fixture checks](../../tests/integration/fixtures.sh) |
| Local/process compiler x local/process executor | Four dynamic ABI executions passed, including fixed mremap, page discard, pipe I/O, TLS, entropy and output | [Mode matrix](../../tests/integration/modes.sh) |
| Worker lifecycle and IPC | Killed and timed-out workers replaced. Sealed result, generation/ID mismatch, truncated payload, stale mapping and disconnect paths exercised. | [Worker probes](../../tests/integration/worker.sh) |
| Persistent packs | Concurrent writers completed validated publications with budget pruning, corrupt header repair, fresh hit and disabled-cache checks. | [Cache checks](../../tests/integration/cache.sh) |
| AOT and warm loader | Byte-identical bundles across compiler transports and 1/2/8 workers; fresh dynamic hit used zero compile requests and lazy member failure rebuilt cleanly. | [AOT checks](../../tests/integration/aot.sh) |
| Region and profiler diagnostics | Demand successors and region outcome reached stderr; each perf-map symbol matched its raw code size. | [Diagnostic check](../../tests/integration/diagnostics.sh) |
| Dynamic applications | Lua, LZ4, four xxHash modes, SQLite, dynamic C++ and a runtime-loaded plugin matched all streams and status, plus frontier probes. | [Application evidence](../ecosystem.md) |
| CoreMark and Embench | Official duration and CRCs passed; all 19 hosted Embench workloads exited zero with empty output. | [Scalar workloads](benchmarks.md) |
| Kernel | Output matched reference bytes across scalar, interpreter, RV64GC and RVV modes. | [NEON gate](../../tests/neon/Makefile) |
| Standalone timings | Validated release measurements for CoreMark, Embench, UnixBench, NEON, apps, games and startup. | [Benchmark methodology](benchmarks.md) |
| Offline archives | RV64GC, RVA22, and RVA23 kits verified individually, including launchers, worker, fixtures, private AOT and damaged-manifest rejection. | [Clean-directory test](../../tests/integration/package.sh) |
| Documentation and names | Executed manual examples, resolved internal links and checked the instruction and contract ledgers, plus distribution name audit. | [Documentation checker](../../tools/check/docs.py) / [Name checker](../../tools/check/names.sh) |

All native RV64 qualification suites (ELF fixtures, Embench, NEON kernel, dynamic applications, unit tests, and native oracle) are also verified across native GCC and Clang builds on the reference board. [Hardware record](rv64-kit.md) / [Application hashes](../../tests/apps/stdout.sha256)
