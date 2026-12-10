# Testing Methodology and Suite Guide

CRaft64 treats translation correctness, signal-safe fault recovery, W^X integrity, and multi-threaded memory ordering as continuous verification gates. Every test harness, oracle corpus, formal prover, fuzzer, and benchmark runner lives under `tests/` grouped by verification domain, keeping `tools/` dedicated to build, packaging, deployment, runtime helpers, and static repository checks.

## Verification Pyramid

| Layer | Scope & Invariants | Primary Targets |
| --- | --- | --- |
| **1. Unit & Module Tests** | Decoder, SSA IR verifier/optimizer, RV64/RVV lowering, block cache, superblock chaining, Direct-VA/fault recovery, ELF loader, Linux syscall layer, IPC, compiler worker | `check`, `rv64-test` |
| **2. Architectural Oracle** | Golden AArch64 fixture corpus (scalar, FP, NEON, crypto, atomics, SVE/SVE2, MOPS, faults) checked against reference execution and replay hashes | `oracle-check`, `check` |
| **3. Integration & Desktop** | CLI modes, `binfmt_misc`, wire artifact compatibility, multi-threaded desktop syscalls (`clone`, `fork`, `execve`, signals, futex, epoll, VFS, IPC, sockets, graphics thunks), app/game smoke | `desktop-test`, `rv64-desktop-test`, `package-test` |
| **4. Sanitizer Gates** | Memory safety, leak freedom, undefined behavior, and concurrent data-race detection across single-threaded, multi-threaded, and desktop paths | `sanitize` (ASan+UBSan), `tsan` (Clang TSan) |
| **5. Multi-Tier RV64 Matrix** | Cross-compiled unit, desktop, and smoke suites verified across RV64GC, RVA22 (`Zba`/`Zbb`/`Zbs`), RVA23 (`Zicond`), and RVV 1.0 (`VLEN=128` and `VLEN=256`), plus offline native RV64 kits | `rv64-test`, `rv64-desktop-test`, `rv64-kit` |
| **6. Formal Verification** | 62 dual-solver (`z3` + `cvc5`) `QF_BV` SMT proofs covering flags, lowering, memory/TLB safety, RVV/NEON identities, encodings, and lock-free concurrency, plus exhaustive C23 implementation bridge checks | `formal` |
| **7. Fuzzing** | 5 Clang libFuzzer targets under ASan+UBSan and a multi-threaded native RV64 differential fuzzer covering expanded scalar/FP/NEON/atomic/crypto pools, multi-block CFGs, and concurrent shared-JIT threads | `fuzz-smoke`, `rv64-fuzz-smoke` |
| **8. Benchmarks & Hygiene** | Micro-benchmarks, CoreMark, Embench, NEON/RVV, syscall latency (`sysperf`), paired A/B comparisons, tab-indentation/link/contract/privacy audits | `bench`, `doc-check` |

## Directory Layout (`tests/`)

