.text
.global _start
.type _start, %function
_start:
    adr x2, slot
    msr tpidr_el0, x2
    mrs x1, tpidr_el0
    cmp x1, x2
    b.ne failed
retry:
    ldaxr x3, [x1]
    add x3, x3, #1
    stlxr w4, x3, [x1]
    cbnz w4, retry
    ldar x3, [x2]
    cmp x3, #1
    b.ne failed
    mov x0, #0
    b exit
failed:
    mov x0, #1
exit:
    mov x8, #94
    svc #0
.size _start, . - _start
.data
.quad 0
.bss
.balign 8
slot: .skip 8
