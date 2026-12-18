# AGENTS.md

Instructions for AI coding and operations agents working in **CRaft64** (an AArch64-to-RV64 userspace compatibility runtime for little-endian RV64 Linux written in C23).

## Project Layout

- `include/craft64/` - Public C library headers (`libcraft64.a`).
- `src/` - Zero-dependency C23 runtime organized into 7 strict-DAG domains (`core <- isa <- compile <- runtime <- bridge <- os <- cli`):
  - `core/` - `base/` (types, arena, SHA-256, config, interrupt), `abi/` (shared wire/layout/state/hook contracts), `host/` (Linux OS primitives: `rx_mem`, `ipc`, `pidfd`, `caps`, `entropy`, `hash`), `vm/` (guest page table, Direct-VA aperture, sparse mappings, fault recovery).
  - `isa/aarch64/` - `decode/` (stateless AArch64 decoder, scalar/helper/SVE classifiers), `exec/` (canonical scalar/FP/NEON/SVE/atomic/crypto/system execution helpers).
  - `compile/` - `target/rv64/` (RV64/RVV encoding & model), `ir/` (typed SSA-style IR, verifier, optimizer passes), `frontend/aarch64/` (AArch64 lifter), `artifact/` (wire codec, validation, recovery), `cache/` (disk pack, `/dev/shm` memo, AOT bundle), `ipc/` (framed control protocol), `backend/rv64/` (RV64/RVV 1.0 codegen, register allocator), `pipeline/` (stateless compile pipeline), `pool/` (local/worker compiler pool).
  - `runtime/` - `state/` (guest execution state, exits), `interpreter/` (portable IR/helper interpreter), `jit/` (block cache, superblock chaining, arena GC, W^X publish, fault signal recovery, `hi_tlb`), `aot/` (AOT warm-up & pretranslation), `engine/` (engine assembly & thread attachment), `executor/` (local/remote executor).
  - `bridge/` - `thunk/` (host library thunks: `libc`/`libm`/`vDSO`/`libz`/`libzstd`/`libcrypto`/`libpixman`, reverse callbacks), `graphics/` (EGL/GLES3/Vulkan thunks & present).
  - `os/` - `format/` (`elf/`, `macho/`), `linux/` (sandbox & `--desktop` threads/fork/exec/IPC/VFS/signals), `darwin/` (Darwin personality & libSystem), `loader/` (warm ELF loader).
  - `cli/` - Launcher (`craft64`) and standalone compiler worker (`craft64-compiler-worker`).
- `tests/` - Unit tests, AArch64 oracle corpus, formal SMT/C checks (`formal/`), libFuzzer & RV64 differential/MT fuzzers (`fuzz/`), CLI/integration/desktop/concurrency/app/game/benchmark harnesses (`bench/`, `integration/`).
- `tools/` - Build, cross-packaging, RV64 installer/QEMU helpers, static hygiene/doc/name/app/architecture checks (`check/`), unified app/shell/binfmt/completion helpers (`tools/app/craft64-app`, `tools/shell/craft64-shell`, `tools/binfmt/craft64-binfmt`, `tools/completions/`), and desktop helpers (`tools/desktop/craft64-desktop-register`, `tools/desktop/craft64-appctl`, `tools/desktop/craft64-wm-decor`, `tools/desktop/craft64-virgl-server`).
- `docs/` - Architecture, ABI/IPC/memory specs, build guides, and RV64 benchmark reports.
- `app/` - Agent-oriented application deployment runbooks (`README.md`, `schema.json`, `steam.md`, `wps.md`, `weixin.md`, `easyeda-pro.md`, `feishu.md`, `dingtalk.md`, `obsidian.md`, `qq.md`, `sublime-text.md`, `reaper.md`, `geekbench.md`, plus `cli/`, `android/`, `darwin/`, `container/`).

## Build & Test Commands

```sh
# Build host tools and AArch64 fixtures
make -j"$(nproc)" all fixtures

# Core verification gates (must pass before finishing changes)
make -j"$(nproc)" check desktop-test
make -j"$(nproc)" arch-check-host arch-check-rv64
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
- **RV64 target coverage**: Verify JIT and memory changes across RV64GC, RVA22 (`Zba`/`Zbb`/`Zbs`), RVA23 (`Zba`/`Zbb`/`Zbs`/`Zicond`), and RVV 1.0 (`VLEN=128` through `VLEN=1024` in QEMU via `rv64-test`/`rv64-desktop-test`, plus `VLEN=2048..16384` formal SMT & 16384-bit VRF verification via `make formal`).
- **Documentation & audits**: Keep docs free of dates, private hostnames, usernames, or machine-specific paths, and prefer plain ASCII punctuation (avoid typographic arrows/dashes/box-drawing symbols in Markdown docs; Chinese text/punctuation is fine where docs are written in Chinese). Run `make doc-check` and `./tools/check/names.sh` (`0 findings`) after any doc or source edit.

## Architecture & Module Boundaries

- **Strict 7-domain DAG & header privacy**: Preserve `core <- isa <- compile <- runtime <- bridge <- os <- cli` and `tools/check/arch-rules.json` (0 physical/logical/domain SCCs, 0 cross-module `internal.h` includes); verify on both Host and RV64 with `make arch-check-host arch-check-rv64`.
- **Standalone compiler worker & ABI layout**: Keep `compile/` and `isa/aarch64/decode/` independent of `core/vm/vm.h`, `isa/aarch64/exec/`, `runtime/`, `bridge/`, and `os/` (share JIT-visible offsets via `core/vm/layout.h` and `core/abi/`); `craft64-compiler-worker` must link standalone with 0 forbidden objects.
- **Modularity & FP semantics**: Keep single files around <= 800 lines (1,200 warning, 1,500 cap) and split large dispatchers/passes semantically by stage or ISA subgroup; always preserve `-fno-fast-math -frounding-math -ffp-contract=off` on `src/isa/aarch64/exec/fp.o`.
- **Trim builds & companion ledgers**: Keep `ENABLE_GRAPHICS=0` and `ENABLE_DARWIN=0` builds passing via `stub.c`; refresh `docs/testing/contracts.tsv` (`test_source_sha256`), `docs/testing/instructions.tsv`, and `docs/cli.md` whenever tracked tests, syscalls, opcodes, or CLI options change, and verify with `./tools/check/hygiene.sh`.

## Desktop Application Runbooks (`app/`)

- Follow [app/README.md](app/README.md) and [app/schema.json](app/schema.json) when deploying, registering, or launching ARM64 applications (`craft64 app validate/register/run/quit`, `craft64 shell`).
- **Mandatory risk confirmation**: Before following any runbook in `app/`, check for a `[!CAUTION]` / `AGENT CONFIRMATION REQUIRED` banner (notably [app/weixin.md](app/weixin.md) for WeChat account-ban risk). Present the warning and obtain explicit user confirmation before passing `--accept-risk`, setting up, or logging into that application.
- Never install ARM64 payloads into host `/usr`, never overwrite a running `craft64` binary in place (stage + atomic `mv`), and use `craft64 app quit <id>` (or `craft64-appctl`) for process cleanup. Validate `app/` runbooks statically with `python3 -B tools/check/apps.py` (included in `make doc-check`).
