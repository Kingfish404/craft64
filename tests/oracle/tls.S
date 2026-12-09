.text
.global oracle_tls
.type oracle_tls, %function
oracle_tls:
    mrs x1, tpidr_el0
    msr tpidr_el0, x0
    mov x0, x1
    ret
.size oracle_tls, .-oracle_tls
.section .note.GNU-stack,"",%progbits
