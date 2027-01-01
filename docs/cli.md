# Launcher and environment

The invocation is `craft64 [OPTIONS] [--] PROGRAM [ARG ...]` (or a top-level subcommand `app`, `shell`, `binfmt`). Put each option value in its own argument. Parsing stops at the program or the delimiter. Everything after the program is guest argv, including names that look like runtime options. Repeated value options use the last value. Integers are unsigned decimal with overflow checking. [Option parser](../src/cli/options.c)

## Subcommands

The dynamic `craft64` launcher exposes three fixed subcommands (`binfmt` and `shell` are built directly into `craft64`; `app` dispatches to `libexec/craft64/craft64-app` or `craft64-app` on `PATH`; `craft64-static` keeps subcommand dispatch disabled for container/binfmt use). Pass `./<name>`, `-- <name>`, or `CRAFT64_NO_SUBCMD=1` to execute a guest binary named `app`, `shell`, or `binfmt`. [Subcommand table](../src/cli/subcmd.def)

| Subcommand | Implementation | Purpose |
| --- | --- | --- |
| `app` | `libexec/craft64/craft64-app` | Validate, register (with built-in XDG desktop/icon registration and `virgl_test_server` auto-start), locally install/uninstall, launch (with dry-run JSON plan), inspect status, and stop registered applications. |
| `shell` | Built-in (`src/cli/shell_cmd.c`) | Enter an interactive ARM64 shell (`linux`, `android`, `darwin`, or `container` via `podman`, `docker`, `nerdctl`, or `distrobox`). |
| `binfmt` | Built-in (`src/cli/binfmt_cmd.c`) | Print, inspect container readiness, register, reload, or remove Linux `binfmt_misc` entries (AArch64 ELF and optional ARM64 Mach-O; see [binfmt.md](binfmt.md)). |

## Launcher options

| Option | Values and effect |
| --- | --- |
| `--engine` | `auto` (default), `interp` or `jit`. Auto selects the native engine on RV64 Linux and the interpreter on other supported development hosts. |
| `--rootfs` | Directory for guest files and the ELF interpreter. The main executable is opened at the host program path. An explicit guest rootfs directory is mounted read-only under `--desktop` (host `/tmp` stays writable via overlay; container executions rooted at `/` remain natively writable). |
| `--desktop` | Full Linux compatibility mode (default): local executor, writable host paths, rootfs overlay, host sockets, IPC, threads, fork and exec. |
| `--sandbox` | Single-task deterministic sandbox mode (58-syscall isolated personality without host filesystem writes or threading). |
| `--x86-64-runner` | Native host runner (`PATH`, command name in `PATH`, or `off`) for `EM_X86_64` child binaries (such as `felix86` or `box64`). Pre-opened above guest fds so delegation also works inside `srt-bwrap` containers, with automatic stripping of ARM64 `LD_LIBRARY_PATH` and incompatible `LD_PRELOAD`. |
| `--i386-runner` | Native host runner (`PATH`, command name in `PATH`, or `off`) for 32-bit `EM_386` child binaries (such as `box32`). |
| `--replace-fex` | When `--x86-64-runner` is configured, transparently redirect ARM64 `FEX`/`FEXInterpreter`/`FEXLoader` launches targeting x86 executables or scripts directly to the native host x86 runner (avoiding double `x86 -> AArch64 -> RV64` translation). |
| `--argv0` | Override guest `argv[0]` while opening the host ELF at `PROGRAM`. Useful for multicall binaries and wrappers. |
| `--max-instructions` | Maximum retired instructions per run. Zero stops before the first instruction. Omission permits an unlimited run. |
| `--jit-pretranslate` | `off` discovers code on demand, `entry` (default) seeds entry successors, `aot` builds or maps the bounded ELF bundle. |
| `--jit-stats` | Enable exact instrumentation. Writes space-separated `key=value` fields to launcher stderr. |
| `--compiler` | `local` (default) or `process`. Both accept frozen requests and produce the same artifact format. |
| `--compiler-workers` | 1-64, applies to both transports. The default is available CPUs minus two, clamped to 1-4. AOT uses the available count clamped to 1-8. |
| `--compiler-worker` | Executable path, allowed with a process compiler. Default is `craft64-compiler-worker` beside the launcher. |
| `--executor` | `local` (default) or `process`. This choice is independent of the compiler transport. |
| `--artifact-cache` | Private cache directory or `off`. An empty value disables storage. Overrides the environment. |
| `--loader-repeat` | Positive run count, default 1. Start each run from the prepared template and return output from the final successful iteration. An abnormal exit stops the loop and reports that iteration. |
| `--loader-timing` | Print loader preparation, per-run wall time and cache/AOT activity in nanoseconds and counts. |
| `--help`, `--version` | Print launcher help or the release version and build revision, then exit. |
| `--` | End launcher options. Useful for program paths beginning with a dash. |

