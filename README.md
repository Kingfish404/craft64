# CRaft64

**CRaft64** is an AArch64 Linux userspace compatibility runtime for little-endian RV64 Linux (written in C23). It runs AArch64 ELF64 executables (`ET_EXEC` / PIE `ET_DYN`) on little-endian RV64 Linux via an RV64/RVV 1.0 JIT (or a portable interpreter on development hosts), shipping as a CLI launcher, static `binfmt_misc` interpreter, out-of-process compiler worker, and embeddable library (`libcraft64.a`).

Unlike `x86-64 -> RV64` translators such as Box64, CRaft64 translates **AArch64 to RV64 (`arm2rv`)**, matching weak memory models (no x86 TSO penalty), and without 32-bit x86 legacy.

![CRaft64 running ARM64 Steam on RV64 Linux](docs/assets/desktop-steam.png)

## Capabilities

| Area | Highlights |
| --- | --- |
| Guest ISA | AArch64 scalar, FP, NEON, barriers, LSE atomics, ARMv8.2–8.5 (`LRCPC`, `JSCVT`, `DotProd`, `FlagM`/`FlagM2`, `CRC32`, `SB`) — **73** scalar IDs, **294** helpers, **1,208** oracle observations |
| Host targets | RV64GC/LP64D with runtime Zba/Zbb/Zbs/Zicond and RVV 1.0 (`VLEN=128/256`); portable interpreter on x86-64 Linux |
| JIT & memory | Superblock chaining, 64K chain table, Probation-CLOCK arena GC, 32 GiB Direct-VA + 4,096-entry `hi_tlb`, W^X slabs, parallel AOT, persistent disk cache |
| Desktop & GPU | `--desktop` threads/fork/exec/IPC/epoll/futex, native host thunks (`libc`, `libm`, `vDSO`, `libz`, `libzstd`, `libcrypto`, `libpixman`), Host EGL/GLES3/Vulkan thunks (**495** symbols), Mesa `virpipe` passthrough |
| Verified apps | Lua, LZ4, xxHash, SQLite, C++17, CoreMark, Embench, DOOM, Vice, ARM64 Steam (+ Stardew Valley via `FEX-Emu`), WPS Office, EasyEDA Pro, WeChat |
| Distribution | `binfmt_misc` (`POCF`), Debian `.deb` (`craft64`, `craft64-rva23`), offline `.tar.gz` kits |

## Performance

Measured on a SpacemiT K3 (8× X100 @ 2.4 GHz, RVA23 + RVV 1.0 `VLEN=256`, LTO release):

| Workload | CRaft64 | vs Native | vs QEMU / Others |
| --- | ---: | ---: | --- |
| CoreMark (2K) | **8,523.83 iter/s** | **62.0%** (`2.39 IPC`) | **3.43×** QEMU · **1.13×** felix86 |
| Embench-IoT `GSF=100` (19, reused) | **157.20 ms** | **40.0%** | **2.91×** QEMU · **1.02×** felix86 |
| NEON `guest-steady` (1.31M ops) | **169.00 ms** | **48.9%** | **9.03×** QEMU |
| DOOM E1M6 (600f render / verified) | **376.36 / 154.62 FPS** | **47.5% / 60.9%** | **2.96× / 2.37×** QEMU |
| 8T compute (`--desktop`) | **2,912.20 Mop/s** | **76.4%** (`7.40×` scaling) | **1.73×** QEMU · **1.64×** QEMU 8T atomic |
| Syscalls & host thunks (`sysperf` 15) | **1,033.88 ms** | **94.9%** | **35.5×** QEMU · **1.64×** felix86 · **0.99×** box64 |
| Hardware GPU (`800×600×200` tris) | **111.0** (thunk) / **79.8** (`virpipe`) / **11.2 FPS** (FEX) | **94.9%** native `virpipe` | **405×** vs `llvmpipe` · live EasyEDA WebGL (`-37.6%` RSS) |

