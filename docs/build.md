# Build and distribution

The core build targets **Linux 6.6+** (required for RV64 `riscv_hwprobe`, `PR_RISCV_V_GET_CONTROL`/`PR_RISCV_V_SET_CONTROL` vector context management, `memfd`, `pidfd`, and `binfmt_misc` `POCF`) and uses GNU Make, a C23 compiler (falling back to `-std=c2x` on GCC 13), an archiver, libc, libm and POSIX threads. Runtime sources use `-std=c23` (or `-std=c2x`) with warnings treated as errors. Make compiles a small probe for the C23 features used by the project and stops with a clear diagnostic if the selected compiler cannot compile them. Floating-point semantics are compiled with rounding-mode support and contraction disabled. Make probes candidate compiler drivers when `CC` is unset. A versioned GCC or Clang driver can be set explicitly.

```sh
make help
make all
build/host/craft64 --version
```

## Install

### Prebuilt Debian packages (RV64 Linux)

Download the matching `riscv64` `.deb` package from GitHub Releases (`craft64` for baseline RV64GC, `craft64-rva22` for RVA22, or `craft64-rva23` for RVA23), verify `SHA256SUMS`, and install:

<!-- no-run -->
```sh
sha256sum -c SHA256SUMS --ignore-missing
sudo apt install ./craft64_<version>_riscv64.deb
craft64 binfmt status
```

For offline `.tar.gz` runtime archives without `apt`, see [Release layout and smoke tests](testing/rv64-kit.md).

### Build and install from source

Build an optimized release directly on an RV64 Linux host (or a development host) and install binaries (`craft64`, `craft64-compiler-worker`), `libcraft64.a`, public headers, `craft64.pc`, shell completions, and the `binfmt.d` drop-in (`PREFIX` defaults to `/usr/local`, and `DESTDIR` is supported for staging):

<!-- no-run -->
```sh
git clone https://github.com/Kingfish404/craft64.git
cd craft64

# System-wide release build and install (/usr/local)
make -j"$(nproc)" release
sudo make install

# Optional: register Linux binfmt_misc for transparent AArch64 execution
sudo make install-binfmt
craft64 binfmt status
```

To install into a user-local prefix without root privileges (or remove an existing source installation):

<!-- no-run -->
```sh
make -j"$(nproc)" install PREFIX="$HOME/.local"

# Uninstall from the same prefix
make uninstall PREFIX="$HOME/.local"
```

Pass `LTO=0` if the host toolchain does not support link-time optimization, or set `CFLAGS` explicitly to override the default `-O3 -DNDEBUG` release flags.

### Cross-build and deploy to an RV64 host

From an x86-64 workstation with the RV64 cross-toolchain installed, build and deploy over SSH (auto-detecting `rv64gc`, `rva22`, or `rva23` on the target board):

<!-- no-run -->
```sh
RV64_HOST=<user@rv64-host> ./tools/rv64/install.sh
```

## Targets

Run these GNU Make targets in the repository root.

