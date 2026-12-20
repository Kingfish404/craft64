# Offline RV64 releases and native qualification

CRaft64 separates **end-user runtime releases** from **developer qualification and benchmark kits**:

- **End-user releases (`package`, `deb`, `release-bundle`)** create three slim ISA-tiered runtime archives - `craft64-<version>-rv64gc.tar.gz`, `craft64-<version>-rva22.tar.gz`, and `craft64-<version>-rva23.tar.gz` - plus matching `craft64`, `craft64-rva22`, and `craft64-rva23` Debian packages. They contain only the runtime executables, static SDK library/headers, minimal LP64D/AArch64 runtime libraries, and `binfmt_misc` integration (**no tests, fixtures, benchmarks, or source trees**).
- **Developer qualification kits (`dev-kit`, `devkit-test`)** create `craft64-<version>-devkit-<tier>.tar.gz` archives bundling the runtime plus test fixtures, NEON probes, CoreMark, Embench, benchmark scripts, and source trees for offline board bring-up and regression qualification.

Every tier omits `v` from host C codegen so auto-vectorization cannot emit unaligned vector loads on strict-alignment RVV cores, while the JIT probes `Zba`/`Zbb`/`Zbs`/`Zicond` and RVV 1.0 dynamically at runtime.

| ISA tier | Host C `-march` / `-mabi` | Representative RV64 silicon | Notes |
| --- | --- | --- | --- |
| `rv64gc` | `-march=rv64gc -mabi=lp64d` | XuanTie C920, StarFive JH7110, generic RV64GC | Universal binary; runs on all RV64 Linux hosts and still enables JIT Zba/Zbb/Zbs/Zicond/RVV 1.0 dynamically |
| `rva22` | `-march=rv64gc_zba_zbb_zbs -mabi=lp64d` | SpacemiT K1 (X60, RVV 1.0 `VLEN=256`), SiFive P550 (scalar RVA22) | Enables RVA22 scalar bitmanip in the C runtime; safe on both vector (K1) and scalar-only (P550) RVA22 cores |
| `rva23` | `-march=rv64gc_zba_zbb_zbs_zicond -mabi=lp64d` | SpacemiT K3 (X100, RVV 1.0 `VLEN=256`) and RVA23 cores | Adds conditional-zero (`Zicond`) in the C runtime alongside runtime RVV 1.0 JIT emission |

| Extracted path | End-user release (`package`) | Developer kit (`dev-kit`) |
| --- | --- | --- |
| `bin/`, `libexec/craft64/`, `lib/`, `include/craft64/` | Dynamic/static launchers (with built-in `binfmt` and `shell`), compiler worker, `craft64-app`, `libcraft64.a`, headers | Same |
| `host/lib/` and `rootfs/` | LP64D loader/libc/libm and clean AArch64 runtime libraries | Same (plus fixture probe file) |
| `share/binfmt.d/`, `share/binfmts/`, `notices/` | `binfmt_misc` configs and runtime license notices | Same (plus CoreMark/Embench notices) |
| `fixtures/`, `bench/`, `neon/`, `tests/`, `source/` | **Omitted** | Thirteen guest ELFs, CoreMark, 19 Embench pairs, NEON probes, smoke/bench runners, source trees |
| `SHA256SUMS`, `BUILD-INFO`, `SYSROOT-PACKAGES` | File hashes, runtime version/ISA/ABI metadata, sysroot versions | Same (plus `SOURCES.tsv`) |

Check the outer checksum alongside the download, extract to a new directory, then verify and stage-install from that directory. They work identically on RV64GC, RVA22, and RVA23 boards with the matching archive.

<!-- run: kit -->
```sh
make verify
craft64 --version
make install DESTDIR="$TMPDIR/kit-stage" PREFIX=/usr
make uninstall DESTDIR="$TMPDIR/kit-stage" PREFIX=/usr
```

