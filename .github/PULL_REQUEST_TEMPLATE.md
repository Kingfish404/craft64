## Summary

<!-- Briefly describe what this PR changes and why. -->

Closes #<!-- issue number, if applicable -->

## Change Area

- [ ] AArch64 / ARMv9 decoder, helpers, or oracle corpus (`src/aarch64/`, `tests/oracle/`)
- [ ] IR, RV64 / RVV 1.0 JIT, or block cache (`src/ir/`, `src/jit/`)
- [ ] VM, Direct-VA, TLB, or signal fault recovery (`src/vm/`, `src/host/`)
- [ ] Linux syscalls, `--desktop`, ELF loader, or host/GPU thunks (`src/linux/`, `src/elf/`, `src/loader/`)
- [ ] Compiler worker, IPC, or disk artifact cache (`src/compiler/`, `src/ipc/`, `src/artifact/`)
- [ ] Build system, packaging, `binfmt_misc`, or CI (`Makefile`, `mk/`, `tools/`, `.github/`)
- [ ] Documentation or desktop application runbooks (`docs/`, `app/`, `README.md`)

## Verification

Check all verification gates executed locally (see [CONTRIBUTING.md](CONTRIBUTING.md#local-verification-matrix)):

- [ ] `./tools/check/hygiene.sh` (names, corpus, scripts, static docs & contracts)
- [ ] `make check` (unit tests, CLI, worker, cache, wire, names)
- [ ] `make sanitize` (ASan + UBSan)
- [ ] `make tsan` (ThreadSanitizer)
- [ ] `make oracle` (AArch64 observation corpus)
- [ ] `make rv64-test` (RV64GC, RVA22, RVA23 scalar, RVV `VLEN=128/256`)
- [ ] `make cross-test` (ELF fixtures, transports, disk cache, AOT)
- [ ] `make desktop-test && make rv64-desktop-test`
- [ ] `make concurrency-test`
- [ ] `make package-test && make doc-check`

### Native RV64 Hardware Notes (optional)

- Board / SoC & ISA tier (`rv64gc` / `rva22` / `rva23`):
- Kernel & compiler versions:
- Observed results / benchmarks:

## Checklist

- [ ] Code compiles cleanly with strict C23 warnings (`-Werror`) and introduces no external runtime dependencies.
- [ ] W^X code publication, signal-safe fault recovery, and lock ordering (`exec_gate` -> `vm->lock` -> `fd_lock`) are preserved.
- [ ] Companion ledgers (`docs/testing/instructions.tsv`, `docs/testing/contracts.tsv`, `docs/cli.md`, `CITATION.cff`) are updated where affected.
- [ ] Documentation contains no dates, private hostnames, usernames, or machine-specific paths.
- [ ] PR contains **exactly 1 commit**, cleanly rebased onto `main` (no merge commits).
- [ ] PR title and commit subject both follow Conventional Commits (`feat:`, `fix:`, `perf:`, `docs:`, `ci:`, etc.).
