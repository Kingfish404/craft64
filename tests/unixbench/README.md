# UnixBench validation

Run `make unixbench-test` from the repository root. The gate verifies the SHA-256 of the pinned `kdlucas/byte-unixbench` (`v6.0.1`) archive, builds the official System Index programs for AArch64 (`-O3 -ffast-math -std=gnu89`), and runs them through `craft64 --desktop --engine jit` (`dhry2reg`, `whetstone-double`, `syscall`, `pipe`, `context1`, `spawn`, `fstime`, plus `execl` on native RV64 Linux), verifying valid `COUNT|` metrics and active JIT compilation.

For full 12-workload 1-copy and multi-copy UnixBench System Index scoring across `craft64`, `qemu-aarch64`, `box64`, `felix86`, and native RV64 on physical hardware, run `./tests/bench/rv64-suite.py --host <user@rv64-host> --suites unixbench`.

To keep cross-ISA comparisons fair, `rv64-suite.py` skips workloads where a translator would fall through to native host binaries or another `binfmt_misc` handler: `qemu-aarch64` skips `execl` (no user-mode `-execve` re-entry) and `shell1`/`shell8` (`QEMU_LD_PREFIX` falls through to host `/bin/sh`), `box64` skips `shell1`/`shell8` (no full guest rootfs path virtualizer, so `/bin/sh` and coreutils execute natively on RV64), and `felix86` runs `shell1`/`shell8` only when `CRAFT64_X86_ROOTFS` contains an x86-64 `/bin/sh` and coreutils userland (not a library-only sysroot). See `docs/testing/benchmarks.md` for measured K3 results and details.
