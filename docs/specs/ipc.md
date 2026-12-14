# Compiler and executor IPC

A private Unix socket connects each process worker. A separate channel connects the launcher to the execution child. The Linux adapter supports sequenced packets and framed streams, SCM_RIGHTS descriptor passing, bounded waits and close-on-exec handling. Only the selected channel crosses the compiler exec boundary. Workers accept `CRAFT64_COMPILER_FD` as a decimal descriptor. [Host transport](../../src/core/host/linux/ipc.c) / [Child lifecycle](../../src/core/host/linux/pidfd.c)

## Envelope

Each message begins with 48 bytes. The zero-padded eight-byte channel magic is followed by LE32 version (1), LE32 operation, LE64 nonzero session generation, LE64 nonzero request ID, LE32 payload length (at most 65,536), LE32 status, LE32 reply flag and a reserved zero word. Requests require zero status. Replies must match the operation, generation, ID and channel. Invalid framing, truncation, unexpected rights, out-of-order replies and stale generations fail the exchange. [Wire header](../../src/compile/ipc/wire.h) / [Control codec](../../src/compile/ipc/control.c)

| Magic | Payload and ownership |
| --- | --- |
| `C64EXEC` | Bootstrap establishes the expected process identity and generation. The clean-exec supervisor also tests the child PID handshake. |
| `C64COMP` | `C64REQ` schema 1 uses a 144-byte header plus guest words. It carries the key and canonical profile. A successful Linux reply carries a sealed artifact fd, LE64 byte count and 32-byte reply digest. |
| `C64VMAP` | 32-byte mapping request with range, permissions and expected mapping epoch. Operations include stage, commit and abort. |
| `C64VBUF` | 24-byte header and bounded data chunks for read, write, fetch, staged write or probe. Complete each chunk before advancing. |
| `C64VRUN` | Budget and canonical context go to the child. A 64-byte event plus the 856-byte context returns the exit, PC, retired count, access fault or syscall state. |
| `C64VFIN` | `C64LFIN` version 3 with 63 little-endian 64-bit fields. The 51 JIT fields are followed by lookup, rejection and installation counts for SHM, memo, bundle and pack, in that order. |

A received artifact fd must have the expected size and seals against writes, growth and shrinkage. The client maps it read-only, validates the digest and artifact identity, then closes the fd and releases the mapping after use. On hosts without the sealed-fd path the compiler protocol also has an inline record form. [Worker protocol](../../src/compile/pool/worker.c) / [Frozen request codec](../../src/compile/pool/compile.c)

The [finalization codec](../../src/compile/ipc/finalize.c) checks the version, field count and exact length. The additional fields are internal to execution reports and leave the public `c64_jit_stats` layout unchanged.

The execution child starts from the prepared image. It owns live code and guest memory while the supervisor handles guest Linux operations. Staged mappings commit as a unit. A protocol or epoch mismatch poisons the session and closes its fd. Normal finalization allows orderly reaping. Worker deadlines and unexpected disconnects cause worker replacement. Private launcher control options must be paired, and recursive process launches are rejected. [Remote execution](../../src/runtime/executor/remote.c) / [Mapping facade](../../src/runtime/executor/local.c) / [Protocol tests](../../tests/unit/ipc.c)

Local and process compilation use the same queue abstraction. It bounds distinct keys at 4,096 and ticket handles at 16,384. Tickets allow duplicate submissions to join existing work, priority promotion, cancellation, waiting and release. Stale completions cannot publish into a changed mapping. The tests exercise saturation, cancel/rejoin, killed/stopped workers, malformed messages, packet/stream behavior and simultaneous cache writers. [Compiler queue](../../src/compile/pool/queue.c) / [Ownership tests](../../tests/unit/compiler.c)
