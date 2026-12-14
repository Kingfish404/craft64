# Desktop and server Linux application compatibility

Ten workloads from six dynamically linked AArch64 applications produced identical stdout, empty guest stderr and exit status 0 in all four configurations below. The two RV64 runs used generated machine code under QEMU user-mode emulation. Each run checked the native retirement counter. RV64GC issued zero vector instructions and each RVA23 run issued RVV instructions at VLEN 256. [Application runner](../tests/apps/parity.py) / [Pinned source archives and SHA-256](../tests/apps/sources.tsv)

## Application matrix

| AArch64 guest and workload | QEMU AArch64 | x86-64 interpreter | RV64GC JIT | RVA23 + RVV JIT | Observed result |
| --- | --- | --- | --- | --- | --- |
| Lua 5.4.8 | Pass | Pass | Pass | Pass | 217 bytes from recursive Fibonacci, coroutine-generated records, hash tables, pattern matching, FP math and repeated full GC. |
| LZ4 1.10.0 CLI | Pass | Pass | Pass | Pass | Identical 3,903-byte LZ4 frames. Each tier decoded its own frame and recovered all 12,424 source bytes. |
| xxHash 0.8.3 CLI | Pass | Pass | Pass | Pass | Two files per algorithm. The four complete listings were 43, 59, 69 and 91 bytes for XXH32, XXH64, XXH3-64 and XXH3-128 respectively. |
| SQLite 3.49.1 | Pass | Pass | Pass | Pass | 101 bytes from an indexed in-memory join over 192 inserted samples, grouped FP aggregates, ordering and rollback. |
| Dynamic C++ | Pass | Pass | Pass | Pass | 50 bytes from STL containers, sorting, streams, virtual calls and RTTI. A thrown domain error crossed a frame, ran its destructor once and reached the typed check in the caller. |
| Runtime-loaded AArch64 plugin | Pass | Pass | Pass | Pass | The guest dynamic linker opened a second DSO, resolved a function, returned 32 then 39 from its mutable state and closed it. Output was 13 bytes. |
| CoreMark, official 2K performance seeds | Pass | Pass | Pass | Pass | The duration and CRC checks validate results. The report includes elapsed time and throughput. |
| Embench-IoT, 19 hosted workloads | 19/19 | 19/19 | 19/19 | 19/19 | All 76 executions passed the upstream self-check and returned zero with empty stdout and stderr. |

The LZ4 build uses the upstream single-thread CLI target. The default upstream CLI starts I/O workers even when one compression worker is requested. xxHash's longer file yielded `5913295d`, `6f23fde9b4adf372`, `0b337eab38a124a0` and `7c2bf81597e0c39f0b337eab38a124a0` in algorithm order. The C++ ELF declares both libstdc++ and libgcc_s as dynamic dependencies. SQLite used its upstream amalgamation and the process-local in-memory database. [Build recipes](../tests/apps/Makefile) / [Lua workload](../tests/apps/workload.lua) / [SQL workload](../tests/apps/sqlite_app.c) / [C++ exception path](../tests/apps/cpp_app.cpp) / [Plugin loader](../tests/apps/dlopen_app.c)

### Reproducing the application checks

The `app-test` target fetches and verifies four release archives under `build/apps/downloads/`, builds the guest ELF files under `build/apps/bin/` and stages the AArch64 runtime. It checks each ELF's machine, interpreter and required libraries. Each tier receives its own copy of the same rootfs, plugin, script and files. The runner compares the raw output buffers directly, then checks QEMU's stdout against the recorded SHA-256 for each workload. [Output digests](../tests/apps/stdout.sha256) / [Build prerequisites](build.md) / [Gate](../mk/app-test.mk) / [Driver](../tests/apps/parity.py)

