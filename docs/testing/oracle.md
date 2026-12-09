# Architectural oracle

The corpus is tab-separated. Each row supplies layer, unique case name, scalar decoder ID for D0, one or more instruction words, initial-state overrides, assembly and the expected observation SHA-256 for execution cases. The build assembles every instruction with GNU AArch64 binutils and checks the emitted bytes against the manifest. The offline unit suites replay the same expected digests. [Corpus](../../tests/oracle/corpus.tsv) · [Manifest parser](../../tests/oracle/manifest.c)

| Layer | Executed check |
| --- | --- |
| D0 | 75 decode cases cover all 73 scalar IDs and two rejected words. Match the decoded ID or the declared rejection. |
| D1 | 841 single-case observations exercise scalar, helper, FP and vector forms, aliases and architectural edges. |
| D2 | 17 program/state sequences exercise control flow, TLS/FP state, atomics, memory and faults. |
| ELF / workloads | Higher-level cross tests compare complete process output and exit status. Workload tests add CRCs, output digests or the upstream self-check. |

The static AArch64 observer uses Linux signal frames under `qemu-aarch64` with CPU `max,sve=off,sme=off`. It installs the initial registers and PC and captures all X registers, SP, PC, NZCV, 32 full Q registers, FPCR/FPSR, TLS, exception class, fault address and an 8 KiB memory window. The observation structure is 9,000 bytes. The runtime interpreter must agree with the independent observation and frozen digest. RV64 units also compare interpreter and JIT at individual instruction boundaries. [Observer layout](../../tests/oracle/layout.h) · [Guest observer](../../tests/oracle/guest.c) · [Comparison driver](../../tests/oracle/main.c)

Two cases have explicit commit rules. In `edge.stp-second-fault` the first integer store is visible before the second faults. In `program.faulted-vector` the vector pair load preserves the two old registers on an interval fault. The oracle checks that the external first-element observation is one of the declared possibilities and checks the target's prescribed result. All other state is compared byte for byte. The gate reports 856 exact observations and these two frontiers. [Frontier checker](../../tests/oracle/observe.c)

Replay one case from the repository root, retaining its input words and initial state.

```sh
make oracle CASE=edge.nan-payload
```

The per-word ledger joins each corpus case to the actual lifted form or rejection, IR tags, terminator and expected result hash. The documentation gate regenerates it with the host library. The full oracle requires a cross linker, sysroot and QEMU. Ordinary unit replay uses the frozen records and works offline. [Instruction ledger](instructions.tsv) · [Verification matrix](parity.md)