| Target | Inputs and result |
| --- | --- |
| `all` | Fast development host build (`-O2 -g`; auto-detects safe scalar ISA on native RV64) of `libcraft64.a`, `craft64` and `craft64-compiler-worker` in `build/host/`. |
| `release` | Optimized `-O3 -DNDEBUG` host release build (`build/release-lto/`; pass `LTO=0` to disable link-time optimization). |
| `check` | Host units, CLI, worker failure/replacement, concurrent cache access, corpus structure, wire format and distribution-name audit. |
| `sanitize`, `tsan` | Separate ASan+UBSan and TSan builds. Each executes the host suites and transport probes. |
| `oracle` | Assemble and replay the AArch64 corpus. `CASE` selects one manifest name. |
| `cross-build`, `rv64-test` | Build the GC library, CLI, worker and test executable. Execute RV64 units under GC, RVA22/RVA23 scalar and RVV 1.0 (`VLEN=128/256/512/1024`, configurable via `RV64_TEST_VLENS`). |
| `fixtures`, `cross-test` | Build guest ELF variants and their rootfs. Run all fixtures, compiler/executor combinations, cache and AOT tests. |
| `desktop-test`, `rv64-desktop-test` | Verify multi-threaded `--desktop` runtime (threads, fork/exec, sockets, epoll, inotify, rseq, SysV IPC) on host, RV64GC, and RVA23+RVV. |
| `mt-test`, `ipc-test`, `shared_rx-test`, `concurrency-test` | Run checksum-verified pthread, IPC, and shared-RX unguard/code-epoch suites across native, host, QEMU AArch64, and RV64 JIT. |
| `app-build`, `app-test`, `game-test` | Build and compare dynamic applications (Lua, LZ4, xxHash, SQLite, C++17, `dlopen`) and games (DOOM, Vice) across four tiers. |
| `coremark-test`, `embench-test`, `unixbench-test` | Verify pinned upstream inputs and official self-checks using the translated programs. |
| `neon-test`, `compiler-throughput` | Compare complete kernel output across 11 configurations (incl. RVV `VLEN=128/256/512/1024`), or measure 1/2/8-worker compilation with a deterministic output digest. |
| `rv64-install`, `rv64-pgo` | Cross-compile or natively build, verify, and deploy to a remote RV64 host (`RV64_HOST`, auto-detecting `rv64gc`/`rva22`/`rva23`), or run profile-guided builds. |
| `bench` | Build the RVA23 release, compile workloads and write four standalone JSON files. |
| `install`, `uninstall` | Build optimized release artifacts (`-O3 -DNDEBUG`) and stage or install binaries, static library, public headers, `craft64.pc` and `binfmt.d` drop-in using `DESTDIR` and `PREFIX`. |
| `install-binfmt`, `uninstall-binfmt` | Register or remove the Linux `binfmt_misc` handler and optional `/etc/binfmt.d/craft64-aarch64.conf` (root). |
| `package`, `deb`, `release-bundle` | Build optimized end-user runtime `.tar.gz` archives (`rv64gc`, `rva22`, `rva23`, without tests/benchmarks), reproducible `riscv64` `.deb` packages, source archive and unified `SHA256SUMS`. |
| `dev-kit`, `devkit-test` | Build and smoke-test separate developer offline qualification/benchmark kits (`craft64-<version>-devkit-<tier>.tar.gz`) containing fixtures, NEON probes, CoreMark, Embench, and source trees. |
| `package-test` | Re-extract and verify all three end-user `.tar.gz` archives (asserting zero leaked test/bench files, staged `install`/`uninstall`, and dynamic guest execution) and all three `.deb` packages. |
| `doc-check` | Validate manual links and fragments, the instruction ledger, option spellings, and shell examples on their designated host, RV64 or extracted package. |
| `clean` | Remove the selected build root. The external upstream source cache can be reused on the next build. |

## Toolchains and locations

For the full Linux suite install GNU binutils and libc development sysroots for AArch64 and riscv64-linux-gnu, a C23 AArch64 frontend, the AArch64 GNU C++ driver and runtime libraries, a C23 RV64 GCC with RVV intrinsics, both QEMU user-mode executables, Python 3, SCons, curl, tar, unzip and GNU coreutils. QEMU must support the U54 and the `zicond`/RVV CPU properties in the test matrix. The packaging script uses the Debian/Ubuntu cross-libc notices and package metadata. The cross container provides this layout. [Cross Dockerfile](../tools/cross/Dockerfile) / [RV64 container](../tools/cross/Dockerfile.riscv64)

