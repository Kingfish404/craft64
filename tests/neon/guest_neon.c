#include "inputs.h"

static void kernel(const operands *v, result *out) {
    __asm__ volatile("ldp q0, q1, [%0]\n\t"
                     "add v2.4s, v0.4s, v1.4s\n\t"
                     "mul v2.4s, v2.4s, v0.4s\n\t"
                     "eor v2.16b, v2.16b, v1.16b\n\t"
                     "addp v3.4s, v2.4s, v1.4s\n\t"
                     "addv s4, v2.4s\n\t"
                     "umaxv s5, v0.4s\n\t"
                     "stp q2, q3, [%1]\n\t"
                     "stp q4, q5, [%1,#32]\n\t"
                     "ldp q6, q7, [%0,#32]\n\t"
                     "ldr q8, [%0,#64]\n\t"
                     "fadd v9.4s, v6.4s, v7.4s\n\t"
                     "fmul v9.4s, v9.4s, v7.4s\n\t"
                     "fmls v8.4s, v6.4s, v7.4s\n\t"
                     "stp q9, q8, [%1,#64]"
                     :
                     : "r"(v), "r"(out)
                     : "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9");
}
void _start(void);
void _start(void) {
    int status = 0;
    for (unsigned i = 0; i < samples; ++i) {
        uint32_t seed = i;
        result r;
        for (unsigned round = 0; round < rounds; ++round) {
            operands v;
            inputs(&v, seed);
            kernel(&v, &r);
            seed = next_seed(&r);
        }
        register long x0 __asm__("x0") = 1;
        register const void *x1 __asm__("x1") = &r;
        register long x2 __asm__("x2") = sizeof(r);
        register long x8 __asm__("x8") = 64;
        __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
        if (x0 != sizeof(r)) {
            status = 1;
            break;
        }
    }
    register long x0 __asm__("x0") = status;
    register long x8 __asm__("x8") = 93;
    __asm__ volatile("svc 0" : : "r"(x0), "r"(x8) : "memory");
    __builtin_unreachable();
}
