.text
.global _start
.type _start, %function
_start:
    adr x1, slot
    mov x0, #23
    str x0, [x1]
    ldr x0, [x1]
    mov x8, #93
    svc #0
.size _start, . - _start
.data
.balign 8
slot: .quad 0
