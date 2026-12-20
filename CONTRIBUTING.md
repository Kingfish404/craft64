# Contributing to CRaft64

Thank you for your interest in contributing to **CRaft64**, an AArch64-to-RV64 Linux userspace compatibility runtime written in C23.

This guide summarizes repository conventions, coding and safety invariants, commit/PR expectations, local verification gates, and the GitHub CI checks required before merging.

## Ways to Contribute

- **Bug fixes & conformance**: AArch64/ARMv9 EL0 instruction semantics, oracle corpus cases, RV64/RVV 1.0 lowering, fault recovery, and Linux syscall or `--desktop` emulation fixes.
- **Performance & silicon enablement**: RV64 JIT register allocation, superblock chaining, Direct-VA / TLB tuning, host thunks, and board-agnostic support across RV64GC, RVA22, and RVA23 profiles.
- **Desktop applications & benchmarks**: New ARM64 application runbooks under [`app/`](app/README.md) and reproducible native RV64 measurements.
- **Documentation & tooling**: Clearer specs, packaging improvements, and CI/test automation.

Before starting a large change, review [Architecture](docs/architecture.md), [Build and distribution](docs/build.md), [Capability ledger](docs/testing/parity.md), and [Security policy](SECURITY.md), and open an issue to discuss design trade-offs.

## Development Setup

CRaft64 targets standard Linux development hosts (x86-64 or native RV64) using GNU Make and a C23 compiler (`clang-18` or `gcc-14`+). Cross-testing additionally uses AArch64 and `riscv64-linux-gnu` cross toolchains plus `qemu-user`.

See [Build and distribution](docs/build.md) for the full toolchain matrix, or use the reproducible container definitions in [`tools/cross/Dockerfile`](tools/cross/Dockerfile) and [`tools/cross/Dockerfile.riscv64`](tools/cross/Dockerfile.riscv64).

Quick smoke build on a Linux development host:

```sh
make -j"$(nproc)" all check
```

## Coding & Engineering Standards

### 1. Strict C23 & Zero External Runtime Dependencies

- All runtime code compiles with:
  ```text
  -std=c23 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wsign-conversion
  -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -fno-common
  ```
- Keep **zero external runtime dependencies** (`libc`, `libm`, `libdl`, and POSIX threads only).
- Floating-point semantics (`src/isa/aarch64/exec/fp.c`) require `-fno-fast-math -frounding-math -ffp-contract=off` and must preserve IEEE-754 / AArch64 NaN and rounding behavior.
- Host C codegen for RV64 tiers intentionally omits `v` from `-march` so compiler auto-vectorization cannot emit unaligned `vle{16,32,64}.v` accesses on strict-alignment RVV cores; generated JIT code probes `Zba`/`Zbb`/`Zbs`/`Zicond` and RVV 1.0 dynamically at runtime.

### 2. Safety, W^X & Concurrency Invariants

- **Strict W^X publication**: Never map JIT slabs simultaneously writable and executable (`RWX`). Code must be finalized and published cleanly before execution.
- **Signal-safe fault recovery**: Memory-fault recovery paths (Direct-VA and checked memory) must remain async-signal-safe and preserve exact guest architectural state.
- **Lock ordering**: Preserve the `exec_gate` -> `vm->lock` -> `fd_lock` lock hierarchy across all threading, `fork`/`execve`, and IPC paths.
- Any threading, atomic, VM, or IPC change must pass both ASan+UBSan (`sanitize` under Clang and GCC) and ThreadSanitizer (`tsan`).

### 3. Board-Agnostic RV64 Support

- Target ISA profiles (`rv64gc`, `rva22`, `rva23`) rather than overfitting build flags, directory layouts, or setup scripts to a single SoC or board.
- Use [`tools/rv64/detect-isa.sh`](tools/rv64/detect-isa.sh) for automatic `/proc/cpuinfo` ISA detection across RV64GC, RVA22, and RVA23 hardware.
- Verify JIT and memory changes across all five QEMU RV64 configurations (`rv64gc`, `rva22` scalar, `rva23` scalar, `rva23` RVV `VLEN=128`, and `rva23` RVV `VLEN=256`).

