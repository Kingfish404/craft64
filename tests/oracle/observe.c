#define _POSIX_C_SOURCE 200809L
#include "oracle.h"
#include "cpu/session.h"
#include "base/endian.h"
#include "base/digest.h"
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static uint64_t pattern(uint64_t *seed) {
    *seed ^= *seed << 13;
    *seed ^= *seed >> 7;
    *seed ^= *seed << 17;
    return *seed;
}

bool oracle_initial(const oracle_case *test, oracle_image *image) {
    *image = (oracle_image){.count = test->count};
    memcpy(image->words, test->words, test->count * sizeof(uint32_t));
    observation *s = &image->initial;
    uint64_t seed = UINT64_C(0xc6402a47b139de65);
    for (unsigned i = 0; i < 31; ++i)
        s->x[i] = pattern(&seed);
    for (unsigned i = 0; i < 32; ++i)
        for (unsigned j = 0; j < 2; ++j)
            s->v[i][j] = pattern(&seed);
    for (unsigned i = 0; i < 8192; ++i)
        s->memory[i] = (uint8_t)(i * 19u + 3u);
    s->sp = ORACLE_DATA + 2048;
    s->pc = ORACLE_ENTRY;
    s->nzcv = 0xa0000000;
    s->tls = 0x100000;
    s->x[20] = ORACLE_DATA + 1024;
    s->x[21] = 16;
    s->x[22] = ORACLE_DATA + 4092;
    s->x[23] = ORACLE_DATA + 8192;
    s->x[30] = ORACLE_ENTRY + 64;
    if (!strcmp(test->setup, "-"))
        return true;
    char setup[sizeof(test->setup)], *save = nullptr;
    strcpy(setup, test->setup);
    for (char *field = strtok_r(setup, ",", &save); field; field = strtok_r(nullptr, ",", &save)) {
        char *equals = strchr(field, '='), *end;
        if (!equals)
            return false;
        *equals++ = '\0';
        errno = 0;
        uint64_t value = strtoull(equals, &end, 16);
        if (*end || errno)
            return false;
        if (!strcmp(field, "zva"))
            image->zva_bytes = (uint32_t)value;
        else if (!strcmp(field, "sp"))
            s->sp = value;
        else if (!strcmp(field, "nzcv"))
            s->nzcv = (uint32_t)value;
        else if (!strcmp(field, "fpcr"))
            s->fpcr = (uint32_t)value;
        else if (!strcmp(field, "fpsr"))
            s->fpsr = (uint32_t)value;
        else {
            unsigned long index = strtoul(field + 1, &end, 10);
            if (*end || index >= 32)
                return false;
            if (*field == 'x' && index < 31)
                s->x[index] = value;
            else if (*field == 'l' || *field == 'h')
                s->v[index][*field == 'h'] = value;
            else
                return false;
        }
    }
    return true;
}

static bool same_report(c64_report_view a, c64_report_view b) {
    return a.kind == b.kind && a.pc.value == b.pc.value && a.origin_pc.value == b.origin_pc.value &&
           a.encoding == b.encoding && a.has_instruction == b.has_instruction &&
           a.instructions == b.instructions && a.svc_immediate == b.svc_immediate &&
           a.fault.address.value == b.fault.address.value && a.fault.kind == b.fault.kind &&
           a.fault.access == b.fault.access && a.fault.size.value == b.fault.size.value;
}
bool oracle_same_boundary(c64_engine *a, c64_engine *b, c64_report_view first, c64_report_view second) {
    if (!same_report(first,second)) return false;
    uint8_t left[C64_CONTEXT_WIRE_SIZE], right[C64_CONTEXT_WIRE_SIZE];
    if (c64_context_encode(&a->context, left, sizeof(left)) != C64_OK ||
        c64_context_encode(&b->context, right, sizeof(right)) != C64_OK ||
        memcmp(left, right, sizeof(left)) || a->vm->count != b->vm->count ||
        a->vm->mapping_epoch != b->vm->mapping_epoch || a->vm->mutation != b->vm->mutation || a->reservation.size != b->reservation.size ||
        a->reservation.epoch != b->reservation.epoch)
        return false;
    for (size_t i = 0; i < a->vm->count; ++i)
        if (a->vm->pages[i]->number != b->vm->pages[i]->number ||
            a->vm->pages[i]->permissions != b->vm->pages[i]->permissions ||
            c64_vm_page_generation(a->vm, a->vm->pages[i]->number * C64_PAGE_SIZE) !=
                c64_vm_page_generation(b->vm, b->vm->pages[i]->number * C64_PAGE_SIZE) ||
            memcmp(c64_page_data(a->vm, a->vm->pages[i]), c64_page_data(b->vm, b->vm->pages[i]),
                   C64_PAGE_SIZE))
            return false;
    return true;
}

