# Instruction decode and semantic IR

The frontend fetches one aligned, little-endian 32-bit word. Schema 2 gives every scalar operation a stable ID from 1 to 73. The catalogue supplies the mask, fixed bits, operand form and possible effects. The decoder also validates width-dependent allocation rules, shift amounts, immediate masks and register roles. A disassembly alias such as `CMP` still carries the underlying subtract-and-set-flags operation. Reserved encodings have a separate decode result. [Catalogue](../../src/isa/aarch64/decode/opcodes.def) / [Operand decoder](../../src/isa/aarch64/decode/operands.c)

An operand records GPR, SP or ZR and W/X width. An immediate carries raw and expanded bits, signedness and scaling. Memory forms include scaled/unscaled, pre/post-indexed, pair and register-offset addressing. Writeback overlap and overlapping pair destinations have explicit bits. This preserves the original instruction for precise exits and prevents an optimizer from assuming distinct operands.

The helper catalogue declares system, atomic, scalar FP and SIMD forms. Classification refines the mask into widths, lanes, register lists, addressing and state effects. The canonical helper implements those effects against the guest context. Native vector admission consults the classified form and the actual ISA tier. The per-word ledger records that eligibility independently of the execution result. [Helper registry](../../src/isa/aarch64/decode/helper_forms.def) / [Instruction ledger](../testing/instructions.tsv)

## IR numbering and verification

The IR uses dense SSA value IDs. Zero means an absent operand. Types are 32-bit integer, 64-bit integer and guest address. Each operation carries its guest origin and effect sequence. Register imports, writes, flag materialization and memory operations have explicit representations. Addresses are guest values throughout the semantic layer.

| IDs | Tags in order |
| --- | --- |
| 1-6 | CONST, IMPORT, ADD, SUB, MUL, MUL_HIGH |
| 7-14 | AND, OR, XOR, LSL, LSR, ASR, ROR, SHIFT |
| 15-21 | DIV, UNARY, EXTEND, BITFIELD, SELECT, ADDRESS, OFFSET |
| 22-27 | LOAD, STORE, WRITE, FLAGS, LOGIC_FLAGS, COND_FLAGS |
| Terminators 1-6 | FALLTHROUGH, DIRECT, INDIRECT, SYSCALL, COMPARE_ZERO, CONDITIONAL |

The verifier checks the defining operation of each value, use-before-definition, type and arity, operand widths, memory access/size/alignment, ordered effect tokens, per-instruction origin and final terminator. A failed arena allocation rolls back the partial unit. The inventory test lifts all scalar IDs, covers every operation and terminator and verifies the folded results. Its malformed cases independently change address type, result ID, width, origin, effect, register number and branch target. [IR definitions](../../src/compile/ir/ir.h) / [Verifier](../../src/compile/ir/verify.c) / [Inventory and negative tests](../../tests/unit/ir.c)

Upper-bit analysis identifies known zero/sign extension and unused high bits. Last uses bound register lifetimes. The CFG tracks reads and kills of NZCV on successor paths. Folding, deferred flags and coalesced register writes must still expose the right architectural state at a fault, helper call, branch or short budget. Pointer proofs describe a base plus displacement or index and are limited by intervening mutations. [Liveness](../../src/compile/ir/liveness.c) / [Pointer proofs](../../src/compile/ir/pointer_proof.c) / [Native execution ABI](rv64-abi.md)
