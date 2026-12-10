# AGENTS.md

Instructions for AI coding and operations agents working in **CRaft64** (an AArch64-to-RV64 Linux userspace compatibility runtime written in C23).

## Project Layout

- `include/craft64/` — Public C library headers (`libcraft64.a`).
- `src/` — Zero-dependency C23 runtime:
  - `aarch64/` — AArch64 decoder, lifter, scalar/FP/NEON/atomic helpers.
  - `ir/` — Typed SSA-style IR, verifier, optimizer passes.
  - `jit/` & `jit/rv64/` — Block cache, superblock chaining, RV64/RVV 1.0 codegen, register allocator.
  - `vm/` — Guest page table, Direct-VA aperture, sparse mappings, fault recovery.
  - `linux/` — Linux user-mode syscall emulation, `--desktop` threads/fork/exec/IPC/VFS/signals.
  - `loader/` — ELF loader, AOT warm-up, host-library thunks (`libc`/`libm`/`vDSO`/`libz`/`libzstd`/`libcrypto`/`libpixman`/`libEGL`/`libGLESv2`).
  - `compiler/` & `artifact/` — Local/worker compilation, translation memo, disk artifact cache.
  - `host/linux/` — Executable arena allocator, Direct-VA `memfd`, signals, `pidfd`/IPC.
- `tests/` — Unit tests, AArch64 oracle corpus, formal SMT/C checks (`formal/`), libFuzzer & RV64 differential/MT fuzzers (`fuzz/`), CLI/integration/desktop/concurrency/app/game/benchmark harnesses (`bench/`, `integration/`).
- `tools/` — Build, cross-packaging, RV64 installer/QEMU helpers, static hygiene/doc/name checks (`check/`), and desktop helpers (`tools/desktop/craft64-appctl`, `tools/desktop/craft64-wm-decor`, `tools/desktop/craft64-virgl-server`).
- `docs/` — Architecture, ABI/IPC/memory specs, build guides, and RV64 benchmark reports.
- `app/` — Machine-readable desktop application runbooks (`README.md`, `steam.md`, `wps.md`, `weixin.md`, `easyeda-pro.md`, `feishu.md`, `dingtalk.md`, `obsidian.md`, `qq.md`).

## Build & Test Commands

```sh
# Build host tools and AArch64 fixtures
make -j"$(nproc)" all fixtures

# Core verification gates (must pass before finishing changes)
make -j"$(nproc)" check desktop-test
make -j"$(nproc)" sanitize tsan
make -j"$(nproc)" rv64-test rv64-desktop-test
make -j"$(nproc)" doc-check
./tools/check/names.sh

# Deploy and verify natively on an RV64 host (auto-detects rv64gc/rva22/rva23; set RV64_HOST explicitly)
RV64_HOST=<user@rv64-host> ./tools/rv64/install.sh
```

## Coding & Verification Conventions

- **Language & warnings**: Strict C23 (`-std=c23 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations -Wold-style-definition -Wredundant-decls -Wnested-externs -Wundef -Wvla -Wimplicit-fallthrough -Wformat=2 -Wformat-security`, plus GCC `-Wlogical-op -Wduplicated-cond -Wduplicated-branches`, zero compiler or linker warnings). Keep zero external runtime dependencies.
- **Indentation & style**: **Mandatory Tab (`\t`) indentation for all code** (`.c`, `.h`, `.cpp`, `.def`, `.S`, `.sh`, `.py`, `Makefile`; never use spaces for code indentation; see `.editorconfig` and `.clang-format`). Keep single source files modular and under ~1,500 lines.
- **Safety & concurrency**: Preserve strict W^X publication, signal-safe fault recovery, and `exec_gate` / `vm->lock` / `fd_lock` lock ordering. Any threading or atomic change must pass `sanitize` (ASan+UBSan) and `tsan` (Clang TSan).
- **RV64 target coverage**: Verify JIT and memory changes across RV64GC, RVA22 (`Zba`/`Zbb`/`Zbs`), RVA23 (`Zba`/`Zbb`/`Zbs`/`Zicond`), and RVV 1.0 (`VLEN=128` and `VLEN=256`) via `rv64-test` and `rv64-desktop-test`.
- **Documentation & audits**: Keep docs free of dates, private hostnames, usernames, or machine-specific paths. Run `make doc-check` and `./tools/check/names.sh` (`0 findings`) after any doc or source edit.

## Desktop Application Runbooks (`app/`)

- Follow [app/README.md](app/README.md) when installing, configuring, or launching ARM64 desktop applications under `--desktop`.
- **Mandatory risk confirmation**: Before following any runbook in `app/`, check for a `[!CAUTION]` / `AGENT CONFIRMATION REQUIRED` banner (notably [app/weixin.md](app/weixin.md) for WeChat account-ban risk). Present the warning and obtain explicit user confirmation before setting up or logging into that application.
- Never install ARM64 payloads into host `/usr`, never overwrite a running `craft64` binary in place (stage + atomic `mv`), and use `craft64-appctl` for process cleanup.