bool oracle_observe(const oracle_image *image, observation *out) {
    return oracle_observe_mode(image, out, C64_ENGINE_INTERP, nullptr);
}

bool oracle_observe_mode(const oracle_image *image, observation *out, c64_engine_mode mode, unsigned *boundaries) {
    const observation *s = &image->initial;
    c64_guest_profile profile = c64_profile_default();
    profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
    c64_engine *e = nullptr, *witness = nullptr;
    if (c64_engine_create(&profile, &e) != C64_OK)
        return false;
    bool ok = false;
    c64_vm *vm = c64_engine_memory(e);
    c64_guest_range code = {{ORACLE_CODE}, {4096}}, data = {{ORACLE_DATA}, {8192}},
                    guard = {{ORACLE_DATA + 4096}, {4096}};
    if (c64_engine_set_zva(e, image->zva_bytes) || c64_vm_map(vm, code, 7) || c64_vm_map(vm, data, 3))
        goto done;
    uint8_t bytes[4096];
    for (size_t i = 0; i < 4096; i += 4)
        c64_store_le32(bytes + i, ORACLE_STOP);
    for (size_t i = 0; i < image->count; ++i)
        c64_store_le32(bytes + 0x400 + 4 * i, image->words[i]);
    if (c64_vm_write(vm, ORACLE_CODE, bytes, 4096, nullptr) ||
        c64_vm_write(vm, ORACLE_DATA, s->memory, 8192, nullptr) || c64_vm_protect(vm, guard, 1) ||
        c64_vm_protect(vm, code, 5))
        goto done;
    c64_guest_context *c = c64_engine_context(e);
    memcpy(c->x, s->x, sizeof(c->x));
    memcpy(c->v, s->v, sizeof(c->v));
    c->pc.value = s->pc;
    c->sp = s->sp;
    c->tpidr_el0 = s->tls;
    c->nzcv = s->nzcv;
    c->fpcr = s->fpcr;
    c->fpsr = s->fpsr;
    c64_run_config config = c64_run_config_default();
    config.engine = mode;
    config.pretranslate = C64_PRETRANSLATE_OFF;
    if (boundaries && c64_engine_clone(e,&witness)!=C64_OK) goto done;
    if (c64_engine_configure(e, &config) != C64_OK)
        goto done;
    *out = (observation){0};
    for (unsigned i = 0;; ++i) {
        uint32_t w;
        if (!c64_vm_fetch(vm, c->pc.value, &w, nullptr) && w == ORACLE_STOP)
            break;
        if (i >= 1024)
            goto done;
        c64_report_view exit = c64_engine_step(e);
        if (witness) {
            c64_report_view expected=c64_engine_step(witness);
            if (!oracle_same_boundary(e,witness,exit,expected)) goto done;
            ++*boundaries;
        }
        if (exit.kind == C64_EXIT_BRANCH || exit.kind == C64_EXIT_BLOCK)
            continue;
        /* A zero-length read from stdin is the corpus syscall boundary. Its
           Linux return value is already in X0, so the two observations agree. */
        if (exit.kind == C64_EXIT_SYSCALL && !exit.svc_immediate && c->x[8] == 63 && !c->x[0] &&
            !c->x[2] && exit.origin_pc.value == ORACLE_ENTRY)
            break;
        if (exit.kind == C64_EXIT_BREAKPOINT) {
            out->stop = OBS_BREAKPOINT;
            out->fault_address = exit.origin_pc.value;
        } else if (exit.kind == C64_EXIT_EXCEPTION)
            out->stop = OBS_ILLEGAL;
        else if (exit.kind == C64_EXIT_FAULT) {
            out->stop = exit.fault.kind == C64_FAULT_UNMAPPED     ? OBS_UNMAPPED
                        : exit.fault.kind == C64_FAULT_PROTECTION ? OBS_PROTECTION
                                                                  : OBS_ALIGNMENT;
            out->fault_address = exit.fault.address.value;
        } else
            goto done;
        break;
    }
    memcpy(out->x, c->x, sizeof(c->x));
    memcpy(out->v, c->v, sizeof(c->v));
    out->sp = c->sp;
    out->pc = c->pc.value;
    out->tls = c->tpidr_el0;
    out->nzcv = c->nzcv;
    out->fpcr = c->fpcr;
    out->fpsr = c->fpsr;
    ok = c64_vm_read(vm, ORACLE_DATA, out->memory, 8192, nullptr) == C64_OK;
done:
    c64_engine_destroy(witness);
    c64_engine_destroy(e);
    return ok;
}

