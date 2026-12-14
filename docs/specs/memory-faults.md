# Guest memory and precise faults

A VM owns sorted 4 KiB guest pages with independent read, write and execute permissions. Memory APIs take guest addresses and lengths. Ranges are checked for wrap, the guest VA limit, alignment when required, mapping and permissions. The first inaccessible byte identifies the fault address. Checked writes validate the entire interval and acquire all required backing before changing guest bytes, generations or the exclusive reservation. Multi-page accesses locate the first page once and verify consecutive page numbers and permissions under the same lock or execution gate. Page zero is a representable guest address. [VM API](../../include/craft64/memory.h) / [Checked access](../../src/core/vm/checked_memory.c)

| Change | Consequence |
| --- | --- |
| Map, unmap, protect, staged install | Advance mapping state. TLB entries carry the epoch used to translate the page. Failed transactional replacement preserves the old image. |
| Successful guest store | Advance memory mutation state and the affected page generation. A single-task exclusive reservation becomes invalid even for a write made through the public VM API. |
| Store to executable guest memory | Stop the current native chain at the completed guest instruction. Recheck source generations before following existing links. |
| Load/store exclusive, CLREX | A reservation identifies the address, size and mutation state. Failed store-exclusive returns its status without writing guest bytes. |
| Clone | Preserve canonical state, permissions, page contents, generations and reservation data. Subsequent runs own their mutations. |

## Address translation tiers

The checked tier uses a 64-entry software TLB. Its hit path still checks the guest page and permissions. Cross-page operations can require multiple translations. On a compatible 4 KiB Linux host the JIT can reserve a 32 GiB aperture at the guest addresses or at a bias. The reservation starts inaccessible. Only mapped guest pages receive backing, with a second writable alias for checked VM operations. If a mapping cannot be represented, the VM can preserve contents and revert to checked access. [Direct mapping](../../src/core/vm/direct_va.c) / [Mapping changes](../../src/core/vm/mapping.c)

A slim anonymous page has no inline payload. Outside an active Direct-VA alias, reads may use the common zero page. The checked TLB skips slim pages, and the high-address TLB skips unbacked pages. Writers and futex users first acquire a stable page address. Concurrent first accesses publish one allocation and discard competing allocations. VM teardown and replacement release a pinned page only after the final reference drops. Adjacent owned file mappings can share one unmap call. Borrowed storage and heap payloads have separate lifetimes. [Page ownership](../../src/core/vm/pages.c) / [VM tests](../../tests/unit/vm.c)

Scalar, vector and atomic slow paths share a [high-address TLB](../../src/runtime/jit/hi_tlb.c) for pages outside the aperture. Each JIT allocates its 4,096 entries on the first eligible access. Exact instrumentation leaves it disabled. Allocation failure keeps the checked path available. Fast writes require a writable, non-executable page without aliases. A change of mapping epoch or fast-store mode clears only populated groups. Fork and VM rebinding invalidate inherited entries.

The [chain synchronizer](../../src/runtime/jit/chain.c) checks both epoch reads for every pending code invalidation before removing any slab. On larger working sets it merges overlapping and adjacent page ranges, preserving gaps. Missing, inconsistent or overwritten records force a full link refresh.

Exact placement depends on the first 64 KiB remaining inaccessible. The Linux probe checks both the minimum allowed mapping address and the absence of host mappings in that range. A low guest page also rules out exact placement. Automatic mode may choose a biased aperture. An explicit exact request falls back to checked access if the reservation is unavailable. [Pair fault and fallback tests](../../tests/unit/fault.c)

The guarded tier can share a range proof across accesses to an unchanged base. Indexed proofs require suitable upper guards. A changed register, mapping, alignment or access shape can force a new guard or a slow path. The tests exercise exact, biased, unguarded and portable mappings, signed offsets, page crossings and the aperture end. [Pointer analysis](../../src/compile/ir/pointer_proof.c) / [Memory emission](../../src/compile/backend/rv64/memory.c)

## Recovery at an instruction boundary

The backend folds a signed extension into its source load only within the same guest instruction. A later signed use must preserve the original unsigned value at intervening fault and budget boundaries. [Load coalescing](../../src/compile/backend/rv64/coalesce.c) / [Boundary tests](../../tests/unit/fault.c)

Each faultable generated site records its code offset, recovery/slow offsets, guest origin, access kind, size and completed element. Publication rebases these offsets and associates the correct resident-register layout with the block. The Linux signal handler looks up the generated PC in the executing thread's active metadata, recovers the state or selects the slow continuation, and chains unrelated signals to the prior handler. Fault maps share the lifetime of their code. [Signal adapter](../../src/runtime/jit/fault_signal.c) / [Deoptimization](../../src/runtime/jit/deopt.c)

| Stop point | Required visible state |
| --- | --- |
| Failing fetch or first scalar access | PC identifies the failing instruction. Earlier completed instructions remain retired. |
| Second integer pair access | The first scalar load/store remains committed. The faulting instruction has not retired and base writeback is deferred. |
| SIMD pair interval fault | Stage vector transfers against the full interval. A failed load preserves both destinations. |
| Budget between linked instructions | Registers, PC, NZCV and retired count match exactly the admitted prefix. |
| Scalar fault after vector work | Recover committed Q values including dirty registers across an element-width transition. |

The oracle specifies both pair-fault frontiers explicitly. The RV64 unit suite also exercises concurrent signal-time projections with different resident layouts. [Fault cases](../../tests/unit/fault.c) / [Independent observations](../testing/oracle.md)
