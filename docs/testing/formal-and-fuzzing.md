# Formal Verification and Continuous Fuzzing

CRaft64 combines SMT-backed formal proofs, exhaustive C23 implementation checks, coverage-guided libFuzzer harnesses under ASan/UBSan, and a multi-threaded native RV64 differential fuzzer to verify translation soundness, memory safety, and architectural equivalence.

## 1. Formal Verification (`formal` target)

The formal suite consists of two complementary layers under `tests/formal/`:

1. **Dual-Solver Bit-Vector SMT Proofs (`tests/formal/prove.py`)** - 62 `QF_BV` theorems checked independently by both **Z3** and **cvc5** (all must return `unsat` on the negated property):
   - **AArch64 NZCV Flags & Branch Lowering (14 theorems)**: 32-bit and 64-bit `ADDS`/`SUBS` carry (`C`) and signed overflow (`V`) formulas, `CMN` constant signed-comparison equivalence, all 16 `B.cond` predicates (including lazy subtract-compare bypasses), `Zbb` `MIN`/`MAX` fusion soundness, disjointness of 32-bit vs 64-bit deferred `flag_kind` encoding, and `CCMP`/`CCMN` two-branch lowering equivalence.
   - **Lowering & ISA-Extension Equivalences (15 theorems)**: Zicond `czero.eqz`/`czero.nez` branchless `CSEL` and sign-mask `AND`, `UBFM`/`SBFM`/`BFI`/`EXTR` bitfield/rotate extraction, `REV16`/`REV32`/`REV64` byte reversals, `Zba` `SH1ADD`/`SH2ADD`/`SH3ADD`/`ADD.UW`, `Zbb` `ROL` via negated `ROR`, `Zbs` `BSET`/`BCLR`/`BINV`/`BEXT`, and `TBZ`/`TBNZ` `BEXTI` vs shift-signbit lowering.
   - **SSA Upper-Bits & 32-bit Canonicalization (3 theorems)**: soundness of `C64_UPPER_ZERO` elision on 32-bit bitwise/comparison operations, `rv_is_sign32` canonicalization across `ADDW`/`SUBW`, and zero-extension safety across 32-bit-to-64-bit transitions.
   - **Direct-VA Aperture, Guard Zone, TLB & W^X Safety (10 theorems)**: aperture bounds (`C64_APERTURE = 32 GiB`), `C64_VA_BIASED` wrap-free bias addition, guard-page index safety, non-overflowing page-range permission queries, W^X exclusivity, 16-byte page-crossing `BEXTI #12` check, collision-free 48-bit `hi_tlb` page tags, Direct-VA `LUI+LO12` constant address folding, and 256K-entry XOR chain-table hash injectivity.
   - **RVV / NEON Vector Lowering Identities (8 theorems)**: 4-register `TBL`/`TBX` index-range partitioning, `UABD`/`SABD` via `MAX - MIN` across 8/16/32/64-bit lanes, `UADDLP`/`SADDLP` split-lane widening without overflow, and overflow-free `UHADD`/`URHADD` halving average identities.
   - **RV64 Instruction Encoding Bijections (6 theorems)**: B-type branch, J-type `JAL`, I-type/S-type 12-bit signed immediates, U-type 20-bit upper immediates, and `AUIPC+ADDI` 32-bit PC-relative offset split/reconstruction.
   - **ABI, SWAR, Reassociation & Concurrency Invariants (6 theorems)**: 8-page SWAR permission-word equivalence in `c64_fast_direct_ptr`, 32-bit `ioctl` command truncation invariance under musl sign-extension, 64-bit `C64_I64` displacement folding associativity, the 32-bit `C64_I32` no-wrap precondition, sub-word `STXR` word-CAS bit-masking equivalence, and zero-false-negative Bloom filter invariance for SMC tracking.

2. **Executable C23 Implementation Bridge (`tests/formal/check_impl.c`)** - linked directly against `libcraft64.a`:
   - Exhaustive roundtrip bijection checks over all **4,096** RV64 B-type displacements, all **1,048,576** J-type `JAL` displacements, all **4,096** I/S-type immediates, all **65,536** 16-bit RVC compressed encodings (`rv_expand_compressed`), all `rv_scalar()` bitmanip/Zicond ops (`Zba`/`Zbb`/`Zbs`/`Zicond` ISA gating), and all RVV `rv_vset`/`rv_vmem`/`rv_vseg` widths and segment counts.
   - Decoder/helper partition invariant: verifies that scalar `c64_decode()` and non-scalar `c64_helper_classify()` are strictly disjoint (`overlap == 0`), every classified helper satisfies `c64_helper_verify()`, and every compiled artifact passes `c64_artifact_validate()` across RV64GC, RVA22, RVA23, RVV 1.0, and Direct-VA modes.
   - Multi-block CFG multi-tier compile/validate/wire roundtrip: compiles, validates, and wire-roundtrips realistic basic-block loops, nested diamonds with `CSEL`/`CCMP`, `FCMP`+`TBZ`+`Zicond`, leaf `BL`+`RET` inlining, and NEON loops across 7 ISA/VA flag tiers.