| Output | SHA-256 |
| --- | --- |
| Lua stdout | `ed56297b63601aa76f15105f81b614f8cd0f608113da29c3283c91fbc1227f2b` |
| LZ4 compressed frame | `49916f0384631ae0d5354db6c9e12bd018c6247e6cb1d8e2c74bcea5f3cad284` |
| LZ4 restored input | `dc6445ca32c69c5b384d45a4dbc5aaca672530a2949a83551507c7db0f5c4e53` |
| XXH32 listing | `bf208ca3e47347df24b2d4e22251934aa129f31f6368459ebf9b4c6693e108da` |
| XXH64 listing | `117c4b6d5d7ec16e5c9d6c4acc61ae8093a4baa08be3fe8fb4716ebed1756025` |
| XXH3-64 listing | `d4bc636060eb22e95f74121ce678b6a24d492c28973b86af47b647b0b74bed1f` |
| XXH3-128 listing | `1d03a0edc4f816901e9b862d1fe39bea12b3719cae13fdabab4a6ae8dcf374c2` |
| SQLite stdout | `4cf238fc124a63bff5edd734506fc377ba1b3ff6a7d90ead5cc05d8e0dcacdd7` |
| C++ stdout | `ecce4a2fa6cbfe642956b15db516ce3d9f567a4583326ccbd008b083f3923dca` |
| Plugin stdout | `f4c0ee3344ffb7adc1f7eb698b0d1184cca3e936f95f39ffc29b01020f527157` |

## ABI and instruction coverage

The guest root contains the AArch64 loader, libc, libm, libgcc_s, libstdc++, libpthread and libdl under `/usr/aarch64-linux-gnu/lib/` and the usual loader paths. The guest loader performs relocation, symbol resolution, exception-library initialization and runtime loading. Syscalls use a numbered table split into process identity, files, memory, time and signals. Stage B added 38 syscall numbers, bringing the table to 58 entries with unit-test evidence. The memory operations also run through a separate executor on the dynamic ABI fixture. [Rootfs staging](../tools/cross/rootfs.sh) / [Linux ABI and limits](specs/linux-abi.md) / [Per-call test ledger](testing/contracts.tsv)

The application runs exercised new support for unsigned-offset PRFM, MOVI byte masks in D and 2D, BIF, CNT, UZP1/UZP2, XTN, UMLAL/UMLAL2, scalar D CMGE against zero, USHR, ADD and SUB, DUP from a lane and INS from a lane or GPR. The RVV backend directly lowers unzip, narrowing and unsigned widening multiply-accumulate. Oracle cases include source/destination overlap, scalar upper-half clearing and high input lanes. C++ startup also required a valid single-task futex wake. The glibc probes exercised descriptor ioctl, seek, robust-list registration and stack mappings. Optional restartable-sequence registration returns ENOSYS and libc uses its fallback. [Instruction observations](testing/instructions.tsv) / [Vector lowering](../src/compile/backend/rv64/rvv.c) / [Linux tests](../tests/unit/linux.c)

## Measured process boundary

| Probe | QEMU AArch64 | Interpreter, RV64GC and RVA23 + RVV |
| --- | --- | --- |
| pthread creation and join | Worker returned its argument | pthread_create returned ENOSYS (38) |
| Raw clone with SIGCHLD | Child exited and parent waited | ENOSYS |
| Installed SIGUSR1 handler and raise | Handler observed signal 10 | Registration succeeded, raise reported ENOSYS, the handler observed no signal |
| Interval timer | Handler observed SIGALRM (14) | Registration succeeded, setitimer reported ENOSYS, the handler observed no signal |
| fork and wait | Child exited and parent waited | fork reported ENOSYS |
| execve of a deliberately missing absolute path | ENOENT (2) | ENOSYS |
| Unix stream socket | Created and closed | ENOSYS |

The four diagnostic invocations verified these distinct expected results. During thread creation glibc tried clone3 (435), then clone (220). The fork probe also reached clone. The timer, image-replacement and socket probes reached setitimer (103), execve (221) and socket (198). The supported signal subset includes querying and setting dispositions, masks and alternate stacks. A self-directed SIGABRT ends the task with status 134. The futex fast path models a single guest task with no peer to wake. [Frontier executable](../tests/apps/frontier.c) / [Expected observations](../tests/apps/parity.py) / [Signal and futex handlers](../src/os/linux/sync.c)

