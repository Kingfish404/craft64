# RV64 execution ABI

Code-generation ABI 6 targets little-endian RV64 Linux LP64D. The GC binary can start on a U54. Runtime probes enable Zba, Zbb, Zbs and Zicond selectors. RVV requires an enabled vector context and a valid `vlenb` of at least 16. Test selectors request a particular scalar capability mask. The chosen CPU must implement it. [Host probes](../../src/host/linux/caps.c) · [Encoding and model](../../src/jit/rv64/rv64.h)

## Entry, register residency and edges

A shared trampoline bridges the C calling convention and translated code. The native frame points at the guest context, VM, helper entries and dispatch continuation. It carries the remaining budget, return stack and exact counters when enabled. The default register assignment below is part of the generated-code contract. A hot loop can borrow slots or choose a different arrangement, with up to 15 resident guest values. The block carries its actual 32-entry register map. [Register assignment](../../src/jit/rv64/capsule.c) · [Trampoline](../../src/jit/rv64/trampoline.c)

| Guest | Host integer register |
| --- | --- |
| X0 | x9 |
| X1, X2, X3, X4 | x18, x19, x20, x21 |
| SP | x22 |
| X19, X20, X21, X22 | x23, x24, x25, x26 |
| X30, X23 | x27, x30 |

The frontend follows same-page direct branches and freezes up to 96 guest instructions in a trace. A batch can discover up to 96 blocks. Compatible entries chain directly or through writable link cells. Both sides of a conditional can link. Indirect lookup validates the full guest PC against the table entry. BL/BLR and RET cooperate with a 128-entry shadow return stack. A changed LR, underflow, overflow, stale entry or incompatible state returns control to dispatch. [Chain implementation](../../src/jit/chain.c) · [Boundary tests](../../tests/unit/chain.c)

Bounded runs check admission before executing the target. A budget shorter than a block selects an exact prefix, including a zero-length stop at entry. Open-budget code has its own identity. Native instruction retirement, guest PC and visible flags at each exit must agree with stepping the interpreter. Exact counters change generated code and its cache identity. [Run loop](../../src/jit/run.c)

## Vector execution

A 128-bit guest Q register maps to the corresponding RVV vector register. Generated code limits active elements to the guest width even when VLEN is 256. The emitter tracks element width and live/dirty registers. Integer and FP arithmetic, reductions, pairwise operations and whole-Q loads/stores have direct forms. A width change emits a new configuration. Boundaries flush live state as required. Cases outside native admission use the canonical helper, including GC execution. The guard-page test changes SEW and faults with all 32 Q registers dirty. [RVV selector](../../src/jit/rv64/rvv.c) · [RVV tests](../../tests/unit/rvv.c)

The installer checks word encodings, relocation ranges, links and recovery metadata, then seals code pages RX and synchronizes the instruction cache. Cold cells remain writable in separate pages. A source or mapping change retires affected edges before re-entry. Shared slabs keep their constituent code and fault metadata alive until retirement. [Installation](../../src/host/linux/executable.c) · [Fault recovery](memory-faults.md)
