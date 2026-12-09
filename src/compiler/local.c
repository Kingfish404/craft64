#include "compiler/compiler.h"

c64_status c64_compile_local(const c64_frozen *r, c64_artifact *out) {
    c64_guest_pc successors[2];
    unsigned count;
    return c64_jit_compile(r, out, successors, &count);
}