## Architecture for additional workloads

1. **Guest threads and memory ordering.** Give each task its own architectural registers, TPIDR_EL0, exclusive reservation, signal mask and exit state. Share the VM, file descriptions and executable-page invalidation across tasks according to clone flags. Stage the child's stack, TLS and parent/child TID stores before publishing it. Implement clear-child-TID, robust-list cleanup and address-keyed futex wait queues with atomic check-and-sleep. Connect acquire/release operations, barriers and exclusive-store invalidation to RV64 atomics and fences. Exercise contended locks, thread-local errno, condition variables and cross-task code modification.
2. **Asynchronous signals.** Queue signals per process or task, respect masks and alternate stacks, and deliver at recoverable instruction boundaries. Use existing native fault metadata to reconstruct the precise guest PC and dirty registers. Build an AArch64 rt_sigframe with siginfo, integer state, FPSIMD state, FPCR/FPSR and restorer. Validate the whole frame on rt_sigreturn. Test interrupted syscalls, restart semantics, nesting and delivery inside linked native blocks.
3. **Process creation and replacement.** Introduce process IDs, parent/child relationships, wait status and copy-on-write mappings. Fork duplicates descriptor slots and shares their underlying file descriptions. For execve, resolve the image and interpreter inside the guest root, stage the new image, stack, arguments and TLS, then publish it and close CLOEXEC descriptors. Test failed replacement, inherited offsets, exit status collection and a successful child exec.
4. **Sockets and event loops.** Extend the guest descriptor table with typed socket, eventfd and epoll objects. Translate AArch64 socket addresses, messages, ancillary data and epoll events into checked buffers. Integrate nonblocking readiness, timeouts, interrupted waits and final-close wakeups with the task scheduler. Cap outstanding descriptors and registrations. Start with a Unix socket pair, eventfd wakeups and an epoll-driven local server.
5. **Host-library calls.** Keep guest ELF loading as the default. Extend the versioned thunk boundary with ABI shims for selected libraries. Marshal integer, FP, aggregate, variadic and pointer arguments according to both ABIs. Pin or copy validated guest ranges, bound output copies and represent host objects with typed handles. Callback trampolines must resume the owning guest task with its TLS, unwinding and error state intact. OpenGL/Vulkan need dispatch and lifetime tracking, X11/Wayland need event and callback translation, and OpenSSL/zlib need opaque state and length-checked buffers. Qualify one interface at a time against the guest library, including failure and callback paths.

## Steady-state checks

Independent CoreMark calibration selected 200,000 iterations on QEMU AArch64, 600 on the interpreter, and 60,000 on each JIT tier. All four reported the official validation message, identical seed/list/matrix/state CRCs and at least ten seconds of measured runtime. The RV64GC CoreMark gate with JIT statistics validated 20,000 iterations, 17,452 ticks and seed/list/matrix/state/final CRCs `e9f5/e714/1fd7/8e3a/382f`. [CoreMark gate](../tests/coremark/Makefile)

Six alternating 60,000-iteration pairs on one pinned CPU compared the optimized RVA23 + RVV builds. Median CoreMark throughput was **1.0041x** the earlier build. The median absolute deviation was 0.0098 and the distribution-free median interval was 0.9843-1.0195x. For Embench at scale factor 50, three timed pairs per workload measured the second run of each prepared image. The geometric mean of the 19 median speed ratios was **1.0014x**, with individual ratios from 0.9574x to 1.0467x. These timings are from QEMU. The native RV64 X100 series uses fresh process latency at GSF=1. [Benchmark method](testing/benchmarks.md) / [Embench workloads](../tests/embench/workloads.txt)

