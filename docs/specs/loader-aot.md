# Loader preparation, AOT and reuse

Preparation opens the main ELF, resolves its interpreter inside the guest root, validates segments and builds the initial stack. The resulting loader owns the image and root descriptor. It collects sorted, rebased function candidates from ELF symbols, unwind information and PLT entries, bounded at 4,096. The image identity includes the loaded inputs. Each run initializes process state and refreshes stack random bytes. Guest file offsets, memory writes, registers, TLS and output belong to that run. [Warm loader](../../src/loader/warm.c) · [Function discovery](../../src/elf/functions.c) · [Unwind table reader](../../src/elf/unwind.c)

| Mode | Preparation and execution |
| --- | --- |
| `off` | Freeze and compile traces on demand. The disk block cache can still serve matching requests. |
| `entry` | Default. Seed up to 32 PCs from the entry path, then discover further work on demand. |
| `aot` | Seed a bounded queue with the initial PC and discovered ELF functions, then explore successors and build or map an indexed bundle. |

The AOT planner deduplicates candidate PCs in a bounded queue (8,192 visited entries). It submits waves of at most 16 and at most 1,024 requests. A plan key hashes image and profile identity, mode flags, native ABI, instrumentation and the ordered root PCs. On a cold build the compiler can run locally or out of process. The bundle sorts successful records by PC, so worker completion order does not determine its bytes. [AOT planner](../../src/compiler/aot.c)

A fresh process with a compatible index maps and validates the index during preparation. It issues zero AOT compilation requests and lazily installs compatible members as execution reaches them. Demand compilation can still occur for code outside the plan. The dynamic integration fixture covers a case with zero total fresh-process compile requests. A corrupt or incompatible cache entry is recoverable. `off` for the artifact cache disables persistent storage while preserving in-process preparation. [Bundle validation](artifact-wire.md) · [AOT tests](../../tests/integration/aot.sh)

For a local executor, repeated runs can borrow compatible native code from the loader after checking the new task's source pages. A process executor gets an independent child and can borrow the immutable bundle. The CLI streams a single execution and retains the final output in repeated mode. The library returns a separate report on each call.

## Reading timings

`loader_prepare_ns` measures image preparation. `aot_prepare_ns` isolates plan/index work. `run_ns` is the interval for a run in the launcher. `compile_requests` counts compiler submissions, `aot_requests` counts planning submissions, `aot_index_hits` recognizes a reused disk index and `aot_installs` counts members installed for execution. `aot_index_entries` gives the plan size. Compare cold build, cached fresh process and repeated local runs as separate series. Exact JIT counters are optional. [Runnable cache example](../../README.md#quick-start) · [Startup benchmark](../testing/benchmarks.md)