```sh
make formal
```

## 2. Host Coverage-Guided libFuzzer (`fuzz-smoke` target)

Five Clang libFuzzer harnesses under `tests/fuzz/` link against an isolated `build/fuzz/libcraft64.a` built with `-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all` so SanitizerCoverage instruments the entire runtime:

| Harness | Target Surface | Checked Invariants |
| --- | --- | --- |
| `tests/fuzz/fuzz_decode_lift_jit.c` | Decoder, helper classifier, single-block lifter, IR verifier/optimizer, RV64/RVV JIT, artifact validator & wire codec | Scalar/helper disjointness, `c64_helper_verify`, `c64_artifact_validate`, encode/decode roundtrip across 6 ISA/VA flag presets |
| `tests/fuzz/fuzz_ir_opt_jit.c` | Multi-block CFG superblocks (diamonds, nested skips, loops, `SIDE_EXIT`, `BL`+`RET`), `c64_region_forward`, `c64_ir_fold`, RV64/RVV lowering | IR verification, compilation determinism (identical digest on recompile), `c64_artifact_validate`, wire codec roundtrip across 5 open-chain tiers |
| `tests/fuzz/fuzz_elf_loader.c` | ELF64 parser, function discovery, VM segment mapper, initial stack builder | Memory safety, leak freedom, bounded mapping rejection on malformed ELF inputs |
| `tests/fuzz/fuzz_artifact_codec.c` | Untrusted wire artifact decoder, validator, baseline verifier, re-encoder | Zero crashes/UB/leaks on arbitrary wire blobs; validated artifacts survive re-encode/decode |
| `tests/fuzz/fuzz_interp_exec.c` | Sandboxed AArch64 interpreter across scalar, FP, NEON, Crypto, SVE/SVE2, MOPS | Bounded execution (`BRK #0` sentinel, 64-insn budget), zero ASan/LSan/UBSan violations |

Run the bounded local sanitizer smoke (`FUZZ_SMOKE_TIME` controls seconds per harness):

```sh
make -j"$(nproc)" fuzz-smoke FUZZ_SMOKE_TIME=2
```

## 3. Continuous Native RV64 Differential, Exception & Interrupt Fuzzing (`rv64_diff_fuzz`)

`tests/fuzz/rv64_diff_fuzz.c` and its shared generators `tests/fuzz/fuzz_gen.h` + `tests/fuzz/fuzz_gen_ext.h` build a zero-dependency, multi-threaded native RV64 fuzzer (`build/rv64/craft64-rv64-fuzz`) that executes randomized AArch64 programs up to 64 instructions in both **CRaft64 Interpreter** and **CRaft64 Native RV64/RVV JIT** across `C64_VA_AUTO`, `C64_VA_BIASED`, and `C64_VA_PORTABLE`, plus periodic ELF/artifact codec fuzzing:

