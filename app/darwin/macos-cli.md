# Apple Silicon macOS / iOS / Universal Mach-O CLI Probes

Builds and runs standalone Apple Silicon macOS (`arm64` and `arm64e`), iOS 17 (`arm64`), and Fat/Universal (`x86_64` + `arm64`) Mach-O executables directly via `craft64` on RV64 Linux hosts.

## 1. Binary Acquisition

Source lives in [darwin_probe.c](../../tools/darwin/apps/darwin_probe.c). Compile and deploy using [setup-env.sh](../../tools/darwin/setup-env.sh):

```sh
# Deploy to an RV64 board:
RV64_HOST=<user@rv64-host> ./tools/darwin/setup-env.sh

# Or build and install locally:
./tools/darwin/setup-env.sh
```

Manual cross-build commands (no macOS host required):

```sh
clang --target=arm64-apple-macos14 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c tools/darwin/apps/darwin_probe.c -o /tmp/macos-probe.o
ld64.lld -arch arm64 -platform_version macos 14.0 14.0 -e __start \
	/tmp/macos-probe.o -o /tmp/macos-probe
```

## 2. Dependencies & Requirements

- Host build toolchain (workstation): `clang`, `ld64.lld`, and optionally `llvm-lipo` (for Fat/Universal Mach-O).
- Target RV64 runtime: `$HOME/.local/bin/craft64` installed via [install.sh](../../tools/rv64/install.sh). No Darwin sysroot or `root` privileges required for standalone Mach-O executables.

## 3. Launcher Script

Installed at `$HOME/Applications/darwin/run-darwin-probe.sh` and symlinked to `$HOME/.local/bin/craft64-darwin-probe`:

```sh
#!/usr/bin/env bash
set -euo pipefail
CRAFT64="${CRAFT64_BIN:-$HOME/.local/bin/craft64}"
DIR="$HOME/Applications/darwin"
target="${1:-all}"
case "$target" in
	macos) exec "$CRAFT64" "$DIR/macos-probe" ;;
	arm64e) exec "$CRAFT64" "$DIR/macos-arm64e-probe" ;;
	ios) exec "$CRAFT64" "$DIR/ios-probe" ;;
	universal) exec "$CRAFT64" "$DIR/universal-probe" ;;
	all)
		for bin in macos-probe macos-arm64e-probe ios-probe universal-probe; do
			printf '%s: ' "$bin"
			"$CRAFT64" "$DIR/$bin"
		done
		;;
	*) echo "Usage: craft64-darwin-probe [all|macos|arm64e|ios|universal]" >&2; exit 2 ;;
esac
```

## 4. Verification

```sh
craft64-darwin-probe all
```

Expected output:

```text
macos-probe: DARWIN_PROBE_OK
macos-arm64e-probe: DARWIN_PROBE_OK
ios-probe: DARWIN_PROBE_OK
universal-probe: DARWIN_PROBE_OK
```

Each probe verifies:

- Darwin BSD `svc #0x80` dispatch (`getpid`, `write`, `sysctlbyname("hw.pagesize") == 16384`, `mmap`/`munmap`)
- NZCV.C carry-flag error convention with real Darwin errno (`EBADF = 9`)
- Mach traps (`mach_timebase_info_trap`, `task_self_trap`) and MD trap `thread_set_tsd_base` (`0x80000000`) + inline RV64 JIT `mrs tpidrro_el0`
- Commpage mapping at `0x0000000fffffc000`
- 16 KiB logical pages and `MAP_JIT` strict W^X enforcement
- `arm64e` Stage 2 PAC stripping (`pacibsp`, `xpacd`, `ldraa`, `retab`)

## 5. Known Pitfalls

- Dynamically linked macOS/iOS executables referencing `.dylib` libraries beyond the built-in `libSystem.B.dylib` and `libncurses.5.4.dylib` runtime are rejected with `detail=unsupported` until multi-`.dylib` `dyld` loading lands.
- Encrypted FairPlay iOS binaries (`cryptid != 0`) are rejected with `detail=unsupported`.