To identify the build in a bug report, run

```sh
craft64 --version
```

The launcher prints the release version and CalVer. A Git build appends the
first 12 hex digits of the commit. A trailing `*`, as in `a1b2c3d4e5f6*`,
indicates staged changes, unstaged changes or non-ignored untracked files at
build time. Neither launcher needs Git at run time.

Without Git metadata, the revision is omitted. To supply it when building
from an archive, set `CRAFT64_BUILD_REVISION` to 12 lowercase hex digits with
an optional trailing `*`. Set it to an empty string to omit the revision.

With `--desktop --loader-timing`, stderr includes extra diagnostics for child processes and memory accounting. A `desktop_fork` line reports gate wait, preparation, host fork, detachment, copied bytes, remaps and the time until the child is ready. A `desktop_exec` line gives a fallback reason or image setup, Direct-VA transfer, old VM release and JIT reuse information. The cumulative `exec_ready_ns` ends just before the in-process exec path returns to dispatch. Guest execution starts later. A JIT child's `desktop_child` line reports compile requests, pack hits, reactivated blocks, recompile attribution (`cold`, `source`, `epoch`) across its threads and `exec_dispatch_ns` (elapsed time from `exec_ready_ns` to first native dispatch) at exit. At normal desktop process exit, `desktop_memory` reports active JITs, idle pooled JITs, arena pool and process memo counts and byte totals. Time fields are in nanoseconds. Disable diagnostics for end-to-end throughput measurements.

These examples run from the checkout. The auxv fixture checks its environment, both guest arguments and the shape of the initial stack.

```sh
build/host/craft64 --help
CRAFT64_FIXTURE='stack bytes' build/host/craft64 --engine interp --rootfs build/cross/aarch64-rootfs -- build/cross/aarch64-linux/auxv --engine 'two words'
```

On RV64 Linux, enable counters for a single execution. Guest stdout remains available for byte comparison.

<!-- run: rv64 -->
```sh
craft64 --engine jit --jit-pretranslate off --artifact-cache off --jit-stats -- build/cross/aarch64-linux/hello
```

## Environment

