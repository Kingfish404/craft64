# Documentation

| Task | Guide |
| --- | --- |
| Install packages, build from source, or create release archives | [Build and distribution](build.md) |
| Register transparent Linux `binfmt_misc` execution | [Linux binfmt integration](binfmt.md) |
| Choose an engine, limit a run or reuse an AOT bundle | [CLI and environment](cli.md) |
| Determine which guest binaries can run | [Guest profile](guest-profile.md) |
| Check applications, measured Linux limits and desktop/server support | [Ecosystem compatibility](ecosystem.md) |
| Run ARM64 desktop apps and hardware GPU acceleration (EGL/GLES3 thunk & `virpipe`) | [Desktop mode and GPU acceleration](desktop-gpu.md) |
| Install and run ARM64 desktop apps (Steam, WPS, EasyEDA Pro, WeChat) | [Desktop applications guide](../app/README.md) |
| Embed the runtime or trace ownership between modules | [Architecture](architecture.md) |

## Implementation contracts

| Boundary | Specification |
| --- | --- |
| Instruction words, operands and typed effects | [Decoder and semantic IR](specs/decode-ir.md) |
| Generated registers, budgets, links and vector state | [RV64 execution ABI](specs/rv64-abi.md) |
| Page permissions, reservations, invalidation and commit order | [Memory and faults](specs/memory-faults.md) |
| ELF entry, initial stack, descriptors and syscalls | [Linux user ABI](specs/linux-abi.md) |
| Record offsets, keys, integrity and disk indexes | [Artifact wire formats](specs/artifact-wire.md) |
| Worker and executor framing and ownership | [IPC protocols](specs/ipc.md) |
| Prepared images, persistent reuse and timing | [Loader and AOT](specs/loader-aot.md) |

## Verification

[Testing guide](testing/README.md) / [Oracle and replay](testing/oracle.md) / [Formal verification and fuzzing](testing/formal-and-fuzzing.md) / [Cross tests](testing/cross.md) / [Native RV64 and offline verification](testing/rv64-kit.md) / [Benchmarks](testing/benchmarks.md) / [Capability ledger](testing/parity.md)

[Project overview](../README.md)