Full 5-engine tables (`craft64`, QEMU `10.2.1`, `box64`, `felix86`, native RV64/RVV) and PMU profiles: [Release benchmarks](docs/testing/benchmarks.md).

## Quick Start

On RV64 Linux, install `craft64_<version>_riscv64.deb` (RV64GC) or `craft64-rva23_<version>_riscv64.deb` (RVA23 + RVV 1.0) for `craft64`, `craft64-static`, `craft64-compiler-worker`, `craft64-binfmt`, bundled `/usr/share/craft64/rootfs`, and `libcraft64.a` ([binfmt guide](docs/binfmt.md) · [offline kits](docs/testing/k3.md)):

```text
sha256sum --strict -c SHA256SUMS --ignore-missing
sudo apt install ./craft64_<version>_riscv64.deb
craft64-binfmt status
```

From source on Linux, build the host tools and run a dynamic AArch64 fixture ([build prerequisites](docs/build.md)):

```sh
make all fixtures
build/host/craft64 --version
build/host/craft64 --engine interp --rootfs build/cross/aarch64-rootfs -- build/cross/aarch64-linux/hello-stdio
```

On RV64 Linux, exercise a cold parallel AOT build followed by a cached index hit:

<!-- run: rv64 -->
```sh
cache=$(mktemp -d)
trap 'rm -rf "$cache"' EXIT
craft64 --engine jit --jit-pretranslate aot --artifact-cache "$cache" --loader-timing -- build/cross/aarch64-linux/hello
craft64 --engine jit --jit-pretranslate aot --artifact-cache "$cache" --loader-repeat 3 --loader-timing -- build/cross/aarch64-linux/hello
```

CLI syntax: `craft64 [OPTIONS] [--] PROGRAM [ARG ...]`. Pass `--desktop` for GUI/multi-threaded apps and see [CLI and environment](docs/cli.md) for all flags and `CRAFT64_*` variables.

## Architecture

```text
AArch64 ELF + guest rootfs
          |
     loader template ---- frozen instruction words ---> local pool or worker
          |                                                   |
     fresh guest VM <---- validate source + publish RX ---- artifact / AOT index
          |
     interpreter or RV64 JIT ---- SVC ---- Linux user-mode services (VFS, IPC, futex)
          |                  \
     guest context            `-- host thunks --> libc, libm, vDSO, libz, libzstd,
                                                  libcrypto, libpixman, EGL/GLES3/Vulkan
```

See [Architecture](docs/architecture.md) for module ownership, W^X publication, Direct-VA, Probation-CLOCK GC, and embedding `libcraft64.a`, and [Desktop mode and GPU acceleration](docs/desktop-gpu.md) for Route 1 (EGL/GLES3/Vulkan thunks) and Route 2 (Mesa `virpipe` / `craft64-virgl-server`).

## Documentation

| Guide | Scope |
| --- | --- |
| [Build, test targets & packaging](docs/build.md) | Toolchains, all Make verification gates (`check`, `sanitize`, `tsan`, `rv64-test`, `doc-check`), PGO, `.deb` / `.tar.gz` |
| [CLI and environment](docs/cli.md) | Launcher options, `CRAFT64_*` variables, exit codes |
| [Desktop mode and GPU acceleration](docs/desktop-gpu.md) | `--desktop`, Host EGL/GLES3/Vulkan thunks, Mesa `virpipe` passthrough |
| [Desktop application runbooks](app/README.md) | Step-by-step setup for Steam, WPS Office, EasyEDA Pro, and WeChat |
| [Architecture](docs/architecture.md) · [Documentation index](docs/README.md) | Internal pipeline, C library API, ABI/IPC/fault specs, capability ledgers |
| [Linux `binfmt_misc`](docs/binfmt.md) · [Benchmarks](docs/testing/benchmarks.md) | Transparent `POCF` execution, 5-engine benchmark tables, hardware PMU profiles |

## Security and License

CRaft64 is a compatibility runtime, not a security sandbox—untrusted guests must run inside an OS isolation boundary ([Memory and faults](docs/specs/memory-faults.md)). Licensed under the [MIT License](LICENSE).
