#include "inputs.h"
#include <riscv_vector.h>
#include <stdio.h>

int main(void) {
    const size_t vl = __riscv_vsetvl_e32m1(lanes);
    if (vl != lanes)
        return 1;
    uint32_t even[] = {0, 2, 0, 2}, odd[] = {1, 3, 1, 3};
    for (unsigned i = 0; i < samples; ++i) {
        uint32_t seed = i;
        result r;
        for (unsigned round = 0; round < rounds; ++round) {
            operands v;
            inputs(&v, seed);
            r = (result){0};
            vuint32m1_t a = __riscv_vle32_v_u32m1(v.a, vl), b = __riscv_vle32_v_u32m1(v.b, vl);
            vuint32m1_t sum = __riscv_vadd_vv_u32m1(a, b, vl);
            vuint32m1_t value = __riscv_vxor_vv_u32m1(__riscv_vmul_vv_u32m1(sum, a, vl), b, vl);
            __riscv_vse32_v_u32m1(r.integer, value, vl);
            vuint32m1_t ie = __riscv_vle32_v_u32m1(even, vl), io = __riscv_vle32_v_u32m1(odd, vl);
            vuint32m1_t lo = __riscv_vadd_vv_u32m1(__riscv_vrgather_vv_u32m1(value, ie, vl),
                                                   __riscv_vrgather_vv_u32m1(value, io, vl), vl);
            vuint32m1_t hi = __riscv_vadd_vv_u32m1(__riscv_vrgather_vv_u32m1(b, ie, vl),
                                                   __riscv_vrgather_vv_u32m1(b, io, vl), vl);
            __riscv_vse32_v_u32m1(r.pair, __riscv_vslideup_vx_u32m1(lo, hi, 2, vl), vl);
            vuint32m1_t zero = __riscv_vmv_v_x_u32m1(0, vl);
            r.sum[0] = __riscv_vmv_x_s_u32m1_u32(__riscv_vredsum_vs_u32m1_u32m1(value, zero, vl));
            r.maximum[0] = __riscv_vmv_x_s_u32m1_u32(__riscv_vredmaxu_vs_u32m1_u32m1(a, zero, vl));
            vfloat32m1_t x = __riscv_vle32_v_f32m1(v.x, vl), y = __riscv_vle32_v_f32m1(v.y, vl);
            vfloat32m1_t acc = __riscv_vle32_v_f32m1(v.acc, vl);
            __riscv_vse32_v_f32m1(r.product, __riscv_vfmul_vv_f32m1(__riscv_vfadd_vv_f32m1(x, y, vl), y, vl),
                                  vl);
            __riscv_vse32_v_f32m1(r.fused, __riscv_vfnmsac_vv_f32m1(acc, x, y, vl), vl);
            seed = next_seed(&r);
        }
        if (fwrite(&r, sizeof(r), 1, stdout) != 1)
            return 1;
    }
    return 0;
}