A separate machine-code comparison used fresh private artifact stores and disabled pretranslation. It paired the compiled records from each main executable by guest PC and source words, then compared the unrelocated RV64 instruction bytes. Both releases produced the same set of **4,389 translations** across CoreMark and the 19 Embench binaries. Every pair was byte-identical. [Artifact record layout](specs/artifact-wire.md)

## Registering an extension

An embedder supplies immutable tables through the image configuration. The loader validates them at preparation and borrows their entries, names and callback state for every run. Concurrent runs require thread-safe callback state. Registration adds no generated instructions, per-block lookup or host symbol lookup. A normal guest program continues to load its own shared libraries. [Image configuration](../include/craft64/loader.h) / [Loader](../src/os/loader/warm.c)

- **Library calls.** A shim builder resolves a SONAME, symbol and optional exact version with `c64_thunk_resolve`. Its guest stub places the one-based selector in X8 and issues `svc #0xc64`. The controller invokes the registered function with guest registers and returns its result in X0. A wrapper can set vector results and copy buffers using `c64_thunk_read` and `c64_thunk_write` with either executor. Duplicate identities fail preparation, and an unknown selector returns guest ENOSYS. The embedder supplies the guest shim and ABI marshalling. [Public thunk API](../include/craft64/thunk.h) / [Resolver](../src/bridge/thunk/thunk.c)
- **Syscalls.** The internal Linux table registers a guest number, handler and opaque state. Built-in numbers and duplicate registrations fail validation. Unassigned Linux SVCs consult the extension table. The callback receives the current process, six guest arguments and returns a guest result or negative guest errno. [Extension types](../src/os/linux/extensions.h) / [Dispatch](../src/os/linux/syscall.c)
- **Virtual files.** A named, read-only top-level mount can supply regular files or directories for a virtual subtree such as `/proc`. The provider receives a component-relative path and a borrowed directory descriptor for a directory-relative open. It transfers ownership of the resulting descriptor. The existing file table then serves read, stat, duplication and close. The dispatcher rejects parent traversal, write opens and a registration over the scratch namespace. [Mount dispatch](../src/os/linux/mount.c) / [Executable tests](../tests/unit/linux.c)

## Native RV64 application timings

