# CoreMark validation

Run `make coremark-test` from the repository root. The gate verifies the SHA-256 of the pinned EEMBC archive and the protected source MD5 manifest, builds the official Linux port for AArch64, and runs it through the RV64 Linux JIT under QEMU.

The 2K performance seeds select the official list, matrix and state CRCs. The default iteration argument is zero, letting CoreMark calibrate for its ten-second validation requirement. Set `COREMARK_ITERATIONS` for a fixed count. The cumulative final CRC depends on that count. Results and the separate JIT statistics stream are in `build/bench/coremark/`.