| Variable | Use |
| --- | --- |
| `CC`, `AR`, `CFLAGS`, `CPPFLAGS`, `LDFLAGS`, `LDLIBS`, `THREAD_FLAGS` | Host compilation and linking. `SANITIZE_CC` can select a second frontend. |
| `BUILD_ROOT`, `BUILD_DIR` | Root for generated outputs and host object directory. Keep separate object directories for different compiler flags. |
| `CROSS_COMPILE`, `RV64_CC`, `RV64_AR`, `RV64_CFLAGS`, `RVA22_CFLAGS`, `RVA23_CFLAGS` | RV64 tools and per-tier ISA. Baseline defaults to `rv64gc/lp64d` (e.g. C920), RVA22 adds Zba/Zbb/Zbs (e.g. K1, P550), and RVA23 adds Zicond (e.g. K3). JIT emits RVV 1.0 dynamically so host C code stays safe on strict-alignment RVV cores. |
| `AARCH64_CC`, `AARCH64_FIXTURE_CC`, `AARCH64_C23_CC` | Guest C23 frontend, GNU driver/linker for fixtures and benchmarks, and optional fixture C23 frontend override. |
| `AARCH64_CXX` | AArch64 C++ driver for the dynamic STL and exception test. Defaults to aarch64-linux-gnu-g++. |
| `AARCH64_SYSROOT`, `AARCH64_ROOTFS` | Input guest toolchain root and staged guest runtime with read-only inputs and process-local scratch files. |
| `QEMU_RISCV64`, `QEMU_AARCH64`, `QEMU_LD_PREFIX` | User-mode executables and RV64 dynamic library prefix. |
| `PACKAGE_DIR`, `RESULTS_DIR`, `SOURCE_DATE_EPOCH` | Archive destination, benchmark output and normalized archive member time. |
| `ENGINE`, `CROSS_IMAGE`, `RV64_IMAGE` | Container engine and image tags for the Makefile in `tools/cross`. The RV64 image requires native execution or registered binfmt support. |

The application gate fetches four release archives into `build/apps/downloads/`, verifies their pinned SHA-256 on each invocation and builds under `build/apps/`. [Source manifest](../tests/apps/sources.tsv) / [Measured workloads](ecosystem.md)

CoreMark and Embench are optional build-time downloads. Their snapshot selectors and archive hashes identify the verified inputs. Each input archive must match its pinned SHA-256. CoreMark also checks its protected source manifest. The Embench upstream source cache is under `$XDG_CACHE_HOME/craft64/bench/embench` or `$HOME/.cache/craft64/bench/embench`. Its SCons variant trees are temporary. Binaries and measurements live under the selected build root. Once built, all three release kits (`rv64gc`, `rva22`, `rva23`) can be unpacked, verified and run without a compiler or a network connection. [Release layout and smoke tests](testing/rv64-kit.md)

## Native RV64 profile-guided build

To run an optional profile-guided build directly on an RV64 board, first prepare guest inputs on the development host with `bench-inputs` and `app-build` (or transfer an extracted release kit plus `build/apps/bin`). On the board, run `rv64-pgo` (or `tools/rv64/pgo.sh`) with `RV64_INPUTS` and `RV64_APP_BIN` set.

The driver auto-detects the board's ISA tier via `tools/rv64/detect-isa.sh`, builds an instrumented binary (`PGO=gen`), runs representative training workloads (CoreMark, Embench, NEON, dynamic apps, and AOT startup), rebuilds with the collected profile (`PGO=use`), and repeats verification. Both GCC (`-fprofile-use`) and Clang (`llvm-profdata merge`, selected via `LLVM_PROFDATA`) are supported. [Driver](../tools/rv64/pgo.sh) / [Training workloads](../tools/rv64/train.py) / [Native RV64 performance tables](testing/benchmarks.md#native-rv64-performance)

## Automated releases and Debian packages

The release workflow validates that a pushed `vX.Y.Z` tag matches `C64_VERSION` in [version.h](../include/craft64/version.h), runs the host and cross verification suites, builds reproducible archives and `.deb` packages with `SOURCE_DATE_EPOCH` pinned to the commit timestamp, records SLSA build provenance attestations and publishes the GitHub Release. [CI workflow](../.github/workflows/ci.yml) / [Release workflow](../.github/workflows/release.yml) / [Linux binfmt guide](binfmt.md)
