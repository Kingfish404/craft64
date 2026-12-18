# RV64 execution ABI

Code-generation ABI 8 targets little-endian RV64 **Linux 6.6+** LP64D. The GC binary can start on a U54. Runtime probes enable Zba, Zbb, Zbs and Zicond selectors via `riscv_hwprobe`. RVV requires an enabled vector context and a valid `vlenb` of at least 16: when the kernel defaults vector state off (`sysctl abi.riscv_v_default_allow=0`), `c64_host_capabilities()` automatically requests enablement via `PR_RISCV_V_SET_CONTROL` (with `INHERIT` for child `execve` processes) and falls back safely to scalar mode if denied. Test selectors request a particular scalar capability mask. The chosen CPU must implement it. [Host probes](../../src/core/host/linux/caps.c) / [Encoding and model](../../src/compile/backend/rv64/rv64.h)

The [runtime ABI](../../src/core/abi/rv64_abi.h) defines the native frame, link tables and helper entry points. The [emitter](../../src/compile/backend/rv64/emitter.h) owns transient state for one lowering pass. Changes to temporary allocation do not change the ABI unless they change the generated code contract.

## Entry, register residency and edges

A shared trampoline bridges the C calling convention and translated code. The native frame points at the guest context, VM, helper entries and dispatch continuation. It carries the remaining budget, return stack and exact counters when enabled. The default register assignment below is part of the generated-code contract. A hot loop can borrow slots or choose a different arrangement, with up to 15 resident guest values. The block carries its actual 32-entry register map. [Register assignment](../../src/compile/backend/rv64/capsule.c) / [Trampoline](../../src/compile/backend/rv64/trampoline.c)

| Guest | Host integer register |
| --- | --- |
| X0 | x9 |
| X1, X2, X3, X4 | x18, x19, x20, x21 |
| SP | x22 |
| X19, X20, X21, X22 | x23, x24, x25, x26 |
| X30, X23 | x27, x30 |

The frontend follows same-page direct branches and freezes up to 192 guest instructions in a trace. Demand lookup submits one block at a time. Compatible entries chain directly or through writable link cells. Both sides of a conditional can link. Indirect lookup validates the full guest PC against the table entry. BL/BLR and RET cooperate with a 128-entry shadow return stack. A changed LR, underflow, overflow, stale entry or incompatible state returns control to dispatch. [Chain implementation](../../src/runtime/jit/chain.c) / [Boundary tests](../../tests/unit/chain.c)

Bounded runs check admission before executing the target. A budget shorter than a block selects an exact prefix, including a zero-length stop at entry. Open-budget code has its own identity. Native instruction retirement, guest PC and visible flags at each exit must agree with stepping the interpreter. Exact counters change generated code and its cache identity. [Run loop](../../src/runtime/jit/run.c)

## Vector execution

A 128-bit guest Q register maps to the corresponding RVV vector register. Generated code limits active elements to the guest width across VLEN 128 through 16384 (probed up to the RVV 1.0 architectural maximum `vlenb <= 8192`, i.e. 65536 bits). The emitter tracks element width and live/dirty registers. Integer and FP arithmetic, reductions, pairwise operations and whole-Q loads/stores have direct forms. A width change emits a new configuration. Boundaries flush live state as required. Cases outside native admission use the canonical helper, including GC execution. The guard-page test changes SEW and faults with all 32 Q registers dirty; the wide-VLEN suite poisons upper lanes `[16..vlenb-1]` before execution and checks `vstart == 0` on partial vector load faults; and the formal suite proves VLEN-independence and evaluates compiled RVV code on a poisoned 16384-bit vector register file. [RVV selector](../../src/compile/backend/rv64/rvv.c) / [RVV tests](../../tests/unit/rvv.c) / [Formal checks](../../tests/formal/check_impl.c)

For integer ADDP, UMINP and UMAXP, the [pairwise selector](../../src/compile/backend/rv64/rvv/alu.c) consumes both sources before overwriting a potentially overlapping destination. Equal sources share a pair of gathers. The index wraps at the guest lane count so wider physical vectors cannot expose extra lanes.

The installer checks word encodings, relocation ranges, links and recovery metadata, then seals code pages RX and synchronizes the instruction cache. Cold cells remain writable in separate pages. A source or mapping change retires affected edges before re-entry. Shared slabs keep their constituent code and fault metadata alive until retirement. [Installation](../../src/runtime/jit/arena.c) / [Fault recovery](memory-faults.md)
