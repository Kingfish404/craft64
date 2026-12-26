# Cross-architecture verification

Two different QEMU user-mode executables take part. AArch64 QEMU executes guest programs directly to produce an independent observation. RV64 QEMU executes the compiled RV64 test binary or launcher, including the machine code that craft64 emits at run time. The `-L` path for the latter supplies LP64D runtime libraries. The launcher's `--rootfs` option selects the AArch64 guest libraries. [Cross fixture gate](../../mk/cross-test.mk)

The `aarch64-test` target also runs the runtime built for an AArch64 host. A
user-mode runner can handle a syscall before the kernel sees it. For example,
the [video tests](../../tests/unit/thunk_video.c) issue a V4L2 ioctl on a memfd.
Linux returns `ENOTTY` while a runner lacking that ioctl can report `ENOSYS`.
The test probes the same descriptor and operation directly and requires the
desktop call to return the observed error. Invalid guest pointers must still
produce `EFAULT` before forwarding.

| RV64 CPU configuration | What runs |
| --- | --- |
| `sifive-u54` | Baseline RV64GC, optional scalar extensions and RVV disabled in code selection |
| `rv64,zba=true,zbb=true,zbs=true` | RVA22 scalar lowerings (`Zba`/`Zbb`/`Zbs`) without `Zicond` or RVV (e.g. SiFive P550, SpacemiT K1 scalar path) |
| `rv64,zba=true,zbb=true,zbs=true,zicond=true` | RVA23 scalar lowerings with vector selection disabled |
| Same scalar extensions plus `v=true,vext_spec=v1.0,vlen=128` | Vector code execution, full architectural comparisons and dirty-Q fault recovery |
| Same with `vlen=256` | Longer hardware register length, same guest bytes and fault frontier |
| Same with `vlen=512` | Wide RVV 1.0 execution with upper-lane poison checks and 256-byte single-iter `e8/m4` inline memory ops |
| Same with `vlen=1024` | Maximum QEMU 8.2 RVV 1.0 VLEN with upper-lane poison checks, `vstart` fault clearing and `e8/m4` inline memory ops |
| Formal `VLEN=2048..16384` | Dual-solver SMT proofs (Z3 + cvc5) and 16384-bit (`vlenb=2048`) poisoned-VRF evaluation of compiled RVV code (`RV64_TEST_VLENS` supports wider QEMU builds) |

`rv64-test` checks all seven configurations and compares the independently built host and RV64 registry dumps. `CRAFT64_TEST_ISA` (`gc`, `rva22`, `rva23`) and `CRAFT64_TEST_RVV` select tiers in the harness, and `CRAFT64_EXPECT_VLEN` asserts the observed length. `CRAFT64_TEST_VA` accepts `exact`, `biased`, `no-guard` or `portable`. A GC executable remains the entry point throughout the unit suite. The separate RVA22 and RVA23 release kits compile the runtime itself for those ISA profiles. [Root build rules](../../Makefile) / [Capability probes](../../src/core/host/linux/caps.c)

From the checkout, run a dynamic AArch64 program via the GC launcher.

```sh
make cross-build fixtures
qemu-riscv64 -L /usr/riscv64-linux-gnu -cpu sifive-u54 build/rv64/craft64 --engine jit --artifact-cache off --rootfs build/cross/aarch64-rootfs -- build/cross/aarch64-linux/hello-stdio
```

## Process-level checks

The [desktop harness](../../tests/integration/desktop.sh) exercises two ways
of interrupting an AArch64 [restartable sequence](../../tests/integration/desktop_rseq.c).
For `slice`, an explicit instruction budget puts the threaded VM on finite
scheduling slices. For `signal`, a sibling waits until the guest publishes
the descriptor and sends SIGUSR1 to the owner. Both runs require the abort
target and a cleared descriptor. The second also requires signal delivery.
Joining a guest thread can return while host teardown is still in progress.
In that interval the JIT can run with asynchronous interrupts, so a fixed
loop count alone cannot guarantee a scheduling boundary.

The fixture builder stages the guest dynamic linker, six runtime libraries and a file probe. There are 12 ELFs, including freestanding C and assembly, static and dynamic glibc, ET_EXEC and PIE, exit 42, memory exit 23, TLS/atomics, argc/envp/auxv and a file/mmap service probe. The gate checks ELF shape with readelf, then compares status, stdout and stderr including all newlines on five configurations. Guest flags after the image are part of these tests. [Fixture definitions](../../tests/fixtures/aarch64-linux/Makefile) / [Byte and exit expectations](../../tests/integration/fixtures.sh)

A second matrix runs all four local/process compiler and executor combinations through the dynamic ABI fixture, including pipe I/O, fixed-address remapping and anonymous page discard. A small shell adapter invokes the RV64 process worker through QEMU on hosts without binfmt registration. Cache and AOT probes cover new processes, concurrent publication, corrupt data, distinct worker counts and repeated execution with fresh mutable state. [Transport matrix](../../tests/integration/modes.sh) / [Cache probes](../../tests/integration/cache.sh) / [AOT probes](../../tests/integration/aot.sh)

The application gate checks ten application workloads on four execution tiers and runs a separate boundary probe on each. [Application matrix](../ecosystem.md)

The cross Makefile forwards build and test targets. The cross image contains both GNU toolchains and QEMU. A second image can build tools inside RV64 Linux where the container environment supports that architecture. Container image recipes are separate from the native toolchain gate results. [Cross Makefile](../../tools/cross/Makefile) / [Cross image](../../tools/cross/Dockerfile) / [RV64 image](../../tools/cross/Dockerfile.riscv64)
