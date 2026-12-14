# Runtime architecture

The launcher and library share the same image and run configuration. Executing an ELF involves three owners with different lifetimes. The loader keeps the initial memory image, entry metadata and root directory. A run owns a guest context, mutable memory and Linux process state. A compiler accepts immutable instruction snapshots and returns relocatable code. Only the executor can bind a result to its live VM and publish an entry point. [Public API](../include/craft64/craft64.h) / [Loader implementation](../src/os/loader/warm.c)

| Module | Input | Output or ownership |
| --- | --- | --- |
| ELF and loader | Main ELF, optional interpreter, argument/environment byte vectors | Validated load segments, stack, sorted entry candidates and reusable template |
| Decoder and lifter | Aligned PC, little-endian word, guest profile | Typed scalar IR or a classified helper with explicit architectural effects |
| CPU and VM | Canonical state, page map and instruction budget | Retired instructions, observable exit, fault or syscall |
| Compiler | Frozen source words, profile, code-generation mode | Immutable schema-3 artifact, independent of worker count |
| JIT and host adapter | Artifact plus a live, compatible mapping | RX slab, separate writable link cells and a fault map valid for the slab lifetime |
| Linux personality | SVC number, X0-X5, checked memory operations | AArch64 result or negative errno, descriptor state and output streams |
| Executor transport | Context, budget and bounded memory requests | Same run event for local or process ownership |

## Embedding

Include `<craft64/craft64.h>` and link the built `libcraft64.a` with `-lm -pthread`. Initialize a `c64_guest_profile` with `c64_profile_default`. Create a `c64_engine`, map pages through `c64_engine_memory` and populate them with `c64_vm_write`. Set the aligned starting PC in `c64_engine_context`. `c64_engine_step` runs to an instruction boundary. `c64_engine_run` follows internal branches until the budget or an observable exit. A present zero budget is valid. An exit reports its kind and retired count, with a guest address and access descriptor on a fault. [Engine interface](../include/craft64/engine.h) / [VM interface](../include/craft64/memory.h)

An engine clone snapshots registers, memory contents, permissions, generations and exclusive state. This is the basis for differential tests. `c64_guest_context` has 64-byte alignment and an 896-byte in-memory layout. Use the dedicated 856-byte little-endian context codec for persistence or transport. [Context layout](../include/craft64/context.h) / [Context codec](../src/core/base/context.c)

For a process image, supply `c64_image_config` and `c64_run_config_default()` to `c64_loader_prepare`. The loader exposes borrowed views of executable ranges, function PCs and image identity until destruction. `c64_loader_run` returns an independently owned `c64_run_report`. Read its view and statistics, then call `c64_run_report_destroy`. Destroy the loader after its last run. Callers providing service hooks retain their opaque state for the duration of use. Clock, entropy and output hooks let a test control observations at the syscall boundary. [Loader interface](../include/craft64/loader.h)

## Execution and publication

On demand, the CPU fetches a guest word from executable memory. The interpreter evaluates verified scalar IR or calls the corresponding architectural helper. The RV64 backend freezes a bounded trace, compiles it and validates its source against current page generations before installation. A legal helper can execute through canonical state when native lowering is unavailable. The dispatcher can cache that decision. A code write invalidates the decision along with other affected entries. The memory epoch, guest PC and block identity matter at publication and re-entry. [Decoder](specs/decode-ir.md) / [RV64 ABI](specs/rv64-abi.md) / [Faults](specs/memory-faults.md)

Local workers share a bounded queue of [frozen requests](../src/compile/artifact/request.h). The compiler interface depends on the request and artifact definitions. The executor owns the live VM, code cache and publication state. Process workers receive the same bytes over a private socket. With process execution, the forked execution child owns its JIT and live guest pages. The parent issues checked memory operations and handles Linux syscalls. A separate clean-exec supervisor handshake has its own protocol test. [IPC](specs/ipc.md) / [Artifact format](specs/artifact-wire.md)

## Key design properties

- **Self-contained C23 pipeline**: project-owned AArch64 decoder, lifter, typed SSA-style IR, verifier, folding/liveness/pointer-proof passes, portable interpreter, RV64/RVV encoder, and register allocator.
- **Strict W^X publication**: compiled slabs transition to RX after validation and relocation; same-slab branches patch to direct `jal` before sealing, while cross-slab direct links use separate writable link cells.
- **Direct-VA & precise fault recovery**: guest memory maps into a guarded 32 GiB Direct-VA aperture (plus a lazily allocated 4,096-entry `hi_tlb` per JIT for higher addresses) with a hardware `SIGSEGV` handler and address-ordered `c64_fault_map` for exact architectural state recovery on scalar, RVV, and `RV_AMO` faults.
- **Global register capsule & RAS chaining**: keeps resident guest registers across hot chains and pairs native calls/returns with the hardware return-address stack and guest target verification.
- **Parallel desktop execution & Probation-CLOCK GC**: per-thread JIT caches with lock-free FNV-1a translation memo reuse, `O(1)` `code_epoch` synchronization on data-only mappings, per-thread lock-free asymmetric `exec_gate` for cross-thread memory/code updates, and Epoch + Probation-CLOCK executable arena reclamation.
- **Native host-library & GPU thunks**: dynamically intercepts hot guest libraries (`libc`, `libm` via direct FP-register trampolines, `vDSO`, `libz`, `libzstd`, `libcrypto`, `libpixman`) and GPU APIs (`libEGL`, `libGLESv2`, `libvulkan`) via runtime `dlopen` with zero extra link dependencies. [Host thunks](../src/bridge/thunk/host_thunk.c) / [Graphics thunks](../src/bridge/graphics/graphics_thunk.c)
- **Embeddable C API & extension boundary**: `include/craft64/` exposes VM, engine, loader, report, and versioned thunk/syscall/virtual-mount extension hooks without adding overhead to normal guest execution.