### 4. Contracts, Ledgers & Wire Compatibility

When modifying tracked interfaces or tests, update their corresponding ledgers in the same PR so CI gates stay consistent:

| Change | Required companion updates |
| --- | --- |
| AArch64 decoder opcodes / helpers | `tests/oracle/corpus.tsv`, `docs/testing/instructions.tsv` (`unit-tests --evidence`) |
| Linux syscall dispatch (`src/os/linux/syscall.c`) | `docs/testing/contracts.tsv`, `docs/specs/linux-abi.md` |
| Tracked unit tests referenced in `contracts.tsv` | Refresh the corresponding `test_source_sha256` column in `docs/testing/contracts.tsv` |
| CLI options or subcommands (`src/cli/options.c`, `src/cli/subcmd.def`) | `docs/cli.md`, `tools/completions/*` (checked by `tools/check/docs.py` and `tools/check/apps.py`) |
| Artifact keys / record wire format | `src/compile/artifact/validate.c`, `docs/specs/artifact-wire.md`, `tests/integration/wire.sh` |
| Version bump (`C64_VERSION` / `C64_CALVER` in `include/craft64/version.h`) | `CITATION.cff` (`version` & `date-released` fields) |

### 5. Documentation & Desktop Runbooks

- Keep documentation free of dates, private hostnames, personal usernames, and machine-specific paths.
- In `README.md` and `docs/**/*.md`, put executable `craft64`, `make`, or `qemu-*` command examples inside fenced shell blocks (not inline backticks) so `tools/check/docs.py` can validate them automatically.
- Follow [`app/README.md`](app/README.md) and [`app/schema.json`](app/schema.json) for desktop application runbooks (`<!-- schema: app.json -->` blocks are statically validated by `tools/check/apps.py` during `make doc-check` without executing shell blocks). Never install ARM64 payloads into host `/usr`, and preserve `[!CAUTION]` risk-confirmation banners where applicable.
- All repository files and release archives must pass `./tools/check/names.sh` with `0 findings`.

## Commit & Pull Request Guidelines

### Commit Messages

Follow the repository's Conventional Commits style (`<type>[(scope)]: <imperative summary>`):

- `feat`: new ISA coverage, runtime capability, or user-visible feature
- `fix`: bug fix or correctness regression fix
- `perf`: JIT, memory, thunk, or runtime performance improvement
- `refactor`: internal restructuring without behavior change
- `docs`: documentation, manuals, technical reports, or runbooks
- `test`: unit, oracle, integration, concurrency, or benchmark tests
- `ci`: GitHub Actions workflows or CI verification tooling
- `build`: Makefiles, packaging, or cross-compilation infrastructure
- `chore`: routine repository maintenance
- `revert`: reverting a previous commit

Examples matching this repository's history:

```text
feat: ARMv9-A ISA, RV64 JIT/desktop optimizations
fix(artifact): allow dead-side flag mask during artifact validation
docs: add preview technical report and engineering blog
ci: add fast hygiene gate and PR title validation
```

Keep subject lines concise (<= 72 characters), use the body to explain *why* and list verification evidence, and never commit `build/` outputs or local scratch directories.

### Single-Commit & Rebase-Only Policy

CRaft64 enforces a clean, linear commit history on `main`:

- **Exactly one commit per PR**: Every pull request must contain **exactly 1 commit**. If you make follow-up changes during review, fold them into that single commit (`git commit --amend` or `git rebase -i origin/main`) and force-push with lease (`git push --force-with-lease`).
- **Rebase, never merge**: Always update your branch with `git rebase origin/main`. Merge commits are rejected by `PR Lint`.
- **Rebase and merge only**: Maintainers integrate approved PRs via GitHub's **Rebase and merge** button (no merge commits).

### Pull Request Process

1. Fork the repository and create a focused topic branch from `main`.
2. Prepare a **single, self-contained commit** with a Conventional Commits subject line, rebased cleanly onto `origin/main` (no merge commits).
3. Fill out [`.github/PULL_REQUEST_TEMPLATE.md`](.github/PULL_REQUEST_TEMPLATE.md) completely, including the verification checklist.
4. Ensure your PR title and single commit subject both follow the Conventional Commits format above (validated automatically by `PR Lint`).
5. Ensure all required CI gates pass before requesting final review.

