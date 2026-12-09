# Launcher and environment

The invocation is `craft64 [OPTIONS] [--] PROGRAM [ARG ...]`. Put each option value in its own argument. Parsing stops at the program or the delimiter. Everything after the program is guest argv, including names that look like runtime options. Repeated value options use the last value. Integers are unsigned decimal with overflow checking. [Option parser](../src/cli/options.c)

| Option | Values and effect |
| --- | --- |
| `--engine` | `auto` (default), `interp` or `jit`. Auto selects the native engine on RV64 Linux and the interpreter on other supported development hosts. |
| `--rootfs` | Directory for guest files and the ELF interpreter. The main executable is opened at the host program path. |
| `--desktop` | Run with the local Linux executor, writable host paths, a rootfs library overlay, host sockets and IPC, threads, fork and exec. |
| `--argv0` | Override guest `argv[0]` while opening the host ELF at `PROGRAM`. Useful for multicall binaries and wrappers. |
| `--max-instructions` | Maximum retired instructions per run. Zero stops before the first instruction. Omission permits an unlimited run. |
| `--jit-pretranslate` | `off` discovers code on demand, `entry` (default) seeds entry successors, `aot` builds or maps the bounded ELF bundle. |
| `--jit-stats` | Enable exact instrumentation. Writes space-separated `key=value` fields to launcher stderr. |
| `--compiler` | `local` (default) or `process`. Both accept frozen requests and produce the same artifact format. |
| `--compiler-workers` | 1–64, applies to both transports. The default is available CPUs minus two, clamped to 1–4. AOT uses the available count clamped to 1–8. |
| `--compiler-worker` | Executable path, allowed with a process compiler. Default is `craft64-compiler-worker` beside the launcher. |
| `--executor` | `local` (default) or `process`. This choice is independent of the compiler transport. |
| `--artifact-cache` | Private cache directory or `off`. An empty value disables storage. Overrides the environment. |
| `--loader-repeat` | Positive run count, default 1. Start each run from the prepared template and return output from the final successful iteration. An abnormal exit stops the loop and reports that iteration. |
| `--loader-timing` | Print loader preparation, per-run wall time and cache/AOT activity in nanoseconds and counts. |
| `--help`, `--version` | Print launcher help or the release version and exit. |
| `--` | End launcher options. Useful for program paths beginning with a dash. |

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
| `CRAFT64_ROOTFS` | Default guest rootfs directory, `off` or empty to disable automatic discovery. Overridden by `--rootfs`. When neither is set, the launcher probes sibling `../share/craft64/rootfs`, `../rootfs`, `/usr/share/craft64/rootfs`, `/usr/local/share/craft64/rootfs`, `/usr/aarch64-linux-gnu` and `/` for `lib/ld-linux-aarch64.so.1`. |
| `CRAFT64_ENGINE` | Default execution engine (`auto`, `interp` or `jit`). Overridden by `--engine`. |
| `CRAFT64_JIT_PRETRANSLATE` | Default pretranslation mode (`off`, `entry` or `aot`). Overridden by `--jit-pretranslate`. |
| `CRAFT64_ARTIFACT_CACHE` | Directory, `off` or empty. The default tries an owner-only `$XDG_RUNTIME_DIR/craft64-cache` and then `/tmp/craft64-cache-<euid>`. An unusable directory leaves execution available. |
| `CRAFT64_ARTIFACT_CACHE_BYTES` | Unsigned allocation budget, default 268435456. Zero disables disk storage. Invalid text leaves the default. |
| `CRAFT64_SYSCALL_TRACE` | Presence prints the syscall number, SVC immediate, six raw arguments and signed result to stderr. |
| `CRAFT64_TRACE_CRASH` | A nonzero value prints desktop guest fault, fatal signal, unsupported instruction, breakpoint and rseq diagnostics to stderr. |
| `CRAFT64_CRASH_LOG` | Append desktop crash diagnostics to this host path, even when stderr is redirected. The file is created with owner-only permissions; if it cannot be opened, diagnostics fall back to stderr. |
| `CRAFT64_TRACE_MISSING_LIBS` | A nonzero value reports `ENOENT` opens for `.so` names absent from the executable directory, its `lib` directory, `LD_LIBRARY_PATH` and common ARM64 rootfs library directories. Known-path lookup misses are filtered; optional library probes can still be reported. |
| `CRAFT64_DESKTOP` | Presence enables `--desktop` host-overlay, threading, IPC and multiprocessing mode. |
| `CRAFT64_HOST_THUNKS` | Enable (`1`, default in `--desktop`) or disable (`0`) native host-library thunks (`libc`, `libm`, `vDSO`, `libz`, `libzstd`, `libcrypto`, `libpixman`). |
| `CRAFT64_GRAPHICS_THUNKS` | Enable (`1`) or disable (`0`) host EGL 1.5 / OpenGL ES 3.2 / Vulkan thunks with X11 display bridging and zero-copy `glMapBufferRange` host-buffer mapping. When unset, auto-disabled if `LIBGL_ALWAYS_SOFTWARE=1` or `GALLIUM_DRIVER` selects `virpipe`, `llvmpipe`, or `softpipe`. |
| `CRAFT64_COMPILER_FD` | Private inherited worker channel. The worker requires one valid decimal descriptor. |
| `CRAFT64_TEST_WORKER` | Recognized private test configuration. The launcher removes it and the compiler channel variable from guest envp. Use the worker-path option to select a production executable. |
| `CRAFT64_JIT_REGION_DIAGNOSTICS`, `CRAFT64_JIT_HOT_MESH_DIAGNOSTICS` | Presence prints compilation batch PC, candidate count and outcome, or demand-discovered successor PCs and dead-flag edge masks, respectively. |
| `CRAFT64_JIT_PERF_MAP`, `CRAFT64_JIT_PERF_DUMP` | On RV64, emit `/tmp/perf-<pid>.map` with RX address, hex byte length and guest-PC symbol. With both switches set, also write `/tmp/perf-<pid>-<start>.bin`. Named slabs stay mapped for the life of the JIT. |

The test-only ISA and VA selectors belong to the cross harness. Production selection queries host capabilities. [CPU configurations](testing/cross.md)

## Exit and reporting contracts

| Status | Meaning |
| --- | --- |
| 0–255 on normal exit | Low byte supplied by guest `exit` or `exit_group` |
| 2 | Invalid launcher arguments |
| 124 | Instruction limit reached |
| 125 | Engine unavailable, internal or execution/transport failure |
| 126 | Load failure, including an invalid ELF or unavailable interpreter |
| 132 | Illegal or unsupported guest instruction |
| 139 | Guest data or instruction-fetch fault |

For abnormal guest exits the diagnostic includes PC and retired instruction count. Faults can include the instruction encoding, address and access kind. Guest status can have the same number as a launcher diagnostic. Guest stderr is a separate stream in the library report, and shares fd 2 with launcher diagnostics at the CLI.

`native_instructions` and `fallback_instructions` count guest instructions. `body_host_insns` excludes probes and `measured_host_insns` includes instrumentation. `compiled_blocks`, `code_bytes` and `fault_points` describe compilation/installation work. `resident_blocks` and `resident_code_bytes` describe current residency. Loader records distinguish `pack_hits`, `aot_index_hits` and `aot_installs`. An index hit can precede many installations. For production timing, leave exact instrumentation and syscall tracing disabled. [CLI report fields](../src/cli/main.c) · [Loader and cache](specs/loader-aot.md)
