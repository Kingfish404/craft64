# Loader preparation, AOT and reuse

Preparation opens the main ELF, resolves its interpreter inside the guest root, validates segments and builds the initial stack. The resulting loader owns the image and root descriptor. It collects sorted, rebased function candidates from ELF symbols, unwind information and PLT entries, bounded at 4,096 per image. The image identity includes the loaded inputs. Each run initializes process state and refreshes stack random bytes. Guest file offsets, memory writes, registers, TLS and output belong to that run. [Warm loader](../../src/os/loader/warm.c) / [Function discovery](../../src/os/format/elf/functions.c) / [Unwind table reader](../../src/os/format/elf/unwind.c)

On a desktop launch, `AT_EXECFN` holds the program path as supplied, including
a relative path or symlink. `--argv0` replaces only the first argument. A read
of `/proc/self/exe` identifies the resolved executable. The desktop ABI tests
exercise these three values independently.

| Mode | Preparation and execution |
| --- | --- |
| `off` | Freeze and compile traces on demand. The disk block cache can still serve matching requests. |
| `entry` | Default. Seed up to 32 PCs from the entry path, then discover further work on demand. |
| `aot` | Seed a bounded queue with the initial PC and discovered ELF functions, then explore successors and build or map an indexed bundle. |

The AOT planner deduplicates candidate PCs in a bounded queue (8,192 visited entries). It submits up to 4,096 requests through a sliding window of 16 tickets. The planner retires tickets in submission order, refills each open slot and drains outstanding work on error. A plan key hashes image and profile identity, mode flags, native ABI, instrumentation and the ordered root PCs. On a cold build the compiler can run locally or out of process. The bundle sorts successful records by PC, so worker completion order does not determine its bytes. [AOT planner](../../src/runtime/aot/aot.c)

A local compiler uses a temporary pool on a cold build. Every worker in this pool accepts background planning jobs. A mixed pool with multiple workers reserves one for demand. Local planning workers check the layout of each fresh artifact, compute its block identity and hash the serialized body once. Process compiler replies and imported cache records still require verification of the supplied digest. [Worker scheduling](../../src/compile/pool/queue.c) / [Wire encoding](../../src/compile/artifact/codec.c)

After preparation each demand batch contains a single request, which the loader can compile on the calling thread. A forked AOT executor starts without compiler threads. With `--compiler process` it contacts a dedicated worker on its first uncovered block and validates returned artifacts through the usual process compiler path. The configured worker count still controls parallel planning. [Pool selection](../../src/runtime/jit/run.c) / [Demand lookup](../../src/runtime/jit/cache.c)

A fresh process with a compatible index maps and validates the index during preparation. It issues zero AOT compilation requests and lazily installs compatible members as execution reaches them. Demand compilation can still occur for code outside the plan. The dynamic integration fixture covers a case with zero total fresh-process compile requests. A corrupt or incompatible cache entry is recoverable. With `--artifact-cache off`, both executors can still install members from the prepared memory bundle. The process executor inherits the bytes at fork. [Bundle validation](artifact-wire.md) / [AOT tests](../../tests/integration/aot.sh)

For a local executor, repeated runs can borrow compatible native code from the loader after checking the new task's source pages. A process executor gets an independent child and can borrow the immutable bundle. The CLI streams a single execution and retains the final output in repeated mode. The library returns a separate report on each call.

## Reading timings

`loader_prepare_ns` measures image preparation. `aot_prepare_ns` isolates plan/index work. `run_ns` is the interval for a run in the launcher. `compile_requests` counts compiler submissions, `aot_requests` counts planning submissions, `aot_index_hits` recognizes a reused disk index and `aot_installs` counts members installed for execution. `aot_index_entries` gives the plan size. The first run includes planning submissions. For end-to-end startup, add `loader_prepare_ns` to the first `run_ns`. The former already includes `aot_prepare_ns`.

The `shm`, `memo`, `bundle` and `pack` field prefixes identify the shared translation cache, process memo, AOT members and disk packs. For each source, `_lookups` counts reads attempted after block-cache misses, excluding existence probes. `_rejects` counts incompatible or malformed candidates identified during lookup or installation. `_installs` counts successful installations. A miss or a capacity failure adds no installation. For compatibility, `pack_hits` sums SHM, memo and disk-pack installations. `aot_installs` equals `bundle_installs`. The same member may be installed more than once.

Desktop reports include cumulative counters from finished guest threads, drained once before a JIT is pooled or destroyed. Residency and index sizes describe the reporting engine at the end of the run. Compare cold build, cached fresh process and repeated local runs as separate series. Exact JIT counters are optional. [CLI and cache options](../cli.md#environment) / [Startup benchmark](../testing/benchmarks.md)
