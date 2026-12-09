#include "inputs.h"
#include <stdio.h>

int main(void) {
    for (unsigned i = 0; i < samples; ++i) {
        uint32_t seed = i;
        result r;
        for (unsigned round = 0; round < rounds; ++round) {
            operands v;
            r = (result){0};
            inputs(&v, seed);
            for (unsigned j = 0; j < lanes; ++j) {
                r.integer[j] = (v.a[j] + v.b[j]) * v.a[j] ^ v.b[j];
                r.sum[0] += r.integer[j];
                if (v.a[j] > r.maximum[0])
                    r.maximum[0] = v.a[j];
                r.product[j] = (v.x[j] + v.y[j]) * v.y[j];
                r.fused[j] = v.acc[j] - v.x[j] * v.y[j];
            }
            for (unsigned j = 0; j < 2; ++j) {
                r.pair[j] = r.integer[2 * j] + r.integer[2 * j + 1];
                r.pair[j + 2] = v.b[2 * j] + v.b[2 * j + 1];
            }
            seed = next_seed(&r);
        }
        if (fwrite(&r, sizeof(r), 1, stdout) != 1)
            return 1;
    }
    return 0;
}
