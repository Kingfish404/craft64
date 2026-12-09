# Embench-IoT validation

Run `make embench-test` with SCons, the AArch64 cross compiler and both QEMU user-mode runners installed. The gate checks the pinned upstream archive SHA-256, then uses the upstream build and self-checks with the hosted scalar board support. The default global scale factor is one.

Each program in `workloads.txt` must exit successfully under both AArch64 QEMU and the RV64 JIT. The gate records each translated run's counters in `build/bench/embench/<workload>.stats`.