| Variable | Behavior |
| --- | --- |
| `CRAFT64_ROOTFS` | Default guest rootfs directory, `off` or empty to disable automatic discovery. Overridden by `--rootfs`. When neither is set, the launcher probes the guest binary's `PT_INTERP` via `pread` and validates candidates against an AArch64 `ET_DYN` interpreter (`c64_root_open_interp`): `linker64` probes `CRAFT64_ANDROID_ROOTFS` and Android rootfs paths, `ld-musl-aarch64` probes `CRAFT64_ATL_ROOTFS` and standard paths, `ld-linux-aarch64` probes desktop/standard paths, and under `--desktop` non-system host `PT_INTERP` paths (such as Homebrew bottles symlinking to `/lib/ld-linux-aarch64.so.1` or bundling a standalone ARM64 loader) follow host symlinks into the guest rootfs with a shared 40-hop budget without selecting host `/` unless it provides a valid AArch64 system loader. Static ELFs use `/` under `binfmt_misc` or run directly without assuming glibc on the host. |
| `CRAFT64_ANDROID_ROOTFS` | Optional Android Bionic rootfs override probed automatically when an ELF requests `linker64`. |
| `CRAFT64_ATL_ROOTFS` | Optional Alpine musl / ATL rootfs override probed automatically when an ELF requests `ld-musl-aarch64.so.1`. |
| `CRAFT64_NO_SUBCMD` | Set to `1` to bypass top-level subcommand forwarding (`app`, `shell`, `binfmt`) and always parse `argv[1]` as a guest program. |
| `CRAFT64_PROFILE_APPLIED` | Set automatically by the dynamic launcher after applying a matched `${XDG_CACHE_HOME:-$HOME/.cache}/craft64/binfmt-profiles.ini` entry so child `execve` calls do not double-inject arguments or environment overrides. |
| `CRAFT64_BINFMT_PROFILE` | Set to `1` to opt into lazy `binfmt-profiles.ini` lookup outside kernel `binfmt_misc` (dynamic `craft64` only; ignored by `craft64-static`). |
| `CRAFT64_BINFMT_PROFILES` | Optional path override for the generated `binfmt-profiles.ini` lookup table. |
| `CRAFT64_CGROUP` | Controls `systemd-run --user --scope` cgroup v2 process-tree isolation in `craft64-app` (`auto`, `on`, or `off`; can also be set in `craft64rc`). |
| `CRAFT64_ENGINE` | Default execution engine (`auto`, `interp` or `jit`). Overridden by `--engine`. |
| `CRAFT64_JIT_PRETRANSLATE` | Default pretranslation mode (`off`, `entry` or `aot`). Overridden by `--jit-pretranslate`. |
| `CRAFT64_ARTIFACT_CACHE` | Directory, `off` or empty. Default uses the in-memory `/dev/shm` shared cache (no per-block disk writes unless `--jit-pretranslate aot` or an explicit directory is set). When AOT uses the default location, it tries an owner-only `$XDG_RUNTIME_DIR/craft64-cache` and then `/tmp/craft64-cache-<euid>`. |
| `CRAFT64_ARTIFACT_CACHE_BYTES` | Unsigned allocation budget, default 268435456. Zero disables disk storage. Invalid text leaves the default. |
| `CRAFT64_SHARED_CACHE` | In-memory `/dev/shm` shared translation cache directory, `off`/`0` to disable, or unset/empty to use `/dev/shm/craft64-<euid>` automatically when `--artifact-cache` is default. The target directory must be owned by `geteuid()` with mode `0700`; an explicit path that fails this check is skipped with a diagnostic on stderr. |
| `CRAFT64_SHARED_CACHE_MB` | Optional `/dev/shm` shared translation cache capacity in MiB (up to 4096 MiB; automatic default scales with available RAM from 32 MiB up to 512 MiB on 8-16 GiB hosts and 1024 MiB on hosts with >=32 GiB available, capped to 25% of free `/dev/shm`). |
| `CRAFT64_AOT_BUNDLE` | Optional path to a single-file read-only `mmap` persistent AOT bundle (`.c64b`), `off`/`0` to disable, or unset to auto-load `${XDG_CACHE_HOME:-$HOME/.cache}/craft64/aot-<fingerprint>.c64b` when present. |
| `CRAFT64_AOT_SAVE` | Set to `1` (default cache path) or an absolute file path to atomically save a compacted `.c64b` persistent AOT bundle from the active `/dev/shm` cache on clean process exit. |
| `CRAFT64_SYSCALL_TRACE` | Presence prints the syscall number, SVC immediate, six raw arguments and signed result to stderr. |
| `CRAFT64_DESKTOP` | Full Linux compatibility mode (`1`, default) or single-task sandbox (`0`, `off`, or `false`). Overridden by `--desktop` / `--sandbox`. |
| `CRAFT64_APERTURE_LIMIT` | Set to `1` in `--desktop` mode to cap `mmap` guest virtual addresses at the host Direct-VA aperture (e.g., 64 GiB on `Sv39`), keeping runtimes that probe from 128 TiB (such as 64-bit Wine) inside Direct-VA. Default is unset (full 48-bit VA limit). |
| `CRAFT64_VA_LIMIT` | Optional `--desktop` guest `mmap` / `mremap` virtual address cap. Accepts `aperture`/`ap` (same as `CRAFT64_APERTURE_LIMIT=1`) or a decimal/hex byte size with optional `K`/`M`/`G`/`T` suffix (e.g., `4t` to keep Darling's `dyld` dylib arena inside Direct-VA on `Sv39` while still permitting fixed mappings above 64 GiB). Clamped to at least 8 GiB and at most the VM limit. |
| `CRAFT64_X86_64_RUNNER` | Default native runner (`PATH`, command name, or `off`) for `EM_X86_64` child binaries. Overridden by `--x86-64-runner`. |
| `CRAFT64_I386_RUNNER` | Default native runner (`PATH`, command name, or `off`) for `EM_386` child binaries. Overridden by `--i386-runner`. |
| `CRAFT64_REPLACE_FEX` | Redirect `FEX`/`FEXInterpreter` launches to `CRAFT64_X86_64_RUNNER` (`1` to enable, `0` default). Overridden by `--replace-fex`. |
| `CRAFT64_X86_KEEP_PRELOAD` | Set to `1` to preserve host `LD_PRELOAD` when delegating to a native x86 runner (by default `LD_PRELOAD` is stripped and saved to `CRAFT64_ORIG_LD_PRELOAD` to prevent cross-architecture `ld.so` errors). |
| `CRAFT64_HOST_THUNKS` | Enable (`1`, default) or disable (`0`) native host-library thunks (`libc`, `libm`, `libmvec`, `vDSO`, `libopenblas`/`libblas`/`libcblas`/`liblapack`, `libfftw3`/`libfftw3f`, `libz`, `libzstd`, `liblz4`, `libbrotli`, `liblzma`, `libbz2`, `libwebp`, `libxxhash`, `libcrypto`, `libpixman`, `libfreetype`, `libpng16`, `libturbojpeg`, `libswscale`, `libswresample`, `libopus`, `libmp3lame`, `libFLAC`, `libdav1d`). |
| `CRAFT64_GRAPHICS_THUNKS` | Enable (`1`) or disable (`0`) host EGL 1.5 / OpenGL ES 3.2 / Vulkan thunks with X11 display bridging and zero-copy `glMapBufferRange` host-buffer mapping. When unset, auto-disabled if `LIBGL_ALWAYS_SOFTWARE=1` or `GALLIUM_DRIVER` selects `virpipe`, `llvmpipe`, or `softpipe`. |
| `CRAFT64_EGL_THUNKS` | Enable (`1`/`on`/`true`) or disable (`0`/`off`/`false`) host EGL / GLES / GL / GLX / GBM thunks independently of Vulkan. Defaults to `CRAFT64_GRAPHICS_THUNKS` when unset, and auto-disables when `GALLIUM_DRIVER=zink` so guest Mesa Zink stays intact. |
| `CRAFT64_VULKAN_THUNKS` | Enable (`1`/`on`/`true`) or disable (`0`/`off`/`false`) host Vulkan (`libvulkan.so`) thunks independently of `CRAFT64_GRAPHICS_THUNKS` and `CRAFT64_EGL_THUNKS`. Opt-in (`0`) by default; requires an exact-VA (`bias == 0`) aperture and stays on guest `libvulkan.so` on biased `Sv39` apertures to avoid split host/guest Vulkan dispatch. |
| `CRAFT64_VIDEO_THUNKS` | Enable (`1`) or disable (`0`) host VA-API (`libva`, `libva-drm`, `libva-x11`) and `libv4l2` hardware video decode thunks. Defaults to the `CRAFT64_GRAPHICS_THUNKS` state when unset. |
| `CRAFT64_GBM_THUNKS` | Set to `1` with graphics thunks enabled to use host GBM for supported DMA-BUF allocation and import/export calls. Requires a compatible host GBM driver and access to the DRM device. This does not enable GBM CPU mapping or surface allocation. |
| `CRAFT64_GFX_TRACE` | Set to `1`/`true` to log graphics thunk setup, first 12 swap stage timings (`wait_ns`, `read_ns`, `flip_ns`, `put_ns`, `damage_px`, `damage_pct`) and per-surface `present-summary` at destroy; set to `2`/`all` to log every swap. |
| `CRAFT64_COMPILER_FD` | Private inherited worker channel. The worker requires one valid decimal descriptor. |
| `CRAFT64_TEST_WORKER` | Recognized private test configuration. The launcher removes it and the compiler channel variable from guest envp. Use the worker-path option to select a production executable. |
| `CRAFT64_JIT_REGION_DIAGNOSTICS`, `CRAFT64_JIT_HOT_MESH_DIAGNOSTICS` | Presence prints compilation batch PC, candidate count and outcome, or demand-discovered successor PCs and dead-flag edge masks, respectively. |
| `CRAFT64_JIT_PERF_MAP`, `CRAFT64_JIT_PERF_DUMP` | On RV64, emit `/tmp/perf-<pid>.map` with RX address, hex byte length and guest-PC symbol. With both switches set, also write `/tmp/perf-<pid>-<start>.bin`. Named slabs stay mapped for the life of the JIT. |
| `CRAFT64_RVC` | Enable (`1`, default) or disable (`0`) publish-time RV64C 16-bit instruction compression for private and shared RX code blocks. |

The test-only ISA and VA selectors belong to the cross harness. Production selection queries host capabilities. [CPU configurations](testing/cross.md)

## Exit and reporting contracts

| Status | Meaning |
| --- | --- |
| 0-255 on normal exit | Low byte supplied by guest `exit` or `exit_group` |
| 2 | Invalid launcher arguments |
| 124 | Instruction limit reached |
| 125 | Engine unavailable, internal or execution/transport failure |
| 126 | Load failure, including an invalid ELF or unavailable interpreter |
| 132 | Illegal or unsupported guest instruction |
| 139 | Guest data or instruction-fetch fault |

For abnormal guest exits the diagnostic includes PC and retired instruction count. Faults can include the instruction encoding, address and access kind. Guest status can have the same number as a launcher diagnostic. Guest stderr is a separate stream in the library report, and shares fd 2 with launcher diagnostics at the CLI.

`native_instructions` and `fallback_instructions` count guest instructions. `body_host_insns` excludes probes and `measured_host_insns` includes instrumentation. `compiled_blocks`, `code_bytes` and `fault_points` describe compilation/installation work. `resident_blocks` and `resident_code_bytes` describe current residency. Loader records report lookups, rejections and installations separately for `shm`, `memo`, `bundle` and `pack`. `pack_hits` sums SHM, memo and disk-pack installations. `aot_index_hits` counts reused indexes and `aot_installs` counts installed bundle members. An index hit can precede many installations. For production timing, leave exact instrumentation and syscall tracing disabled. [CLI report fields](../src/cli/main.c) / [Loader and cache](specs/loader-aot.md)