## Local Verification Matrix

Run the targets matching the areas your PR touches before pushing:

| Touched area | Recommended local verification commands |
| --- | --- |
| Any change (fast static check) | `./tools/check/hygiene.sh` |
| Core runtime, CLI, IR, loader | `make -j"$(nproc)" all check arch-check-host arch-check-rv64` |
| Threading, VM, IPC, atomics, JIT cache | `make -j"$(nproc)" sanitize tsan` |
| AArch64 decoder, helpers, lifters | `make -j"$(nproc)" oracle rv64-test cross-test` |
| RV64/RVV codegen, Direct-VA, `--desktop` | `make -j"$(nproc)" rv64-test cross-test desktop-test rv64-desktop-test concurrency-test` |
| Benchmarks, packaging, docs, scripts | `make -j"$(nproc)" bench release-bundle package-test doc-check` |

## CI Gates & Branch Protection

Every pull request and push runs two GitHub Actions workflows:

1. **[`PR Lint`](.github/workflows/pr-lint.yml)** (pull requests only):
   - Validates Conventional Commits format on both the PR title and the commit subject.
   - Enforces **exactly 1 commit per PR** and **zero merge commits** (single-parent linear history).
   - Blocks accidental `build/` or local scratch (`docs.agent/`) files from entering the tree.
2. **[`C23 verification`](.github/workflows/ci.yml)** (pushes & pull requests):
   - `hygiene`: Fast static gate (`tools/check/hygiene.sh`) checking naming audit, oracle corpus integrity, shell/Python syntax, `detect-isa.sh` tier resolution, YAML validity, `CITATION.cff` version parity, static doc links, and `contracts.tsv` freshness.
   - `host`: Clang-18 debug + release build, `check`, Clang-18 & GCC-14 ASan+UBSan (`sanitize`), Clang TSan (`tsan`), staged `install`/`uninstall`/`pkg-config`/`binfmt.d`, `compiler-throughput`, and `names.sh`.
   - `rv64-simulated`: `oracle`, `cross-build`, `rv64-test` (RV64GC, RVA22, RVA23 scalar, RVA23 RVV `VLEN=128/256`), `cross-test`, `desktop-test`, `rv64-desktop-test`, and `concurrency-test` across RV64GC, RVA22+RVV, and RVA23+RVV.
   - `cross-workloads`: `app-test`, `game-test`, `coremark-test`, `embench-test`, and `neon-test`.
   - `release-package-smoke`: `bench` (CoreMark, Embench, NEON, startup/AOT), `release-bundle` (3 ISA tiers + source tarball + `SHA256SUMS`), `package-test` (all `.tar.gz` kits and `.deb` packages), `doc-check`, and `names.sh`.
   - `CI Gate`: Final aggregator check that passes only when all five upstream verification jobs succeed.
3. **[`Release`](.github/workflows/release.yml)** (tags `v*` & manual dispatch):
   - Enforces `v<C64_VERSION>` and `CITATION.cff` parity, runs full verification, builds reproducible `.tar.gz` kits and `.deb` packages with `SOURCE_DATE_EPOCH`, attaches SLSA provenance attestations, and publishes the GitHub Release.

### Recommended Repository & Branch Protection Settings (`main`)

Maintainers should configure GitHub **Settings -> General -> Pull Requests** with:

- Enable **Allow rebase merging** only.
- Disable **Allow merge commits** and **Allow squash merging**.
- Enable **Always suggest updating pull request branches** and **Automatically delete head branches**.

And configure GitHub **Branch Protection / Repository Rulesets** on `main` with:

- Require a pull request before merging (dismiss stale approvals on new commits).
- **Require linear history** (blocks merge commits).
- Require status checks to pass before merging (**require branches to be up to date**):
  - `CI Gate`
  - `PR Lint`
- Require conversation resolution before merging.
- Block force pushes and branch deletions.

## License

By contributing to CRaft64, you agree that your contributions will be licensed under the [MIT License](LICENSE).