The developer `devkit` `smoke` target checks fixture output and exit codes, the static CLI, actual process-worker compilation, a cold and fresh AOT run with the process executor, kernel bytes, all 19 native and translated Embench self-checks and validated CoreMark on both architectures. On RVV 1.0 hosts (or when `RV64_EXPECT_RVV=1` is set), smoke additionally checks nonzero RVV issue counts and the native RVV probe. Shell, Make and coreutils suffice. The optional benchmark commands use Python 3. [End-user Makefile](../../tools/rv64/Makefile) / [Developer kit Makefile](../../tests/integration/devkit.mk) / [Smoke implementation](../../tests/integration/rv64-smoke.sh) / [ISA detector](../../tools/rv64/detect-isa.sh)

The host `package-test` target verifies the end-user `.tar.gz` and `.deb` checksums, unpacks each tier into a temporary directory, asserts that no developer tests/benchmarks/fixtures leaked into the archive, recomputes the complete member inventory, checks dynamic dependencies against the packaged LP64D prefix, executes a dynamic AArch64 binary under QEMU, verifies staged `install`/`uninstall`, and confirms manifest-corruption detection. The separate `devkit-test` target validates the developer `devkit` archives with the full `smoke` suite. [Archive builder](../../tools/cross/package.sh) / [Package integration test](../../tests/integration/package.sh)

## User installation and concurrency benchmarks

The `rv64-install` target deploys a cross-compiled or board-built release to any remote RV64 Linux host (`RV64_HOST=<user@rv64-host>`) over SSH. By default (`RV64_PROFILE=auto`, `RV64_VERIFY=0`), the installer probes `/proc/cpuinfo` on the target board via [detect-isa.sh](../../tools/rv64/detect-isa.sh), selects `rv64gc`, `rva22`, or `rva23`, builds an optimized release, and atomically installs only the runtime launcher and compiler worker under `~/.local/bin` without syncing `tests/`. Developers who also want to build and execute the native unit suite on the board can pass `RV64_VERIFY=1`. Set `RV64_HOST`, `RV64_PROFILE`, `RV64_CFLAGS`, `RV64_REMOTE_DIR`, `RV64_PREFIX`, `RV64_VERIFY`, or `RV64_EXPECT_VLEN` to override those settings. [Installer](../../tools/rv64/install.sh)

The `concurrency-test` target runs the fast pthread and IPC comparisons on the development host. The IPC self-exec smoke tests use the host's AArch64 and RV64 QEMU binfmt handlers. For full measurements, build the default targets in [tests/mt](../../tests/mt/Makefile) and [tests/ipc](../../tests/ipc/Makefile) on the development host. Copy the `*-aarch64` and `*-rv64` binaries to the corresponding `build/bench/mt/` and `build/bench/ipc/` directories in the synced RV64 tree.

From that tree, run `python3 tests/concurrency/bench.py --rv64-native --craft64 ~/.local/bin/craft64 --rootfs /path/to/aarch64-rootfs` with the board's guest rootfs. The table reports throughput, percentage of native throughput, and compute and atomic throughput relative to one thread. Ping-pong always uses two threads.

## Reference RV64 testbed

Hardware qualification uses a SpacemiT K3 Pico ITX running Linux 6.18.3-generic (`PREEMPT_DYNAMIC`, LP64D, 4 KiB pages). Linux enumerates eight X100 cores on CPUs 0-7 at 614.4-2,400 MHz and eight A100 cores on CPUs 8-15 at 614.4-2,000 MHz. Single-core measurements pin to CPU 6 on the X100 cluster under the performance governor; multi-core suites run across CPUs 0-7. Each core provides 64 KiB each of L1I and L1D, backed by four unified L2 caches totaling 10 MiB and 31 GiB RAM.

Native execution detects `Zba`, `Zbb`, `Zbs`, `Zicond`, and RVV 1.0 with `VLEN=256`. Release binaries target RVA23 (`-march=rv64gc_zba_zbb_zbs_zicond -mabi=lp64d`) and pass `1,405/1,405` native unit tests, `294/294` helpers, `73/73` RVV arrangements, and `1,096` interpreter/JIT observations. [Build settings](../build.md) / [Verified workloads](parity.md)

