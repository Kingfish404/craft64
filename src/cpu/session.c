#include "jit/frontend.h"
#include "base/checked.h"
#include <stdlib.h>
#include <string.h>

static c64_engine *allocate_engine(void) {
    c64_engine *e = aligned_alloc(alignof(c64_engine), sizeof(c64_engine));
    if (e)
        *e = (c64_engine){0};
    return e;
}

c64_status c64_engine_create(const c64_guest_profile *profile, c64_engine **out) {
    if (!out)
        return C64_ERR_ARGUMENT;
    *out = nullptr;
    c64_status st = c64_profile_validate(profile);
    if (st != C64_OK)
        return st;
    c64_engine *e = allocate_engine();
    if (!e)
        return C64_ERR_NOMEM;
    e->profile = *profile;
    st = c64_vm_create(profile->va_bits, &e->vm);
    if (st != C64_OK) {
        free(e);
        return st;
    }
    e->reservation.address = &e->context.exclusive_address;
    e->vm->monitor = &e->reservation;
    *out = e;
    return C64_OK;
}

c64_status c64_engine_clone(const c64_engine *src, c64_engine **out) {
    if (!src || !out)
        return C64_ERR_ARGUMENT;
    *out = nullptr;
    c64_engine *e = allocate_engine();
    if (!e)
        return C64_ERR_NOMEM;
    e->context = src->context;
    e->profile = src->profile;
    e->virtual_counter = src->virtual_counter;
    e->wall_clock_counter = src->wall_clock_counter;
    e->reservation = src->reservation;
    e->reservation.address = &e->context.exclusive_address;
    e->exited = src->exited;
    e->exit_code = src->exit_code;
    e->zva_bytes = src->zva_bytes;
    e->dit = src->dit;
    memcpy(e->sve_p, src->sve_p, sizeof(e->sve_p));
    e->sve_ffr = src->sve_ffr;
    c64_status st = c64_vm_clone(src->vm, &e->vm);
    if (st != C64_OK) {
        free(e);
        return st;
    }
    e->vm->monitor = &e->reservation;
    if (src->jit) {
        c64_run_config cfg = c64_run_config_default();
        cfg.engine = C64_ENGINE_JIT;
        cfg.pretranslate = C64_PRETRANSLATE_OFF;
        cfg.va_mode = src->jit->va_mode;
        cfg.jit_stats = src->jit->exact;
        st = c64_jit_enable(e, &cfg, &src->jit->image);
        if (st != C64_OK) {
            c64_engine_destroy(e);
            return st;
        }
    }
    *out = e;
    return C64_OK;
}
c64_status c64_engine_create_thread_with_jit(c64_engine *parent, struct c64_jit *pooled,
                                             c64_engine **out) {
    if (!parent || !out)
        return C64_ERR_ARGUMENT;
    *out = nullptr;
    c64_engine *e = allocate_engine();
    if (!e)
        return C64_ERR_NOMEM;
    e->context = parent->context;
    e->profile = parent->profile;
    e->wall_clock_counter = parent->wall_clock_counter;
    e->vm = parent->vm;
    e->zva_bytes = parent->zva_bytes;
    e->dit = parent->dit;
    memcpy(e->sve_p, parent->sve_p, sizeof(e->sve_p));
    e->sve_ffr = parent->sve_ffr;
    e->shared_vm = true;
    e->reservation.address = &e->context.exclusive_address;
    if (parent->jit) {
        if (pooled) {
            e->jit = pooled;
        } else {
            c64_status st = c64_jit_enable_thread(e, parent->jit);
            if (st != C64_OK) {
                free(e);
                return st;
            }
        }
    }
    *out = e;
    return C64_OK;
}
c64_status c64_engine_create_thread(c64_engine *parent, c64_engine **out) {
    return c64_engine_create_thread_with_jit(parent, nullptr, out);
}

void c64_engine_destroy(c64_engine *e) {
    if (e) {
        /* A thread engine owns its JIT and borrows the process VM. */
        c64_jit_destroy(e->jit);
        if (!e->shared_vm)
            c64_vm_destroy(e->vm);
        free(e);
    }
}
c64_vm *c64_engine_memory(c64_engine *e) {
    return e->vm;
}
c64_guest_context *c64_engine_context(c64_engine *e) {
    return &e->context;
}
c64_status c64_engine_set_zva(c64_engine *e, unsigned size) {
    if (!e || (size && (size < 4 || size > 2048 || !c64_is_power_of_two(size))))
        return C64_ERR_ARGUMENT;
    e->zva_bytes = size;
    return C64_OK;
}
void c64_engine_process_exit(c64_engine *e, uint8_t status) {
    c64_clear_monitor(e);
    e->exited = true;
    e->exit_code = status;
}
void c64_clear_monitor(c64_engine *e) {
    c64_reservation_clear(&e->reservation);
}