bool oracle_compare(const char *name, const observation *actual, const observation *expected) {
    const uint8_t *a = (const void *)actual, *b = (const void *)expected;
    for (size_t i = 0; i < sizeof(*actual); ++i)
        if (a[i] != b[i]) {
            fprintf(stderr,
                    "%s: observation byte %zu: interpreter %02x, QEMU %02x (PC %" PRIx64 "/%" PRIx64
                    ", stop %u/%u, FPSR %x/%x)\n",
                    name, i, a[i], b[i], actual->pc, expected->pc, actual->stop, expected->stop,
                    actual->fpsr, expected->fpsr);
            return false;
        }
    return true;
}

bool oracle_digest(const observation *obs, char hex[static 65]) {
    c64_digest digest;
    if (c64_sha256_bytes((c64_byte_span){(const uint8_t *)obs, sizeof(*obs)}, &digest) != C64_OK)
        return false;
    c64_digest_hex(&digest, hex);
    return true;
}

bool oracle_pair_frontier(const oracle_case *test, const oracle_image *image, observation *qemu) {
    if (!strcmp(test->name, "edge.stp-second-fault")) {
        /* STP W0,W1,[X22],#8 has two ordered scalar effects. Implementations
           can also issue this aligned-register pair as a single wide store. */
        uint8_t first[4];
        c64_store_le32(first, (uint32_t)image->initial.x[0]);
        if (image->count != 1 || image->words[0] != 0x288106c0 ||
            image->initial.x[22] != ORACLE_DATA + 4092 || qemu->stop != OBS_PROTECTION ||
            qemu->fault_address != ORACLE_DATA + 4096 || qemu->pc != ORACLE_ENTRY ||
            (memcmp(qemu->memory + 4092, first, 4) &&
             memcmp(qemu->memory + 4092, image->initial.memory + 4092, 4)))
            return false;
        memcpy(qemu->memory + 4092, first, 4);
        return true;
    }
    if (strcmp(test->name, "program.faulted-vector"))
        return true;
    /* LDP Q0,Q1,[X20],#32 at the last readable 16 bytes. Some QEMU versions
       commit Q0 on the second fault. The SIMD helper stages both transfers.
       Check the exact QEMU alternatives before projecting the target result. */
    if (image->count != 1 || image->words[0] != 0xacc10680 ||
        image->initial.x[20] != ORACLE_DATA + 8192 - 16 || qemu->stop != OBS_UNMAPPED ||
        qemu->fault_address != ORACLE_DATA + 8192 || qemu->pc != ORACLE_ENTRY ||
        (memcmp(qemu->v[0], image->initial.v[0], 16) &&
         memcmp(qemu->v[0], image->initial.memory + 8192 - 16, 16)))
        return false;
    memcpy(qemu->v[0], image->initial.v[0], 16);
    return true;
}