The board-installed QEMU AArch64 `10.2.1` provides the reference for every guest except SQLite, where it exits 1 with a SQL logic error on RV64; an additional QEMU AArch64 `8.2.2` build verified the identical SQLite rows. [Application results](../ecosystem.md) / [Full benchmark tables](benchmarks.md)

## Hardware counters and sampled code

CPU 6 supplies cycles, retired instructions, branches, branch misses, L1I load misses, and L1D load misses. User CPU-clock sampling (`perf record -e cpu-clock:u -F 199`) combined with `CRAFT64_JIT_PERF_MAP=1` resolves generated JIT blocks directly to AArch64 guest PCs. Counters and recordings run separately from timing trials. [JIT map writer](../../src/runtime/jit/arena.c) / [Timing method](benchmarks.md)

## Key runtime optimizations

Key runtime and compiler optimizations validated by RV64 hardware profiling:

1. **Zero-invalidation data/code mapping, bloom-filtered sync, and 64K XOR-folded chaining**: Non-overlapping `PROT_EXEC` mappings (`mmap`, `mprotect`, `c64_vm_install`) leave `code_epoch` untouched unless an existing translated page is overwritten; `c64_vm_install` uses an in-place contiguous `memmove` fast path; `c64_chain_sync` uses split low/high page bounds plus a 1,024-bit per-arena `page_bloom` and 2,048-bit `shared_bloom` to skip unrelated ranges in `O(1)`; and a 65,536-slot demand-paged XOR-folded chain table (`((pc >> 2) ^ (pc >> 18)) & 0xFFFF`) with an `O(1)` `published` fast path eliminates chain-sync and chain-publish overhead even on self-modifying double-translated JIT workloads (`FEX-Emu`). [VM mapping](../../src/core/vm/mapping.c) / [Chain table](../../src/runtime/jit/chain.c)
2. **Low-memory Direct-VA paging, tiered arenas, and Probation-CLOCK GC**: Demand-paged `MAP_PRIVATE` ELF mappings support `.bss` tails without copying whole shared libraries through staged `[heap]` pages; `c64_vm_install`/`c64_vm_protect`/`c64_direct_open` shrink in-aperture pages to lightweight `88 B` `direct_only` headers; and `c64_direct_fork_child` copies only `SEEK_DATA` extents so untouched holes stay sparse across `fork()`. Compact `160 B` `c64_jit_block` entries, `80 B` `c64_bound_link` records, `16 KiB` packed per-thread `local_tlb`, tiered executable arenas (`1 MiB` main / `256 KiB` worker, up to `1,024` main / `32` worker), 1-bit CLOCK 8-way cache-set replacement, and a zero-JIT-overhead Epoch + Probation-CLOCK arena GC (`ARENA_ACTIVE`/`ARENA_SEALED`/`ARENA_PROBATION` with O(1) hot-loop self-promotion and `<25%` fragmentation reclamation) cut logged-in Steam PSS **66.9%** from `10.46 GiB` to **`3.46 GiB`** (`5.40 GiB` RSS; idle zygote `88 MiB` PSS) while preventing eviction thrashing during heavy `FEX + .NET 6` compilation. [VM mapping](../../src/core/vm/mapping.c) / [Executable allocator](../../src/runtime/jit/arena.c) / [Frontend cache](../../src/runtime/jit/jit.h)
3. **Compact 4,096-bucket helper classifier, lock-free IFUNC/thunk bloom filters, and single-pass freeze/discover**: `c64_helper_classify()` indexes all `294` helper forms by top 8 bits plus bits `[15:12]` (`O(1)` reject on scalar opcodes), atomic `thunk_bloom`/`ifunc_bloom` filters avoid global `thunk_lock` acquisition on every dispatch step, `c64_jit_freeze_discover()` avoids duplicate block decoding on cache misses, and `rv_allocate` / `rv_coalesce` skip SIMD/CCMP scans on scalar blocks. [Helper classifier](../../src/isa/aarch64/decode/helpers.c) / [Thunk resolver](../../src/bridge/thunk/thunk.c) / [Trace freezer](../../src/runtime/jit/frozen.c)
4. **32 GiB Direct-VA, per-thread inline `hi_tlb`, and lock-free asymmetric `exec_gate`**: Retains Direct-VA across `clone(CLONE_THREAD)` on `sv39` RV64, accelerates >1 TiB high-VA V8/FEX sandboxes via a per-thread 4,096-entry inline `hi_tlb` (with automatic high-VA sparse page materialization for Mojo IPC), isolates per-thread execution gates on separate cache lines, and performs stop-the-world-free Direct-VA `madvise` hole punching. [Direct-VA](../../src/core/vm/direct_va.c) / [Desktop threads](../../src/os/linux/desktop/thread.c)
5. **Multithreaded superblocks, RVV 1.0 lowering, expanded AArch64 ISA, native syscalls, and host thunks**: Enables superblock side-exit traces, direct `JAL` chaining, RAS returns, RVV 1.0 loop register pinning, complete AArch64 LSE/LRCPC/JSCVT/DotProd/FlagM/FlagM2/CRC32/SB coverage (`AT_HWCAP=0x0810a983`, `AT_HWCAP2=0x80`), direct zero-copy `fast_direct_ptr` syscall I/O, broad native Linux syscall forwarding (including `preadv`/`pwritev`/`preadv2`/`pwritev2`, `xattr`, `pidfd_*`, `futex_waitv`, `kcmp`, `tee`, `fchmodat2`, `ioprio_*`, `sched_setattr`/`getattr`) plus in-dispatch fast paths (`FUTEX_WAIT`, `futex_waitv`, `epoll_pwait`, `ppoll`, Direct-VA `read`/`write`, `sendto`/`recvfrom`, `close`, hot `ioctl`/`*sockopt`), direct FP-register `libm` trampolines, and host-library thunks (`libc`, `vDSO`, `libz`, `libzstd`, `libcrypto`, `libpixman`). [RVV lowering](../../src/compile/backend/rv64/rvv.c) / [Host thunks](../../src/bridge/thunk/host_thunk.c)
6. **Dual-route GPU hardware acceleration (PowerVR B-Series BXM-4-64)**: Route 1 ([graphics_thunk.c](../../src/bridge/graphics/graphics_thunk.c)) bridges **59 EGL 1.5** and **312 GL/GLES 3.0-3.2** symbols directly to the host GPU via dynamic `dlopen`, with X11 `Display*` bridging (`XOpenDisplay`), automatic virtual-X11 Pbuffer-to-`XPutImage` presentation on TigerVNC, high-VA (`> 1 TiB`) bounce buffers, and zero-copy `glMapBufferRange` host-buffer mapping (`c64_vm_map_host_buffer` with `external_host` lifetime safety). Route 2 ([craft64_app_pkg.py](../../tools/app/craft64_app_pkg.py)) auto-starts native RV64 `virgl_test_server` over `/tmp/.virgl_test` backed by surfaceless PowerVR EGL/GLES 3.2 so both ARM64 `desktop-rootfs` and x86-64 `fex-mesa` (Ubuntu 24.04 `noble-updates` Mesa `25.2.8` `virpipe`) execute OpenGL 3.3 and GLES 3.2 commands natively on the host GPU without cross-architecture pointer marshaling. [Graphics thunks](../../src/bridge/graphics/graphics_thunk.c) / [VM mapping](../../src/core/vm/mapping.c)

Full single-core, 8-core concurrency, syscall/thunk, and desktop application results (Steam + Stardew Valley via FEX-Emu, WPS Office, EasyEDA Pro, and WeChat) are recorded in [Release benchmarks](benchmarks.md#native-rv64-performance) and [Desktop application runbooks](../../app/README.md).
