## Summary

<!-- Briefly describe what this PR changes and why. -->

Closes #<!-- issue number, if applicable -->

## Change Area

- [ ] Core base, ABI contracts, Linux host primitives, VM, or Direct-VA (`src/core/`)
- [ ] AArch64 / ARMv9 decoder, helpers, or oracle corpus (`src/isa/aarch64/`, `tests/oracle/`)
- [ ] IR, AArch64 frontend, RV64 / RVV 1.0 backend, artifact/cache/IPC, or compiler pool (`src/compile/`)
- [ ] Execution state, interpreter, JIT block cache/arena/fault recovery, AOT, engine, or executor (`src/runtime/`)
- [ ] Host library thunks or EGL/GLES3/Vulkan graphics bridge (`src/bridge/`)
- [ ] ELF/Mach-O loaders, Linux syscalls/`--desktop`, or Darwin personality (`src/os/`)
- [ ] CLI launcher, build system, packaging, `binfmt_misc`, or CI (`src/cli/`, `Makefile`, `mk/`, `tools/`, `.github/`)
- [ ] Documentation or desktop application runbooks (`docs/`, `app/`, `README.md`)

## Verification

Check all verification gates executed locally (see [CONTRIBUTING.md](CONTRIBUTING.md#local-verification-matrix)):

- [ ] `./tools/check/hygiene.sh` (names, corpus, scripts, static docs & contracts)
- [ ] `make check` (unit tests, CLI, worker, cache, wire, host arch/symbol check, names)
- [ ] `make arch-check-host arch-check-rv64` (0-SCC DAG & standalone worker symbol closure)
- [ ] `make sanitize` (ASan + UBSan)
- [ ] `make tsan` (ThreadSanitizer)
- [ ] `make oracle` (AArch64 observation corpus)
- [ ] `make rv64-test` (RV64GC, RVA22, RVA23 scalar, RVV `VLEN=128/256/512/1024`)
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