- **Full-ISA instruction pool (`73/73` scalar opcodes + `348/350` deterministic helper forms)**: combines targeted semantic generators with a table-driven synthesizer over `src/isa/aarch64/decode/helper_forms.def` (excluding only hardware-nondeterministic `RNDR` and `CNTVCT`), covering scalar integer/bitfield/CRC32/MOPS/FLAGM/DIT/HBC, all memory/exclusive/LSE/LRCPC/CASP/LDXP-STXP atomics, full scalar/vector FP (`FRINT32/64`, `FP16` conversions, `FJCVTZS`, `FMA`, `FPCR` rounding modes), AdvSIMD/NEON (integer/FP/scalar-`D`/by-element/saturating/widening/narrowing/DotProd/RDMA/FCMA/BF16/I8MM/`TBL`/`TBX`/`LD1`-`LD4`), Crypto (AES/PMULL64/SHA1/SHA256/SHA3), and all 8 ARMv9 SVE/SVE2 families (`-m sve`).
- **Multi-block CFG mode (`-m cfg`)**: generates nested if-then-else diamonds, bounded `SUBS+B.NE` and `SUB+CBNZ` countdown loops with internal branches and memory/SIMD ops, leaf `BL`+`RET` call chains, indirect `ADR+BR`/`ADR+BLR` dispatch, bounded `LDAXR+STLXR` retry loops, and chained basic blocks.
- **Synchronous exception & fault recovery mode (`-m exc`)**: maps a dedicated read-only page (`FUZZ_RO_ADDR`) and unmapped guard gaps alongside RW guest RAM (with `DC ZVA` enabled), generating `SVC #imm16`, `BRK #imm16`, `UDF`/unallocated traps, read-only page writes (scalar/LSE/NEON/`DC ZVA`/`MOPS`/`SVE`), unmapped accesses, cross-page boundary-straddling faults (`LDP`/`STP`/`LDR Q`/`ST1` post-index writeback rollback), and NX execute faults - then simulating deterministic guest exception/signal handlers (`apply_exc_handler`) and resuming both interpreter and JIT to verify post-exception continuation.
- **Asynchronous host interrupt mode (`-m irq`)**: runs a background pacer thread delivering real `SIGUSR1` signals into executing JIT worker threads (`on_async_irq` -> `c64_signal_interrupt(ucontext)`), exercising both budgeted (`exact=2`) and open-budget threaded `async_irq` (`exact=4`) preemption, clearing and resuming on every `C64_EXIT_LIMIT`, and asserting bit-identical final state and memory against the un-interrupted interpreter oracle.
- **Multi-threaded shared-JIT mode (`-m mt`)**: spawns 2-4 barrier-synchronized guest threads sharing a single `c64_vm` and `c64_jit` backend (`c64_engine_create_thread_with_jit`) to verify both (a) disjoint-slice parallel execution of hot shared blocks bit-for-bit against the single-threaded interpreter, and (b) exact shared-memory atomic counter invariants under concurrent `LDADDAL` (32/64-bit), `CASAL`, and `LDAXR`/`STLXR` contention.
- **Host fatal-signal capture & crash durability**: installs an async-signal-safe crash handler (`SIGILL`, `SIGFPE`, `SIGABRT`, plus fallback chaining behind CRaft64's Direct-VA `SIGSEGV`/`SIGBUS` handler) that records signal, `si_code`, `si_addr`, host `pc`, RV64 instruction words, `vtype`/`vl`, `base_seed`, worker `tid`/`iter`/`rng`, and the active `fuzz_case` (persisted via `fsync` to `crash.log` and `crash.log.repro`). Mismatch `.repro`/`.txt` files and `status.json` checkpoints (`base_seed`, per-worker `worker_iters[]` and `worker_rng[]`) are likewise written atomically with `fsync`.

For every differential test case, the oracle asserts bit-for-bit equality of exit kind, `pc`, `origin_pc`, `svc_immediate`, fault metadata `(kind, access, address)`, `x0..x30`, `sp`, `nzcv`, `tpidr_el0`, `fpcr`, `dit`, `v0..v31`, `sve_p0..15`, `sve_ffr`, and all 8 KiB of guest data memory. Any divergence is deduplicated and saved as a self-contained `.repro` binary and `.txt` diff under `<workdir>/crashes/` for deterministic replay via `--repro <file>`. If a remote board hangs or resets before saving a crash file, the exact pre-hang worker window can be deterministically replayed from the last mirrored `status.json` checkpoint via `--replay-rng <tid>:<iter>:<rng_hex>:<count>` (and `--portable-va` isolates JIT codegen from Direct-VA `memfd` mappings when triaging platform/kernel memory issues).

### Local QEMU RVV 1.0 Smoke

Runs `mixed`, `cfg`, `exc`, `irq`, and `mt` campaigns under QEMU RVA23 + RVV 1.0 (`VLEN=256`):

```sh
make rv64-fuzz-smoke
```

### Dedicated-Core Remote RV64 Fleet (`tests/fuzz/fleet.sh`)

To run continuous background fuzzing on one or more RV64 Linux boards without disturbing interactive or benchmark workloads, `tests/fuzz/fleet.sh` pins each worker to dedicated cores (`FUZZ_CPUS=4-7`, `FUZZ_THREADS=4`, i.e., half of an 8-core board), applies `nice -n 19`, `ionice -c 3`, and `oom_score_adj`, stages binaries atomically, archives every deployed binary (content-addressed by SHA-256) and `manifest.json` on the control host (`FUZZ_ARCHIVE_DIR`, default `build/fuzz-runs`), and assigns complementary campaign modes (`mixed`, `exc`, `irq`, `cfg`, `mt`) across boards. Run `watch` on the control host to continuously mirror `status.json` (`checkpoints.jsonl`), `crash.log*`, and `crashes/*.repro` off-board and emit `INCIDENT.txt` immediately if a board crashes or becomes unreachable:

```text
FUZZ_HOSTS="<host1> <host2> <host3>" ./tests/fuzz/fleet.sh deploy
FUZZ_HOSTS="<host1> <host2> <host3>" ./tests/fuzz/fleet.sh watch
FUZZ_HOSTS="<host1> <host2> <host3>" ./tests/fuzz/fleet.sh status
FUZZ_HOSTS="<host1> <host2> <host3>" ./tests/fuzz/fleet.sh collect
FUZZ_HOSTS="<host1> <host2> <host3>" ./tests/fuzz/fleet.sh stop
```

[Testing guide](README.md) / [Back to documentation](../README.md)