The profile-use build on X100 CPU 6 took 543.92 ms for Lua 5.4.8, 303.07 / 268.15 ms for LZ4 1.10.0 compression / decompression, 213.63 ms for xxHash 0.8.3 in XXH3-64 mode and 2,477.34 ms for SQLite 3.49.1. The dynamic C++ exception and runtime plugin workloads took 622.44 and 252.63 ms. Each value includes a fresh guest process and its dynamic linkage. Every output matched the published digest. QEMU 10.2.1 exited with a SQL logic error on this SQLite ELF. QEMU 8.2.2 produced the required rows on the board and supplies the SQLite reference. [Native RV64 results for all application modes and both reference runtimes](testing/benchmarks.md#native-rv64-performance)

## Single-player game engine payloads

Two unmodified upstream C game engines validate real-time 3D software rendering, WAD binary asset loading, fixed-point rasterization, deep bitboard recursion and pixel-level determinism through the `game-test` target. [Game build recipes](../tests/games/Makefile) / [Game parity runner](../tests/games/parity.py) / [Game gate](../mk/game-test.mk)

| AArch64 game payload | QEMU AArch64 | x86-64 interpreter | RV64GC JIT | RVA23 + RVV JIT | Observed result |
| --- | --- | --- | --- | --- | --- |
| DOOM (`doomgeneric` + Freedoom 0.13.0 E1M6) | Pass | Pass | Pass | Pass | 15 full 320x200 RGBA frames (`tics=3..17`, 11 changed frames, >=16 viewport colors) with identical rolling SHA-256 `06037d1500703222c9363680c191edb906bbc9ace89d599c2283b12eba6d35cd` and final frame `ccc2f53485dd95fff6d92a16faef7eb8c02f4de452ccf538a24a1a0b20b9bccc`. |
| Vice 1.1 bitboard chess | Pass | Pass | Pass | Pass | Exact `perft` depth 3 (`97,862` leaves) and depth-4 alpha-beta UCI transcript (`49,976` nodes, `bestmove f1c4`). |

The game engines exercised eight additional NEON helpers (`LD4`/`ST4` four-register interleaved transfers, `LD1R` structure replicate, `SMULL`/`SMULL2`, `SHLL`/`SHLL2`, `USHLL`/`USHLL2`, `SSRA`, `CMHI` and `USHL`) plus a larger mapped guest stack for deep tree search. All 17 new oracle observations matched QEMU AArch64 byte-for-byte, raising helper coverage to 178/178 registry entries.

On the SpacemiT K3 X100 (CPU 6, 2.4 GHz), the RVA23 LTO release matched both native RV64 and x86-64 QEMU AArch64 8.2.2 across **600 consecutive DOOM E1M6 frames** (38.4 million RGBA pixels, rolling `f400a46c5bebd749be19bbe684b1b38dc56b09b5b5955f599b7852c50c562454`, final `f31f076d9481fecc2867560fd96f6ef84ba40d92da11054ddf6621d2069b88a8`) while reaching **371.99 render FPS** (2.924x board QEMU 10.2.1 at 127.20 FPS; 46.9% of native RV64 at 793.01 FPS; note that board QEMU 10.2.1 produced divergent DOOM pixels on RV64). On Vice `long` (`perft` depth 4 with 4,085,603 leaves and depth-6 search `bestmove f1b5`), all engines matched node-for-node with `craft64` delivering **2.063 Mnps** `perft` and **0.603 Mnps** `search`. [Single-player game benchmarks](testing/benchmarks.md#single-player-games)

## Weixin for Linux (ARM64 AppImage) compatibility

An opt-in compatibility test suite (`weixin-test` target) fetches the upstream `WeChatLinux_arm64.AppImage` distribution into `build/weixin/`, unpacks its embedded SquashFS payload (`wechat-payload.tar`), and verifies 4-way byte-for-byte parity across QEMU AArch64, the x86-64 interpreter, RV64GC JIT, and RVA23 + RVV JIT (40 executions including desktop-mode extraction, plus 12 utility launches when the desktop sysroot is installed). [Weixin recipe](../tests/weixin/Makefile) / [Weixin parity runner](../tests/weixin/parity.py) / [Weixin gate](../mk/weixin-test.mk)

To run the AppImage Type-2 static-PIE runtime and extracted Weixin payload binaries (`WeChatAppEx_sandbox`, `crashpad_handler`, and dynamic-linker loading of the 174 MiB `wechat` binary), `craft64` added:

- **48 additional AArch64 helper encodings** (verified bit-for-bit against QEMU AArch64 in `tests/oracle/corpus.tsv`, raising coverage to **226/226** helper registry entries and **99.86%** / **99.80%** static instruction coverage on `WeChatLinux_arm64.AppImage` and `wechat`): EL0 system registers (`CTR_EL0`, `CNTFRQ_EL0`, `CNTVCT_EL0`), 8/16-bit atomics (`LDARB`/`LDARH`/`LDXRB`/`STXRB`/`CASB`/etc.) and LSE bitwise atomics (`LDCLR`/`LDEOR`/`LDSET`), scalar carry arithmetic (`ADC`/`ADCS`/`SBC`/`SBCS`), prefetch hints (`PRFM` register, `PRFUM`), NEON permutes/bit-select/compares/tables/widening/interleaved loads (`ZIP1`/`ZIP2`, `TRN1`/`TRN2`, `BSL`, `CMTST`, `CMGT`/`CMGE`/`CMLT`/`CMLE`, `SSHLL`/`SXTL`, `REV64`/`REV32`/`REV16`, `TBL`/`TBX`, `LD2`/`ST2`, `LD3`/`ST3`, `SHL` scalar D, `UMULL`, `UADDLV`, `USRA`, `DUP` scalar, `MOVI`/`MVNI` halfword), and vector FP (`FMOV` imm `.2s`/`.4s`/`.2d`, `FDIV`, `SCVTF`/`UCVTF`, `FCVTZS`/`FCVTZU`, `FMUL`/`FMLA`/`FMLS` by element).
- **Linux ABI additions**: virtual `/proc/self/exe` & `/proc/1/exe` descriptor backing and canonical `readlinkat` (syscall 78), scatter `readv` (syscall 65), `MAP_NORESERVE` / `MAP_POPULATE` and read-only file-backed `MAP_SHARED` in `mmap`, plus a 1 GiB (`262,144`-page) guest address-space limit so 174-292 MiB desktop binaries and AppImages map cleanly.

| Weixin ARM64 target | QEMU AArch64 | Interpreter | RV64GC JIT | RVA23 + RVV JIT | Observed result |
| --- | --- | --- | --- | --- | --- |
| `WeChatLinux_arm64.AppImage` (`--appimage-offset`, `--appimage-version`, `--appimage-help`, `--appimage-updateinfo`, `--appimage-signature`) | Pass | Pass | Pass | Pass | 20/20 executions matched identically (offset `936456`, canonical `/proc/self/exe`, 291 MiB read-only `MAP_SHARED` ELF section scan, exit `0`). |
| `WeChatAppEx_sandbox --get-api` | Pass | Pass | Pass | Pass | 4/4 matched (`1`, exit `0`; also verified natively on SpacemiT K3 RV64GCV). |
| `crashpad_handler` (`--version`, `--help`) | Pass | Pass | Pass | Pass | 8/8 matched (2,046 B help & `0.8.0` version, 338K+ instructions including C++ ctors/dtors; also verified natively on SpacemiT K3 RV64GCV). |
| `wechat --help` (minimal test rootfs, 174 MiB Qt/Chromium binary) | Frontier | Frontier | Frontier | Frontier | 4/4 matched `ld-linux-aarch64.so.1` dynamic loader frontier (`exit 127` without desktop sysroot `libglib-2.0.so.0` / `libdbus-1.so.3` / `libfontconfig.so.1` / `libudev.so.1`; full interactive GUI further requires multi-threaded `clone`, IPC sockets, and X11/Wayland/D-Bus forwarding). |

### Ubuntu desktop sysroot

The desktop run used the 179 packages listed in `build/weixin/desktop-rootfs/packages.tsv`. The host launcher used `--desktop --artifact-cache off --rootfs build/weixin/desktop-rootfs`. The reference ran the same binaries through `qemu-aarch64` with `-L build/weixin/desktop-rootfs`. The RV64GC launcher ran under `qemu-riscv64` with `-cpu sifive-u54 -L /usr/riscv64-linux-gnu`, `--engine jit` and the same desktop flags. Each launch had a private working directory, HOME and mode-0700 XDG_RUNTIME_DIR to avoid Weixin's single-instance lock. The AppImage ran directly without a rootfs.

| ARM64 payload and environment | QEMU AArch64 | Host interpreter | RV64GC JIT via QEMU |
| --- | --- | --- | --- |
| `wechat --help`, no display | SIGABRT (134), no help | 134, no help | 134 after 201 s in an extended run |
| `wechat`, `QT_QPA_PLATFORM=offscreen` | SIGABRT (134) | 134 | 134 after 98 s |
| `wechat`, Xvfb | Painted login window, 4.0 s | Painted login window, 220.3 s | Painted login window, 737.3 s |
| `WeChatAppEx --version` | SIGTRAP (133) | 133 | 133 after 55 s |
| `wxutility`, no arguments | 0, empty stdout and stderr | Same | Same |
| `wxplayer`, no arguments | 0, empty stdout and stderr | Same | Same |
| `wxocr`, no arguments | 0, empty stdout and stderr | Same | Same |
| `WeChatLinux_arm64.AppImage --appimage-extract wechat-payload.sha256` | 0, extracted 65 bytes | Identical file and streams | Identical file and streams, also on RVA23 + RVV |

In a separate 30-second run, the interpreter reached the offscreen abort in 16.5 s and the AppEx trap in 7.9 s. The interpreter's no-display `--help` and X11 runs hit the timeout (124), as did all four nested RV64 runs. The table gives the endpoints observed with longer deadlines.

WeChatAppEx logged a missing `kWmpfRootDir` argument. Its sandbox initialization attempted `clone(CLONE_NEWUSER | SIGCHLD)`, received `EINVAL` and executed `brk #0` at executable offset `0x78d4d04`. It emitted no version string. Crashpad's subsequent `ptrace(PTRACE_ATTACH)` returned `ENOSYS` on craft64 and QEMU AArch64. With only QEMU's `-L`, separately executed ARM64 helpers also reported a missing `/lib/ld-linux-aarch64.so.1`. Setting `QEMU_LD_PREFIX` to the absolute desktop rootfs let those helpers start. Nested RV64 runs used `QEMU_LD_PREFIX=/usr/riscv64-linux-gnu` for launcher re-execution.

The X11 runs used fresh home directories and an Xvfb server with X authority enabled. The server's `-noreset` option kept it available between polling clients. Using `xwininfo` and a capture of the painted window, all three runs showed an `IsViewable` 292x396 window titled "Weixin". In the captured runs it mapped at 4.0 s on QEMU AArch64, 214.2 s on the interpreter and 713.1 s on the nested RV64GC JIT. The first painted frames all showed "Transfer files only". The reference and interpreter showed a blurred QR area and a loading indicator. The RV64 frame showed "Scan to log in". The probes ended after capture, before account login. The utility checks cover invocation without arguments.

On the SpacemiT K3 (RV64GCV, VLEN 256), the guest glibc heap abort traced to Weixin's 24-byte record move at executable offset `0x8b75874`. Checked RVV memory writeback reused a live scalar spill slot after the guest started threads. The JIT now preserves both values. The login renderer also uses vector `FCMEQ` (register and zero), `FMAX/FMIN` and integer `MUL` by element. With the installed native JIT, a user home and the session bus on TigerVNC, the 280x380 window mapped at 897.3 s and first painted at 966.8 s. At 1,596.0 s the login QR code decoded from both the window capture and the full desktop screenshot. After enabling parallel guest-thread execution (per-thread JIT with shared translation memo, retained Direct-VA and writer-preferring execution gate), the same VNC run mapped at **537.9 s** (1.67x faster), first painted at **553.2 s** (1.75x faster) and rendered the scannable login QR code at **594.9 s** (**2.68x faster**). [RVV regression](../tests/unit/rvv.c) / [FP comparison oracle](../tests/oracle/corpus.tsv)

The instruction oracle covers 258/258 helper entries, with 75 decoder fixtures, 990 single-instruction comparisons and 22 short programs. The desktop cases added 77 single instructions and one short program. They cover breakpoint delivery, NZCV access, integer literal loads, pair compare-and-swap (`CASP`/`CASPAL`), narrowing and widening arithmetic (`SADDW`/`SSUBW`/`SMLAL`/`SMLSL`), lane loads and stores, polynomial byte multiplication, shifts, FP comparisons and precision conversion. A 32-bit wrapped addition followed by a 64-bit shift also exercises RV64 register-width handling. [Instruction corpus](../tests/oracle/corpus.tsv) / [Generated evidence](testing/instructions.tsv)

| Additional AArch64 forms covered by the desktop corpus | Operations |
| --- | --- |
| Control, system and loads | `BRK`, `MRS/MSR NZCV`, literal `LDR W/X` and `LDRSW` |
| NEON loads and moves | Single-lane `LD2/3/4` and `ST2/3/4` with register wrap and writeback, `SMOV`, `MOVI/MVNI` with MSL |
| NEON integer arithmetic | `ABS`, `SLI`, `SSHL`, `UHADD`, `UABD`, `UADDLP`, `UADALP`, `URSHR`, `UQADD/UQSUB`, scalar D `CMGT`, indexed vector `MUL` |
| Widening and narrowing | `UADDW/USUBW`, `UADDL`, `SSUBL`, `UABDL`, byte `PMULL` and their upper-half forms, `XTN2`, `SHRN2`, `ADDHN2`, `RADDHN/RADDHN2` |
| Floating point | Scalar `FABD`, pairwise `FADDP` to scalar, scalar `FMUL` by element, vector `FABS/FNEG`, `FMAX/FMIN` and `FMAXNM/FMINNM`, `FCMEQ/FCMGE/FCMGT` and zero `FCMEQ/FCMGT/FCMLT`, `FRINTN/M/P/Z`, S<->D `FCVTL/FCVTN` including upper halves, fixed-point vector `FCVTZS/FCVTZU` |

Desktop syscall additions include inotify (26-28), `mknodat` (33), restartable sequences (293), System V semaphores (190-193) and shared memory (194-197), priority (140-141), file access advice (223), timed signal waits (137) and queued thread signals (240). Sparse anonymous mappings allow the utilities to reserve 16 GiB and WeChatAppEx to reserve 32 GiB, committing pages on demand. X11 uses the host nodename for authority lookup and shared segments for MIT-SHM. The desktop also implements host-backed `sysinfo`, selected `prctl` options, socket-filter translation, network-interface ioctls and guest descriptor numbers in procfs. Its 1 GHz virtual counter reads the host monotonic clock across threads. [Desktop VM handling](../src/os/linux/desktop/memory.c) / [Shared memory](../src/os/linux/desktop/shm.c) / [Desktop file and identity calls](../src/os/linux/desktop/vfs.c)

### Steam for Linux (ARM64 `linuxarm64` publicbeta)

Valve's public-beta native ARM64 Linux Steam client (`client-update.steamstatic.com/steam_client_publicbeta_linuxarm64`) is fetched and SHA-256 verified by [fetch_arm64.py](../tools/steam/fetch_arm64.py) into `build/steam/client/`. Extending [build_arm64_desktop.sh](../tools/sysroot/build_arm64_desktop.sh) to 206 Ubuntu 24.04 `arm64` packages (adding `libgtk2.0-0t64`, `libva2`, `libvdpau1`, `libibus-1.0-5`, `libice6`, `libsm6`, `libnm0`, `libopenal1`, `libsdl2-2.0-0` and `libssh2-1t64`) yields zero missing shared libraries across `steam`, `steamwebhelper`, `steamsysinfo`, `gldriverquery`, `vulkandriverquery`, `steamui.so`, `steamclient.so` and `libcef.so`.

With `CASP`/`CASPAL`, signed widening `SADDW`/`SMLAL`, `mknodat` (named pipe), System V semaphores (`semget`/`semctl`/`semtimedop`/`semop`) and a read-only guard page above `C64_STACK_TOP`, desktop mode with the 206-package rootfs runs `steamsysinfo` with exact QEMU parity and drives the `steam` client through `publicbeta` initialization, `-child-update-ui` (`Using update UI: sdl`), `dlmopen steamui.so`, X11/SDL3 startup and `steamwebhelper.sh` invocation with zero illegal instructions or heap crashes.


The extracted member contained `4c0d5d886e0fa52d258cc75428daa2e72297d42849a0e862797768a60583b22b` followed by a newline. The Weixin gate compares this file and both output streams on all four engines. With the desktop sysroot installed, it also launches each of the three utilities on all four engines, for 52 executions overall. It runs the desktop integration guest separately. The integration guest exercises sparse reservations, shared memory, descriptor passing, threads, restartable sequences, queued signals and fork/exec. [Parity runner](../tests/weixin/parity.py) / [Desktop integration guest](../tests/integration/desktop.c)