| Directory | Role |
| --- | --- |
| `tests/unit/` | C23 unit tests linked against `libcraft64.a` (`base`, `decode`, `ir`, `vm`, `cpu`, `elf`, `linux`, `binfmt`, `rv64`, `rvv`, `chain`, `artifact`, `fault`, `ipc`, `compiler`) |
| `tests/oracle/` | Golden AArch64 oracle corpus manifest, observer, and corpus freshness checker (`check-corpus.sh`) |
| `tests/integration/` | End-to-end runners for packaged RV64 smoke (`rv64-smoke.sh`) and wire-artifact cross-version verification (`wire.sh`) |
| `tests/formal/` | Dual-solver Z3 + cvc5 SMT-LIB2 theorem prover (`prove.py`) and exhaustive C23 implementation invariant checker (`check_impl.c`) |
| `tests/fuzz/` | Five Clang libFuzzer harnesses, shared structured AArch64/CFG generator (`fuzz_gen.h`), native RV64 differential/MT fuzzer (`rv64_diff_fuzz.c`), and fleet orchestrator (`fleet.sh`) |
| `tests/bench/` | Reproducible benchmark runners (`rv64-suite.sh`, `coremark.sh`, `embench.sh`, `neon.sh`, `startup.sh`, `ab.sh`, `measure.py`, `record.sh`, `scalar-pairs.py`) |
| `tests/concurrency/` | Multi-threaded desktop concurrency, futex, signal, and `fork`/`exec` stress tests |
| `tests/apps/`, `tests/games/`, `tests/weixin/` | Desktop application, FEX/game, and runtime compatibility smoke scripts |
| `tests/coremark/`, `tests/embench/`, `tests/neon/`, `tests/sysperf/` | Guest AArch64 benchmark workloads (CPU, vector, and syscall/IPC latency) |
| `tests/ipc/`, `tests/mt/`, `tests/compiler/` | Targeted integration fixtures for worker IPC, threading, and AOT/JIT compilation |
| `tests/fixtures/` | Cross-compiled AArch64 ELF and raw instruction fixtures consumed by unit, oracle, and integration suites |
| `tests/cli.sh` | CLI option, environment variable, AOT cache, and exit-status integration tests |

## Standard Workflows

### Fast Local Verification

Run the host unit/oracle/CLI suite, formal proofs, and repository hygiene checks after routine edits:

```sh
make -j"$(nproc)" check
```

### Full Pre-Release Gate

Before landing JIT, memory, concurrency, or syscall changes, run the complete host, sanitizer, formal, fuzzing, multi-tier RV64, packaging, and documentation targets in order:

| Stage | Targets / Scripts | Purpose |
| --- | --- | --- |
| Build & fixtures | `all`, `fixtures` | Host binaries and cross-compiled AArch64 ELF test fixtures |
| Host functional | `check`, `desktop-test` | Unit suite, oracle replay, CLI, and desktop syscall harnesses |
| Sanitizers | `sanitize`, `tsan` | ASan+UBSan and Clang TSan race detection |
| Formal & fuzz | `formal`, `fuzz-smoke`, `rv64-fuzz-smoke` | Dual-solver SMT proofs, C bridge, 5 libFuzzer targets, QEMU RV64 diff/CFG/MT smoke |
| Cross & package | `rv64-test`, `rv64-desktop-test`, `package-test` | Multi-tier RV64GC/RVA22/RVA23/RVV emulation and packaged tarball smoke |
| Docs & hygiene | `doc-check`, `tools/check/hygiene.sh`, `tools/check/names.sh` | Executable docs, tab indentation, link/contract/privacy audits |

### Adding New Tests

1. **Bug fixes in the decoder, IR, or RV64/RVV JIT**: add a minimal deterministic reproducer to the matching file under `tests/unit/` (e.g., `tests/unit/rvv.c` or `tests/unit/chain.c`) comparing interpreter and JIT outputs, and if the bug stems from an algebraic or bit-vector lowering assumption, add a companion `QF_BV` theorem to `tests/formal/prove.py`.
2. **Syscall or desktop threading changes**: add coverage under `tests/unit/linux.c` or `tests/concurrency/`, then verify under both `sanitize` and `tsan`.
3. **New AArch64 instruction forms**: add golden cases to `tests/oracle/` and generator coverage to `tests/fuzz/fuzz_gen.h`.
4. **Contract and hygiene invariants**: update `docs/testing/contracts.tsv` when changing tracked contract files and confirm zero warnings and strict Tab indentation via `./tools/check/hygiene.sh`.

## Detailed Verification Guides

- [Formal verification and continuous fuzzing](formal-and-fuzzing.md)
- [Oracle corpus and replay](oracle.md)
- [Cross-architecture testing](cross.md)
- [Native RV64 and offline verification kit](rv64-kit.md)
- [Benchmarks and performance evaluation](benchmarks.md)
- [Capability ledger and parity tracking](parity.md)

[Back to documentation](../README.md)
