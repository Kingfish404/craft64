#define _GNU_SOURCE
#include "loader/host_thunk.h"
#include "base/endian.h"
#include "cpu/session.h"
#include "linux/desktop.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum {
    HOST_SLOT_MAX = 4096,
    CB_SLOT_MAX = 64,
    STR_CACHE_MAX = 512
};

typedef struct {
    void *host_sym;
    const c64_host_sym_desc *desc;
    c64_vm *stub_vm;
    uint64_t stub_pc;
} host_slot;

typedef struct {
    c64_vm *vm;
    uint64_t guest_pc;
    bool in_use;
} cb_slot;

typedef struct {
    const char *host_ptr;
    uint64_t guest_addr;
} str_cache_entry;

static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;
static host_slot host_slots[HOST_SLOT_MAX];
static unsigned host_slot_count;

static pthread_mutex_t cb_lock = PTHREAD_MUTEX_INITIALIZER;
static cb_slot cb_slots[CB_SLOT_MAX];

static pthread_mutex_t arena_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t arena_cursor;
static c64_vm *arena_vm;
static str_cache_entry str_cache[STR_CACHE_MAX];
static unsigned str_cache_count;
static uint64_t stub_cursor;
static c64_vm *stub_vm;

static thread_local c64_engine *active_thunk_engine;

static bool host_thunks_enabled(const c64_vm *vm) {
    if (!vm || !vm->wall_clock)
        return false;
    const char *env = getenv("CRAFT64_HOST_THUNKS");
    if (env && !strcmp(env, "0"))
        return false;
    return true;
}

static bool graphics_thunks_enabled(void) {
    const char *env = getenv("CRAFT64_GRAPHICS_THUNKS");
    if (env) {
        if (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "false"))
            return false;
        if (!strcmp(env, "1") || !strcmp(env, "on") || !strcmp(env, "true"))
            return true;
    }
    /* Auto mode: keep guest Mesa intact when software rendering or virpipe is
       explicitly selected so Route 2 (virgl) and llvmpipe work transparently. */
    const char *sw = getenv("LIBGL_ALWAYS_SOFTWARE");
    if (sw && !strcmp(sw, "1"))
        return false;
    const char *gal = getenv("GALLIUM_DRIVER");
    if (gal && (!strcmp(gal, "virpipe") || !strcmp(gal, "llvmpipe") || !strcmp(gal, "softpipe")))
        return false;
    return true;
}

static bool ensure_thunk_regions(c64_vm *vm) {
    if (!vm || vm->remote)
        return false;
    if (c64_vm_probe(vm, C64_THUNK_STUB_BASE, C64_PAGE_SIZE, C64_ACCESS_FETCH, 4, nullptr) !=
        C64_OK) {
        c64_guest_range stub_r = {{C64_THUNK_STUB_BASE}, {C64_THUNK_STUB_SIZE}};
        if (c64_vm_map(vm, stub_r, C64_PERM_READ | C64_PERM_WRITE) != C64_OK)
            return false;
        uint32_t page[C64_PAGE_SIZE / 4];
        for (size_t i = 0; i < C64_PAGE_SIZE / 4; ++i)
            page[i] = 0xd65f03c0u; /* ret */
        for (uint64_t off = 0; off < C64_THUNK_STUB_SIZE; off += C64_PAGE_SIZE) {
            if (!off)
                page[0] = 0xd4200000u; /* brk #0: callback return sentinel */
            else
                page[0] = 0xd65f03c0u;
            if (c64_vm_write(vm, C64_THUNK_STUB_BASE + off, page, sizeof(page), nullptr) != C64_OK)
                return false;
        }
        if (c64_vm_protect(vm, stub_r, C64_PERM_READ | C64_PERM_EXEC) != C64_OK)
            return false;
    }
    if (c64_vm_probe(vm, C64_THUNK_ARENA_BASE, C64_PAGE_SIZE, C64_ACCESS_WRITE, 1, nullptr) !=
        C64_OK) {
        c64_guest_range arena_r = {{C64_THUNK_ARENA_BASE}, {C64_THUNK_ARENA_SIZE}};
        if (c64_vm_map(vm, arena_r, C64_PERM_READ | C64_PERM_WRITE) != C64_OK)
            return false;
    }
    return true;
}

void *c64_thunk_g2h(c64_native_frame *f, uint64_t guest_addr, size_t len, bool write) {
    if (!guest_addr)
        return nullptr;
    c64_vm *vm = f->vm;
    size_t check = len ? len : 1;
    if (check - 1 > UINT64_MAX - guest_addr)
        return nullptr;
    const uint8_t *perm = vm->direct.permissions;
    if (perm && guest_addr < C64_APERTURE && check <= C64_APERTURE - guest_addr) {
        uint64_t first = guest_addr >> 12, last = (guest_addr + check - 1) >> 12;
        for (uint64_t p = first; p <= last; ++p) {
            if (write) {
                if ((perm[p] & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE)
                    return nullptr;
            } else if (!(perm[p] & C64_PERM_READ)) {
                return nullptr;
            }
        }
        return (void *)(f->bias + guest_addr);
    }
    /* High guest VA (>= C64_APERTURE, e.g. Chromium PartitionAlloc cages):
       require an explicit caller-supplied byte bound (len > 0) and verify that
       every covered backing page is contiguous in host memory. Unbounded 'p'/'w'
       pointers (len == 0) cannot safely cross non-contiguous 4 KiB page structs. */
    if (!len)
        return nullptr;
    uint64_t first_num = guest_addr >> 12, last_num = (guest_addr + len - 1) >> 12;
    uint64_t count64 = last_num - first_num + 1;
    if (count64 > vm->count)
        return nullptr;
    size_t count = (size_t)count64;
    size_t idx = c64_page_position(vm, first_num);
    if (idx + count > vm->count)
        return nullptr;
    uint8_t *base = nullptr;
    for (size_t i = 0; i < count; ++i) {
        c64_page *p = vm->pages[idx + i];
        if (p->number != first_num + i)
            return nullptr;
        if (write) {
            if ((p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE ||
                c64_page_aliased(p))
                return nullptr;
        } else if (!(p->permissions & C64_PERM_READ)) {
            return nullptr;
        }
        uint8_t *data = c64_page_data(vm, p);
        if (!i)
            base = data;
        else if (data != base + i * C64_PAGE_SIZE)
            return nullptr;
    }
    return base ? (void *)(base + (guest_addr & (C64_PAGE_SIZE - 1))) : nullptr;
}

static uint64_t c64_thunk_h2g(c64_native_frame *f, const void *host_ptr) {
    if (!host_ptr)
        return 0;
    uintptr_t p = (uintptr_t)host_ptr;
    if (p >= f->bias && p - f->bias < C64_APERTURE)
        return (uint64_t)(p - f->bias);
    return (uint64_t)p;
}

static uint64_t c64_thunk_mirror_cstr(c64_vm *vm, const char *host_str) {
    if (!vm || !host_str)
        return 0;
    size_t len = strlen(host_str) + 1;
    if (len > C64_THUNK_ARENA_SIZE / 4)
        return 0;
    pthread_mutex_lock(&arena_lock);
    if (arena_vm != vm) {
        arena_vm = vm;
        arena_cursor = 0;
        str_cache_count = 0;
    }
    for (unsigned i = 0; i < str_cache_count; ++i) {
        if (str_cache[i].host_ptr == host_str) {
            uint64_t cached = str_cache[i].guest_addr;
            pthread_mutex_unlock(&arena_lock);
            return cached;
        }
    }
    if (arena_cursor + len > C64_THUNK_ARENA_SIZE)
        arena_cursor = 0;
    uint64_t gaddr = C64_THUNK_ARENA_BASE + arena_cursor;
    if (vm->direct.permissions && gaddr < C64_APERTURE &&
        (vm->direct.permissions[gaddr >> 12] & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) ==
            (C64_PERM_READ | C64_PERM_WRITE)) {
        memcpy((void *)(vm->direct.bias + gaddr), host_str, len);
        arena_cursor = (arena_cursor + len + 7u) & ~UINT64_C(7);
        if (str_cache_count < STR_CACHE_MAX)
            str_cache[str_cache_count++] = (str_cache_entry){host_str, gaddr};
    } else {
        gaddr = 0;
    }
    pthread_mutex_unlock(&arena_lock);
    return gaddr;
}

static uint16_t alloc_host_slot(void *host_sym, const c64_host_sym_desc *desc) {
    pthread_mutex_lock(&host_lock);
    for (unsigned i = 0; i < host_slot_count; ++i) {
        if (host_slots[i].host_sym == host_sym && host_slots[i].desc == desc) {
            uint16_t id = (uint16_t)(C64_THUNK_HOST_BASE + i);
            pthread_mutex_unlock(&host_lock);
            return id;
        }
    }
    if (host_slot_count >= HOST_SLOT_MAX) {
        pthread_mutex_unlock(&host_lock);
        return C64_LIBC_NONE;
    }
    unsigned idx = host_slot_count++;
    host_slots[idx] = (host_slot){.host_sym = host_sym, .desc = desc};
    uint16_t id = (uint16_t)(C64_THUNK_HOST_BASE + idx);
    pthread_mutex_unlock(&host_lock);
    return id;
}

uint64_t c64_thunk_alloc_dynamic_stub(c64_vm *vm, void *host_sym, const c64_host_sym_desc *desc) {
    if (!vm || !host_sym || !desc)
        return 0;
    uint16_t id = alloc_host_slot(host_sym, desc);
    if (!id)
        return 0;
    unsigned idx = (unsigned)(id - C64_THUNK_HOST_BASE);
    pthread_mutex_lock(&arena_lock);
    if (stub_vm != vm) {
        stub_vm = vm;
        stub_cursor = C64_THUNK_STUB_FIRST;
    }
    if (host_slots[idx].stub_vm == vm && host_slots[idx].stub_pc) {
        uint64_t cached = host_slots[idx].stub_pc;
        pthread_mutex_unlock(&arena_lock);
        return cached;
    }
    if (stub_cursor + 8 > C64_THUNK_STUB_BASE + C64_THUNK_STUB_SIZE) {
        pthread_mutex_unlock(&arena_lock);
        return 0;
    }
    uint64_t pc = stub_cursor;
    stub_cursor += 8;
    host_slots[idx].stub_vm = vm;
    host_slots[idx].stub_pc = pc;
    pthread_mutex_unlock(&arena_lock);
    c64_vm_register_thunk_pc(vm, pc, id, false);
    return pc;
}

c64_status c64_thunk_vm_map_host(c64_vm *vm, void *host_ptr, size_t size, unsigned perm,
                                 uint64_t *guest_va_out, size_t *mapped_size_out) {
#ifdef __linux__
    c64_thread *t = c64_current_thread;
    bool held = t && c64_vm_gate_held;
    if (held) {
        c64_gate_leave_shared(t);
        c64_gate_exclusive(t->process);
    }
    c64_status st = c64_vm_map_host_buffer(vm, host_ptr, size, perm, guest_va_out, mapped_size_out);
    if (held) {
        c64_gate_release(t->process);
        c64_gate_enter_shared(t->process, t);
    }
    return st;
#else
    return c64_vm_map_host_buffer(vm, host_ptr, size, perm, guest_va_out, mapped_size_out);
#endif
}

c64_status c64_thunk_vm_unmap_host(c64_vm *vm, uint64_t guest_va, size_t mapped_size) {
    c64_guest_range r = {{guest_va & ~(uint64_t)(C64_PAGE_SIZE - 1)}, {mapped_size}};
#ifdef __linux__
    c64_thread *t = c64_current_thread;
    bool held = t && c64_vm_gate_held;
    if (held) {
        c64_gate_leave_shared(t);
        c64_gate_exclusive(t->process);
    }
    c64_status st = c64_vm_unmap(vm, r);
    if (held) {
        c64_gate_release(t->process);
        c64_gate_enter_shared(t->process, t);
    }
    return st;
#else
    return c64_vm_unmap(vm, r);
#endif
}

/* --- Reverse-Callback Bridge (Host -> Guest Re-entrant Execution) --- */

static uint64_t c64_thunk_invoke_guest(uint64_t guest_pc, uint64_t a0, uint64_t a1, uint64_t a2,
                                       uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                                       uint64_t a7) {
    c64_engine *e = active_thunk_engine;
#ifdef __linux__
    c64_thread *t = c64_current_thread;
    if (!e && t)
        e = t->engine;
#endif
    if (!e || !guest_pc)
        return 0;
    c64_guest_context saved_ctx = e->context;
    c64_reservation saved_res = e->reservation;
    e->context.x[0] = a0;
    e->context.x[1] = a1;
    e->context.x[2] = a2;
    e->context.x[3] = a3;
    e->context.x[4] = a4;
    e->context.x[5] = a5;
    e->context.x[6] = a6;
    e->context.x[7] = a7;
    e->context.sp = (saved_ctx.sp - 128u) & ~UINT64_C(15);
    e->context.x[30] = C64_THUNK_CB_RET_PC;
    e->context.pc.value = guest_pc;
    for (;;) {
        c64_report_view v = c64_engine_run(e, (c64_budget){0});
        if (e->context.pc.value == C64_THUNK_CB_RET_PC ||
            (v.kind == C64_EXIT_BREAKPOINT && e->context.pc.value == C64_THUNK_CB_RET_PC))
            break;
#ifdef __linux__
        if (v.kind == C64_EXIT_SYSCALL && t && t->process) {
            uint64_t args[6];
            memcpy(args, e->context.x, sizeof(args));
            int64_t rc = c64_syscall(t->process, v.svc_immediate, e->context.x[8], args);
            e->context.x[0] = (uint64_t)rc;
            continue;
        }
#endif
        break;
    }
    uint64_t ret = e->context.x[0];
    e->context = saved_ctx;
    e->reservation = saved_res;
    return ret;
}

static uint64_t cb_dispatch(unsigned idx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    uint64_t pc = cb_slots[idx].guest_pc;
    return c64_thunk_invoke_guest(pc, a0, a1, a2, a3, a4, a5, a6, a7);
}

#define DEF_CB(N)                                                                                  \
    static uint64_t cb_tramp_##N(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,  \
                                 uint64_t a5, uint64_t a6, uint64_t a7) {                          \
        return cb_dispatch(N, a0, a1, a2, a3, a4, a5, a6, a7);                                     \
    }
DEF_CB(0)  DEF_CB(1)  DEF_CB(2)  DEF_CB(3)  DEF_CB(4)  DEF_CB(5)  DEF_CB(6)  DEF_CB(7)
DEF_CB(8)  DEF_CB(9)  DEF_CB(10) DEF_CB(11) DEF_CB(12) DEF_CB(13) DEF_CB(14) DEF_CB(15)
DEF_CB(16) DEF_CB(17) DEF_CB(18) DEF_CB(19) DEF_CB(20) DEF_CB(21) DEF_CB(22) DEF_CB(23)
DEF_CB(24) DEF_CB(25) DEF_CB(26) DEF_CB(27) DEF_CB(28) DEF_CB(29) DEF_CB(30) DEF_CB(31)
DEF_CB(32) DEF_CB(33) DEF_CB(34) DEF_CB(35) DEF_CB(36) DEF_CB(37) DEF_CB(38) DEF_CB(39)
DEF_CB(40) DEF_CB(41) DEF_CB(42) DEF_CB(43) DEF_CB(44) DEF_CB(45) DEF_CB(46) DEF_CB(47)
DEF_CB(48) DEF_CB(49) DEF_CB(50) DEF_CB(51) DEF_CB(52) DEF_CB(53) DEF_CB(54) DEF_CB(55)
DEF_CB(56) DEF_CB(57) DEF_CB(58) DEF_CB(59) DEF_CB(60) DEF_CB(61) DEF_CB(62) DEF_CB(63)
#undef DEF_CB

typedef uint64_t (*cb_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t);

static const cb_fn_t cb_table[CB_SLOT_MAX] = {
    cb_tramp_0,  cb_tramp_1,  cb_tramp_2,  cb_tramp_3,  cb_tramp_4,  cb_tramp_5,  cb_tramp_6,  cb_tramp_7,
    cb_tramp_8,  cb_tramp_9,  cb_tramp_10, cb_tramp_11, cb_tramp_12, cb_tramp_13, cb_tramp_14, cb_tramp_15,
    cb_tramp_16, cb_tramp_17, cb_tramp_18, cb_tramp_19, cb_tramp_20, cb_tramp_21, cb_tramp_22, cb_tramp_23,
    cb_tramp_24, cb_tramp_25, cb_tramp_26, cb_tramp_27, cb_tramp_28, cb_tramp_29, cb_tramp_30, cb_tramp_31,
    cb_tramp_32, cb_tramp_33, cb_tramp_34, cb_tramp_35, cb_tramp_36, cb_tramp_37, cb_tramp_38, cb_tramp_39,
    cb_tramp_40, cb_tramp_41, cb_tramp_42, cb_tramp_43, cb_tramp_44, cb_tramp_45, cb_tramp_46, cb_tramp_47,
    cb_tramp_48, cb_tramp_49, cb_tramp_50, cb_tramp_51, cb_tramp_52, cb_tramp_53, cb_tramp_54, cb_tramp_55,
    cb_tramp_56, cb_tramp_57, cb_tramp_58, cb_tramp_59, cb_tramp_60, cb_tramp_61, cb_tramp_62, cb_tramp_63,
};

void *c64_thunk_callback_alloc(c64_vm *vm, uint64_t guest_pc) {
    if (!guest_pc)
        return nullptr;
    pthread_mutex_lock(&cb_lock);
    for (unsigned i = 0; i < CB_SLOT_MAX; ++i) {
        if (cb_slots[i].in_use && cb_slots[i].vm == vm && cb_slots[i].guest_pc == guest_pc) {
            void *p = nullptr;
            cb_fn_t fn = cb_table[i];
            memcpy(&p, &fn, sizeof(p));
            pthread_mutex_unlock(&cb_lock);
            return p;
        }
    }
    for (unsigned i = 0; i < CB_SLOT_MAX; ++i) {
        if (!cb_slots[i].in_use) {
            cb_slots[i] = (cb_slot){.vm = vm, .guest_pc = guest_pc, .in_use = true};
            void *p = nullptr;
            cb_fn_t fn = cb_table[i];
            memcpy(&p, &fn, sizeof(p));
            pthread_mutex_unlock(&cb_lock);
            return p;
        }
    }
    pthread_mutex_unlock(&cb_lock);
    return nullptr;
}

/* --- Generic Signature-Driven ABI Marshaller --- */

static inline float ctx_f32(const c64_guest_context *c, unsigned r) {
    float v;
    memcpy(&v, &c->v[r], sizeof(v));
    return v;
}
static inline double ctx_f64(const c64_guest_context *c, unsigned r) {
    double v;
    memcpy(&v, &c->v[r], sizeof(v));
    return v;
}
static inline void ctx_set_f32(c64_guest_context *c, float v) {
    memset(&c->v[0], 0, sizeof(c->v[0]));
    memcpy(&c->v[0], &v, sizeof(v));
}
static inline void ctx_set_f64(c64_guest_context *c, double v) {
    memset(&c->v[0], 0, sizeof(c->v[0]));
    memcpy(&c->v[0], &v, sizeof(v));
}

uint64_t c64_thunk_read_arg(c64_native_frame *f, unsigned idx) {
    if (idx < 8)
        return f->ctx->x[idx];
    uint64_t sp = f->ctx->sp + (uint64_t)(idx - 8) * 8u;
    const void *p = c64_thunk_g2h(f, sp, 8, false);
    uint64_t v = 0;
    if (p) {
        memcpy(&v, p, sizeof(v));
        return v;
    }
    if (c64_vm_read(f->vm, sp, &v, sizeof(v), nullptr) == C64_OK)
        return v;
    return 0;
}

static uint64_t read_guest_arg(c64_native_frame *f, unsigned idx) {
    return c64_thunk_read_arg(f, idx);
}

static uint64_t c64_thunk_call_sig(c64_native_frame *f, void *host_sym, const char *sig,
                                   bool require_exact_va) {
    if (!f || !host_sym || !sig)
        return 0;
    if (require_exact_va && f->bias != 0)
        return 0;
    char ret_t = sig[0];
    if (sig[1] != ':')
        return 0;
    uint64_t iargs[16] = {0};
    float fargs[8] = {0};
    double dargs[8] = {0};
    unsigned ni = 0, nf = 0, nd = 0;
    for (const char *s = sig + 2; *s; ++s) {
        if (ni >= 16)
            return 0;
        switch (*s) {
        case 'i':
            iargs[ni] = (uint64_t)(int64_t)(int32_t)read_guest_arg(f, ni);
            ++ni;
            break;
        case 'u':
            iargs[ni] = read_guest_arg(f, ni) & UINT32_MAX;
            ++ni;
            break;
        case 'l':
            iargs[ni] = read_guest_arg(f, ni);
            ++ni;
            break;
        case 'p': {
            uint64_t g = read_guest_arg(f, ni);
            if (!g) {
                iargs[ni++] = 0;
            } else {
                void *h = c64_thunk_g2h(f, g, 0, false);
                if (!h)
                    return 0;
                iargs[ni++] = (uintptr_t)h;
            }
            break;
        }
        case 'w': {
            uint64_t g = read_guest_arg(f, ni);
            if (!g) {
                iargs[ni++] = 0;
            } else {
                void *h = c64_thunk_g2h(f, g, 0, true);
                if (!h)
                    return 0;
                iargs[ni++] = (uintptr_t)h;
            }
            break;
        }
        case 'o': {
            /* GL buffer offset (small int) or client memory pointer. */
            uint64_t g = read_guest_arg(f, ni);
            if (!g || g < 0x10000u) {
                iargs[ni++] = g;
            } else {
                void *h = c64_thunk_g2h(f, g, 0, false);
                iargs[ni++] = h ? (uintptr_t)h : g;
            }
            break;
        }
        case 'c': {
            uint64_t g = read_guest_arg(f, ni);
            void *cb = g ? c64_thunk_callback_alloc(f->vm, g) : nullptr;
            if (g && !cb)
                return 0;
            iargs[ni++] = (uintptr_t)cb;
            break;
        }
        case 'f':
            if (nf + nd >= 8)
                return 0;
            fargs[nf] = ctx_f32(f->ctx, nf + nd);
            ++nf;
            break;
        case 'd':
            if (nf + nd >= 8)
                return 0;
            dargs[nd] = ctx_f64(f->ctx, nf + nd);
            ++nd;
            break;
        default:
            return 0;
        }
    }

    uint64_t res = 0;
    if (!nf && !nd && ret_t != 'f' && ret_t != 'd') {
        typedef uint64_t (*fn16_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t);
        fn16_t fn;
        memcpy(&fn, &host_sym, sizeof(fn));
        res = fn(iargs[0], iargs[1], iargs[2], iargs[3], iargs[4], iargs[5], iargs[6], iargs[7],
                 iargs[8], iargs[9], iargs[10], iargs[11], iargs[12], iargs[13], iargs[14],
                 iargs[15]);
    } else if (nd == 0 && ret_t == 'v') {
        if (ni == 0 && nf == 1) {
            void (*fn)(float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(fargs[0]);
        } else if (ni == 0 && nf == 2) {
            void (*fn)(float, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(fargs[0], fargs[1]);
        } else if (ni == 0 && nf == 4) {
            void (*fn)(float, float, float, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(fargs[0], fargs[1], fargs[2], fargs[3]);
        } else if (ni == 1 && nf == 1) {
            void (*fn)(uint64_t, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(iargs[0], fargs[0]);
        } else if (ni == 1 && nf == 2) {
            void (*fn)(uint64_t, float, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(iargs[0], fargs[0], fargs[1]);
        } else if (ni == 1 && nf == 3) {
            void (*fn)(uint64_t, float, float, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(iargs[0], fargs[0], fargs[1], fargs[2]);
        } else if (ni == 1 && nf == 4) {
            void (*fn)(uint64_t, float, float, float, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(iargs[0], fargs[0], fargs[1], fargs[2], fargs[3]);
        } else if (ni == 2 && nf == 1) {
            void (*fn)(uint64_t, uint64_t, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(iargs[0], iargs[1], fargs[0]);
        } else if (ni == 2 && nf == 2) {
            void (*fn)(uint64_t, uint64_t, float, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(iargs[0], iargs[1], fargs[0], fargs[1]);
        } else if (ni == 3 && nf == 1) {
            void (*fn)(uint64_t, uint64_t, float, uint64_t);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(iargs[0], iargs[1], fargs[0], iargs[2]);
        } else if (ni == 0 && nf == 8) {
            void (*fn)(float, float, float, float, float, float, float, float);
            memcpy(&fn, &host_sym, sizeof(fn));
            fn(fargs[0], fargs[1], fargs[2], fargs[3], fargs[4], fargs[5], fargs[6], fargs[7]);
        } else {
            return 0;
        }
    } else if (nf == 0 && nd == 1 && ni == 0 && ret_t == 'v') {
        void (*fn)(double);
        memcpy(&fn, &host_sym, sizeof(fn));
        fn(dargs[0]);
    } else if (nf == 0 && nd == 2 && ni == 0 && ret_t == 'v') {
        void (*fn)(double, double);
        memcpy(&fn, &host_sym, sizeof(fn));
        fn(dargs[0], dargs[1]);
    } else if (ret_t == 'f' && !nf && !nd) {
        float (*fn)(uint64_t, uint64_t, uint64_t, uint64_t);
        memcpy(&fn, &host_sym, sizeof(fn));
        ctx_set_f32(f->ctx, fn(iargs[0], iargs[1], iargs[2], iargs[3]));
        return 1;
    } else if (ret_t == 'd' && !nf && !nd) {
        double (*fn)(uint64_t, uint64_t, uint64_t, uint64_t);
        memcpy(&fn, &host_sym, sizeof(fn));
        ctx_set_f64(f->ctx, fn(iargs[0], iargs[1], iargs[2], iargs[3]));
        return 1;
    } else {
        return 0;
    }

    if (ret_t == 's') {
        const char *str = nullptr;
        uintptr_t rp = (uintptr_t)res;
        memcpy(&str, &rp, sizeof(str));
        f->ctx->x[0] = str ? c64_thunk_mirror_cstr(f->vm, str) : 0;
    } else if (ret_t == 'p') {
        void *hp = nullptr;
        uintptr_t rp = (uintptr_t)res;
        memcpy(&hp, &rp, sizeof(hp));
        f->ctx->x[0] = c64_thunk_h2g(f, hp);
    } else if (ret_t == 'i') {
        f->ctx->x[0] = (uint64_t)(int64_t)(int32_t)res;
    } else if (ret_t == 'u') {
        f->ctx->x[0] = res & UINT32_MAX;
    } else if (ret_t == 'l') {
        f->ctx->x[0] = res;
    }
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    return 1;
}

/* --- Tier 3: Safe Stateless OpenSSL One-Shot Hash Wrapper --- */

static uint64_t thunk_openssl_hash(c64_native_frame *f, void *host_sym) {
    uint64_t data_g = f->ctx->x[0];
    size_t len = (size_t)f->ctx->x[1];
    uint64_t md_g = f->ctx->x[2];
    /* Fall back to guest libcrypto when md == NULL (avoids exposing host static buffer). */
    if (!md_g)
        return 0;
    const void *data = len ? c64_thunk_g2h(f, data_g, len, false) : nullptr;
    if (len && !data)
        return 0;
    void *md = c64_thunk_g2h(f, md_g, 64, true);
    if (!md)
        return 0;
    void *(*fn)(const void *, size_t, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    void *ret = fn(data, len, md);
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = ret ? md_g : 0;
    return 1;
}

/* OpenSSL AES_KEY layout (unsigned int rd_key[60]; int rounds;) is identical
   across AArch64 and RV64 LP64 (244 bytes). Both key schedule and cipher
   functions resolve from the same host libcrypto DSO. */
enum { C64_AES_KEY_BYTES = 244 };

static uint64_t thunk_aes_set_key(c64_native_frame *f, void *host_sym) {
    uint64_t user_key_g = f->ctx->x[0];
    int bits = (int)f->ctx->x[1];
    uint64_t key_g = f->ctx->x[2];
    if (bits != 128 && bits != 192 && bits != 256)
        return 0;
    const void *user_key = c64_thunk_g2h(f, user_key_g, (size_t)(bits / 8), false);
    void *key = c64_thunk_g2h(f, key_g, C64_AES_KEY_BYTES, true);
    if (!user_key || !key)
        return 0;
    int (*fn)(const void *, int, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn(user_key, bits, key);
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_aes_block(c64_native_frame *f, void *host_sym) {
    const void *in = c64_thunk_g2h(f, f->ctx->x[0], 16, false);
    void *out = c64_thunk_g2h(f, f->ctx->x[1], 16, true);
    const void *key = c64_thunk_g2h(f, f->ctx->x[2], C64_AES_KEY_BYTES, false);
    if (!in || !out || !key)
        return 0;
    void (*fn)(const void *, void *, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(in, out, key);
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    return 1;
}

static uint64_t thunk_aes_cbc(c64_native_frame *f, void *host_sym) {
    size_t len = (size_t)f->ctx->x[2];
    const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
    void *out = len ? c64_thunk_g2h(f, f->ctx->x[1], len, true) : nullptr;
    const void *key = c64_thunk_g2h(f, f->ctx->x[3], C64_AES_KEY_BYTES, false);
    void *ivec = c64_thunk_g2h(f, f->ctx->x[4], 16, true);
    if ((len && (!in || !out)) || !key || !ivec)
        return 0;
    void (*fn)(const void *, void *, size_t, const void *, void *, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(in, out, len, key, ivec, (int)f->ctx->x[5]);
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    return 1;
}

static uint64_t thunk_rand_bytes(c64_native_frame *f, void *host_sym) {
    uint64_t buf_g = f->ctx->x[0];
    int num = (int)f->ctx->x[1];
    if (num < 0)
        return 0;
    void *buf = num ? c64_thunk_g2h(f, buf_g, (size_t)num, true) : nullptr;
    if (num && !buf)
        return 0;
    int (*fn)(unsigned char *, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((unsigned char *)buf, num);
    if (num && f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_lz4_4(c64_native_frame *f, void *host_sym) {
    int src_sz = (int)f->ctx->x[2], dst_cap = (int)f->ctx->x[3];
    if (src_sz < 0 || dst_cap < 0)
        return 0;
    const void *src = src_sz ? c64_thunk_g2h(f, f->ctx->x[0], (size_t)src_sz, false) : nullptr;
    void *dst = dst_cap ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)dst_cap, true) : nullptr;
    if ((src_sz && !src) || (dst_cap && !dst))
        return 0;
    int (*fn)(const char *, char *, int, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((const char *)src, (char *)dst, src_sz, dst_cap);
    if (dst_cap && f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_lz4_5(c64_native_frame *f, void *host_sym) {
    int src_sz = (int)f->ctx->x[2], dst_cap = (int)f->ctx->x[3], arg4 = (int)f->ctx->x[4];
    if (src_sz < 0 || dst_cap < 0)
        return 0;
    const void *src = src_sz ? c64_thunk_g2h(f, f->ctx->x[0], (size_t)src_sz, false) : nullptr;
    void *dst = dst_cap ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)dst_cap, true) : nullptr;
    if ((src_sz && !src) || (dst_cap && !dst))
        return 0;
    int (*fn)(const char *, char *, int, int, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((const char *)src, (char *)dst, src_sz, dst_cap, arg4);
    if (dst_cap && f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_lz4_decompress_partial(c64_native_frame *f, void *host_sym) {
    int src_sz = (int)f->ctx->x[2], target_sz = (int)f->ctx->x[3], dst_cap = (int)f->ctx->x[4];
    if (src_sz < 0 || target_sz < 0 || dst_cap < 0)
        return 0;
    const void *src = src_sz ? c64_thunk_g2h(f, f->ctx->x[0], (size_t)src_sz, false) : nullptr;
    void *dst = dst_cap ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)dst_cap, true) : nullptr;
    if ((src_sz && !src) || (dst_cap && !dst))
        return 0;
    int (*fn)(const char *, char *, int, int, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((const char *)src, (char *)dst, src_sz, target_sz, dst_cap);
    if (dst_cap && f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_brotli_dec(c64_native_frame *f, void *host_sym) {
    size_t enc_sz = (size_t)f->ctx->x[0];
    const void *enc = enc_sz ? c64_thunk_g2h(f, f->ctx->x[1], enc_sz, false) : nullptr;
    size_t *dec_sz_p = c64_thunk_g2h(f, f->ctx->x[2], sizeof(size_t), true);
    if ((enc_sz && !enc) || !dec_sz_p)
        return 0;
    size_t dec_sz = 0;
    memcpy(&dec_sz, dec_sz_p, sizeof(dec_sz));
    void *dec = dec_sz ? c64_thunk_g2h(f, f->ctx->x[3], dec_sz, true) : nullptr;
    if (dec_sz && !dec)
        return 0;
    int (*fn)(size_t, const uint8_t *, size_t *, uint8_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn(enc_sz, (const uint8_t *)enc, &dec_sz, (uint8_t *)dec);
    memcpy(dec_sz_p, &dec_sz, sizeof(dec_sz));
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_brotli_enc(c64_native_frame *f, void *host_sym) {
    int quality = (int)f->ctx->x[0], lgwin = (int)f->ctx->x[1], mode = (int)f->ctx->x[2];
    size_t in_sz = (size_t)f->ctx->x[3];
    const void *in_buf = in_sz ? c64_thunk_g2h(f, f->ctx->x[4], in_sz, false) : nullptr;
    size_t *out_sz_p = c64_thunk_g2h(f, f->ctx->x[5], sizeof(size_t), true);
    if ((in_sz && !in_buf) || !out_sz_p)
        return 0;
    size_t out_sz = 0;
    memcpy(&out_sz, out_sz_p, sizeof(out_sz));
    void *out_buf = out_sz ? c64_thunk_g2h(f, f->ctx->x[6], out_sz, true) : nullptr;
    if (out_sz && !out_buf)
        return 0;
    int (*fn)(int, int, int, size_t, const uint8_t *, size_t *, uint8_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn(quality, lgwin, mode, in_sz, (const uint8_t *)in_buf, &out_sz, (uint8_t *)out_buf);
    memcpy(out_sz_p, &out_sz, sizeof(out_sz));
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_lzma_crc32(c64_native_frame *f, void *host_sym) {
    size_t sz = (size_t)f->ctx->x[1];
    const void *buf = sz ? c64_thunk_g2h(f, f->ctx->x[0], sz, false) : nullptr;
    if (sz && !buf)
        return 0;
    uint32_t (*fn)(const uint8_t *, size_t, uint32_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = (uint64_t)fn((const uint8_t *)buf, sz, (uint32_t)f->ctx->x[2]);
    return 1;
}

static uint64_t thunk_lzma_crc64(c64_native_frame *f, void *host_sym) {
    size_t sz = (size_t)f->ctx->x[1];
    const void *buf = sz ? c64_thunk_g2h(f, f->ctx->x[0], sz, false) : nullptr;
    if (sz && !buf)
        return 0;
    uint64_t (*fn)(const uint8_t *, size_t, uint64_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = fn((const uint8_t *)buf, sz, f->ctx->x[2]);
    return 1;
}

static uint64_t thunk_lzma_easy_buf_enc(c64_native_frame *f, void *host_sym) {
    if (f->ctx->x[2]) /* custom allocator -> defer to guest */
        return 0;
    size_t in_sz = (size_t)f->ctx->x[4], out_sz = (size_t)f->ctx->x[7];
    const void *in_buf = in_sz ? c64_thunk_g2h(f, f->ctx->x[3], in_sz, false) : nullptr;
    void *out_buf = out_sz ? c64_thunk_g2h(f, f->ctx->x[5], out_sz, true) : nullptr;
    size_t *out_pos_p = c64_thunk_g2h(f, f->ctx->x[6], sizeof(size_t), true);
    if ((in_sz && !in_buf) || (out_sz && !out_buf) || !out_pos_p)
        return 0;
    size_t out_pos = 0;
    memcpy(&out_pos, out_pos_p, sizeof(out_pos));
    int (*fn)(uint32_t, int, const void *, const uint8_t *, size_t, uint8_t *, size_t *, size_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((uint32_t)f->ctx->x[0], (int)f->ctx->x[1], nullptr, (const uint8_t *)in_buf, in_sz,
                (uint8_t *)out_buf, &out_pos, out_sz);
    memcpy(out_pos_p, &out_pos, sizeof(out_pos));
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_bz2_comp(c64_native_frame *f, void *host_sym) {
    unsigned *dest_len_p = c64_thunk_g2h(f, f->ctx->x[1], sizeof(unsigned), true);
    unsigned src_len = (unsigned)f->ctx->x[3];
    if (!dest_len_p)
        return 0;
    unsigned dest_len = 0;
    memcpy(&dest_len, dest_len_p, sizeof(dest_len));
    void *dest = dest_len ? c64_thunk_g2h(f, f->ctx->x[0], dest_len, true) : nullptr;
    const void *src = src_len ? c64_thunk_g2h(f, f->ctx->x[2], src_len, false) : nullptr;
    if ((dest_len && !dest) || (src_len && !src))
        return 0;
    int (*fn)(char *, unsigned *, char *, unsigned, int, int, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((char *)dest, &dest_len, (char *)(uintptr_t)src, src_len, (int)f->ctx->x[4],
                (int)f->ctx->x[5], (int)f->ctx->x[6]);
    memcpy(dest_len_p, &dest_len, sizeof(dest_len));
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_bz2_decomp(c64_native_frame *f, void *host_sym) {
    unsigned *dest_len_p = c64_thunk_g2h(f, f->ctx->x[1], sizeof(unsigned), true);
    unsigned src_len = (unsigned)f->ctx->x[3];
    if (!dest_len_p)
        return 0;
    unsigned dest_len = 0;
    memcpy(&dest_len, dest_len_p, sizeof(dest_len));
    void *dest = dest_len ? c64_thunk_g2h(f, f->ctx->x[0], dest_len, true) : nullptr;
    const void *src = src_len ? c64_thunk_g2h(f, f->ctx->x[2], src_len, false) : nullptr;
    if ((dest_len && !dest) || (src_len && !src))
        return 0;
    int (*fn)(char *, unsigned *, char *, unsigned, int, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((char *)dest, &dest_len, (char *)(uintptr_t)src, src_len, (int)f->ctx->x[4],
                (int)f->ctx->x[5]);
    memcpy(dest_len_p, &dest_len, sizeof(dest_len));
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_webp_info(c64_native_frame *f, void *host_sym) {
    size_t sz = (size_t)f->ctx->x[1];
    const void *data = sz ? c64_thunk_g2h(f, f->ctx->x[0], sz, false) : nullptr;
    int *wp = f->ctx->x[2] ? c64_thunk_g2h(f, f->ctx->x[2], sizeof(int), true) : nullptr;
    int *hp = f->ctx->x[3] ? c64_thunk_g2h(f, f->ctx->x[3], sizeof(int), true) : nullptr;
    if ((sz && !data) || (f->ctx->x[2] && !wp) || (f->ctx->x[3] && !hp))
        return 0;
    int w = 0, h = 0;
    int (*fn)(const uint8_t *, size_t, int *, int *);
    memcpy(&fn, &host_sym, sizeof(fn));
    int rc = fn((const uint8_t *)data, sz, wp ? &w : nullptr, hp ? &h : nullptr);
    if (rc) {
        if (wp)
            memcpy(wp, &w, sizeof(w));
        if (hp)
            memcpy(hp, &h, sizeof(h));
        if ((wp || hp) && f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
    }
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_webp_decode_into(c64_native_frame *f, void *host_sym) {
    size_t data_sz = (size_t)f->ctx->x[1], out_sz = (size_t)f->ctx->x[3];
    uint64_t out_g = f->ctx->x[2];
    const void *data = data_sz ? c64_thunk_g2h(f, f->ctx->x[0], data_sz, false) : nullptr;
    void *out = out_sz ? c64_thunk_g2h(f, out_g, out_sz, true) : nullptr;
    if ((data_sz && !data) || (out_sz && !out))
        return 0;
    uint8_t *(*fn)(const uint8_t *, size_t, uint8_t *, size_t, int);
    memcpy(&fn, &host_sym, sizeof(fn));
    uint8_t *ret = fn((const uint8_t *)data, data_sz, (uint8_t *)out, out_sz, (int)f->ctx->x[4]);
    if (ret && f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = ret ? out_g : 0;
    return 1;
}

static uint64_t thunk_xxh32(c64_native_frame *f, void *host_sym) {
    size_t len = (size_t)f->ctx->x[1];
    const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
    if (len && !in)
        return 0;
    uint32_t (*fn)(const void *, size_t, uint32_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = (uint64_t)fn(in, len, (uint32_t)f->ctx->x[2]);
    return 1;
}

static uint64_t thunk_xxh64(c64_native_frame *f, void *host_sym) {
    size_t len = (size_t)f->ctx->x[1];
    const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
    if (len && !in)
        return 0;
    uint64_t (*fn)(const void *, size_t, uint64_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = fn(in, len, f->ctx->x[2]);
    return 1;
}

static uint64_t thunk_xxh3_64(c64_native_frame *f, void *host_sym) {
    size_t len = (size_t)f->ctx->x[1];
    const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
    if (len && !in)
        return 0;
    uint64_t (*fn)(const void *, size_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = fn(in, len);
    return 1;
}

/* --- Tier 3 Library Descriptor Tables --- */

static const char *const libz_names[] = {"libz.so.1", "libz.so", nullptr};
static const c64_host_sym_desc libz_syms[] = {
    {"zlibVersion", "s:", nullptr, false},
    {"crc32", "l:lpu", nullptr, false},
    {"crc32_z", "l:lpl", nullptr, false},
    {"adler32", "l:lpu", nullptr, false},
    {"adler32_z", "l:lpl", nullptr, false},
    {"crc32_combine", "l:lll", nullptr, false},
    {"adler32_combine", "l:lll", nullptr, false},
    {"compressBound", "l:l", nullptr, false},
    {"compress", "i:wwpl", nullptr, false},
    {"compress2", "i:wwpli", nullptr, false},
    {"uncompress", "i:wwpl", nullptr, false},
    {"uncompress2", "i:wwpw", nullptr, false},
};

static const char *const libzstd_names[] = {"libzstd.so.1", "libzstd.so", nullptr};
static const c64_host_sym_desc libzstd_syms[] = {
    {"ZSTD_versionNumber", "u:", nullptr, false},
    {"ZSTD_versionString", "s:", nullptr, false},
    {"ZSTD_isError", "u:l", nullptr, false},
    {"ZSTD_getErrorName", "s:l", nullptr, false},
    {"ZSTD_compressBound", "l:l", nullptr, false},
    {"ZSTD_getFrameContentSize", "l:pl", nullptr, false},
    {"ZSTD_getDecompressedSize", "l:pl", nullptr, false},
    {"ZSTD_findFrameCompressedSize", "l:pl", nullptr, false},
    {"ZSTD_minCLevel", "i:", nullptr, false},
    {"ZSTD_maxCLevel", "i:", nullptr, false},
    {"ZSTD_defaultCLevel", "i:", nullptr, false},
    {"ZSTD_compress", "l:wlpli", nullptr, false},
    {"ZSTD_decompress", "l:wlpl", nullptr, false},
};

static const char *const libcrypto_names[] = {"libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so", nullptr};
static const c64_host_sym_desc libcrypto_syms[] = {
    {"SHA1", nullptr, thunk_openssl_hash, false},
    {"SHA224", nullptr, thunk_openssl_hash, false},
    {"SHA256", nullptr, thunk_openssl_hash, false},
    {"SHA384", nullptr, thunk_openssl_hash, false},
    {"SHA512", nullptr, thunk_openssl_hash, false},
    {"MD5", nullptr, thunk_openssl_hash, false},
    {"CRYPTO_memcmp", "i:ppl", nullptr, false},
    {"RAND_bytes", nullptr, thunk_rand_bytes, false},
    {"RAND_priv_bytes", nullptr, thunk_rand_bytes, false},
    {"AES_set_encrypt_key", nullptr, thunk_aes_set_key, false},
    {"AES_set_decrypt_key", nullptr, thunk_aes_set_key, false},
    {"AES_encrypt", nullptr, thunk_aes_block, false},
    {"AES_decrypt", nullptr, thunk_aes_block, false},
    {"AES_cbc_encrypt", nullptr, thunk_aes_cbc, false},
};

static const char *const libpixman_names[] = {"libpixman-1.so.0", "libpixman-1.so", nullptr};
static const c64_host_sym_desc libpixman_syms[] = {
    {"pixman_blt", "i:pwiiiiiiiiii", nullptr, false},
    {"pixman_fill", "i:wiiiiiiu", nullptr, false},
};

static const char *const libpng_names[] = {"libpng16.so.16", "libpng.so", nullptr};
static const c64_host_sym_desc libpng_syms[] = {
    {"png_access_version_number", "u:", nullptr, false},
    {"png_sig_cmp", "i:pll", nullptr, false},
    {"png_get_header_ver", "s:l", nullptr, false},
    {"png_image_begin_read_from_memory", "i:wpl", nullptr, true},
    {"png_image_finish_read", "i:wpiwiw", nullptr, true},
    {"png_image_free", "v:w", nullptr, true},
};

static const char *const libturbojpeg_names[] = {"libturbojpeg.so.0", "libturbojpeg.so", nullptr};
static const c64_host_sym_desc libturbojpeg_syms[] = {
    {"tjInitDecompress", "l:", nullptr, false},
    {"tjInitCompress", "l:", nullptr, false},
    {"tjDestroy", "i:l", nullptr, false},
    {"tjGetErrorStr", "s:", nullptr, false},
    {"tjDecompressHeader3", "i:lplwwww", nullptr, false},
    {"tjDecompress2", "i:lplwiiiii", nullptr, false},
    {"tjCompress2", "i:lpiiiiwwiii", nullptr, false},
};

static const char *const liblz4_names[] = {"liblz4.so.1", "liblz4.so", nullptr};
static const c64_host_sym_desc liblz4_syms[] = {
    {"LZ4_versionNumber", "i:", nullptr, false},
    {"LZ4_versionString", "s:", nullptr, false},
    {"LZ4_compressBound", "i:i", nullptr, false},
    {"LZ4_compress_default", nullptr, thunk_lz4_4, false},
    {"LZ4_compress_fast", nullptr, thunk_lz4_5, false},
    {"LZ4_decompress_safe", nullptr, thunk_lz4_4, false},
    {"LZ4_decompress_safe_partial", nullptr, thunk_lz4_decompress_partial, false},
    {"LZ4_compress_HC", nullptr, thunk_lz4_5, false},
};

static const char *const libbrotlidec_names[] = {"libbrotlidec.so.1", "libbrotlidec.so", nullptr};
static const c64_host_sym_desc libbrotlidec_syms[] = {
    {"BrotliDecoderVersion", "u:", nullptr, false},
    {"BrotliDecoderDecompress", nullptr, thunk_brotli_dec, false},
};

static const char *const libbrotlienc_names[] = {"libbrotlienc.so.1", "libbrotlienc.so", nullptr};
static const c64_host_sym_desc libbrotlienc_syms[] = {
    {"BrotliEncoderVersion", "u:", nullptr, false},
    {"BrotliEncoderMaxCompressedSize", "l:l", nullptr, false},
    {"BrotliEncoderCompress", nullptr, thunk_brotli_enc, false},
};

static const char *const liblzma_names[] = {"liblzma.so.5", "liblzma.so", nullptr};
static const c64_host_sym_desc liblzma_syms[] = {
    {"lzma_version_number", "u:", nullptr, false},
    {"lzma_version_string", "s:", nullptr, false},
    {"lzma_crc32", nullptr, thunk_lzma_crc32, false},
    {"lzma_crc64", nullptr, thunk_lzma_crc64, false},
    {"lzma_stream_buffer_bound", "l:l", nullptr, false},
    {"lzma_easy_buffer_encode", nullptr, thunk_lzma_easy_buf_enc, false},
};

static const char *const libbz2_names[] = {"libbz2.so.1.0", "libbz2.so.1", "libbz2.so", nullptr};
static const c64_host_sym_desc libbz2_syms[] = {
    {"BZ2_bzlibVersion", "s:", nullptr, false},
    {"BZ2_bzBuffToBuffCompress", nullptr, thunk_bz2_comp, false},
    {"BZ2_bzBuffToBuffDecompress", nullptr, thunk_bz2_decomp, false},
};

static const char *const libwebp_names[] = {"libwebp.so.7", "libwebp.so.6", "libwebp.so", nullptr};
static const c64_host_sym_desc libwebp_syms[] = {
    {"WebPGetDecoderVersion", "i:", nullptr, false},
    {"WebPGetInfo", nullptr, thunk_webp_info, false},
    {"WebPDecodeRGBAInto", nullptr, thunk_webp_decode_into, false},
    {"WebPDecodeARGBInto", nullptr, thunk_webp_decode_into, false},
    {"WebPDecodeBGRAInto", nullptr, thunk_webp_decode_into, false},
    {"WebPDecodeRGBInto", nullptr, thunk_webp_decode_into, false},
    {"WebPDecodeBGRInto", nullptr, thunk_webp_decode_into, false},
};

static const char *const libxxhash_names[] = {"libxxhash.so.0", "libxxhash.so", nullptr};
static const c64_host_sym_desc libxxhash_syms[] = {
    {"XXH_versionNumber", "u:", nullptr, false},
    {"XXH32", nullptr, thunk_xxh32, false},
    {"XXH64", nullptr, thunk_xxh64, false},
    {"XXH3_64bits", nullptr, thunk_xxh3_64, false},
    {"XXH3_64bits_withSeed", nullptr, thunk_xxh64, false},
};

static const c64_host_lib_desc cpu_libs[] = {
    {"libz.so", libz_names, libz_syms, sizeof(libz_syms) / sizeof(*libz_syms)},
    {"libzstd.so", libzstd_names, libzstd_syms, sizeof(libzstd_syms) / sizeof(*libzstd_syms)},
    {"libcrypto.so", libcrypto_names, libcrypto_syms, sizeof(libcrypto_syms) / sizeof(*libcrypto_syms)},
    {"libpixman-1.so", libpixman_names, libpixman_syms, sizeof(libpixman_syms) / sizeof(*libpixman_syms)},
    {"libpng16.so", libpng_names, libpng_syms, sizeof(libpng_syms) / sizeof(*libpng_syms)},
    {"libturbojpeg.so", libturbojpeg_names, libturbojpeg_syms,
     sizeof(libturbojpeg_syms) / sizeof(*libturbojpeg_syms)},
    {"liblz4.so", liblz4_names, liblz4_syms, sizeof(liblz4_syms) / sizeof(*liblz4_syms)},
    {"libbrotlidec.so", libbrotlidec_names, libbrotlidec_syms,
     sizeof(libbrotlidec_syms) / sizeof(*libbrotlidec_syms)},
    {"libbrotlienc.so", libbrotlienc_names, libbrotlienc_syms,
     sizeof(libbrotlienc_syms) / sizeof(*libbrotlienc_syms)},
    {"liblzma.so", liblzma_names, liblzma_syms, sizeof(liblzma_syms) / sizeof(*liblzma_syms)},
    {"libbz2.so", libbz2_names, libbz2_syms, sizeof(libbz2_syms) / sizeof(*libbz2_syms)},
    {"libwebp.so", libwebp_names, libwebp_syms, sizeof(libwebp_syms) / sizeof(*libwebp_syms)},
    {"libxxhash.so", libxxhash_names, libxxhash_syms,
     sizeof(libxxhash_syms) / sizeof(*libxxhash_syms)},
};

typedef struct {
    const c64_host_lib_desc *desc;
    void *handle;
    bool tried;
} lib_handle_cache;

static lib_handle_cache lib_handles[32];
static unsigned lib_handle_count;

static bool host_vulkan_has_icd(void *handle) {
    if (!getenv("VK_ICD_FILENAMES") && !getenv("VK_DRIVER_FILES"))
        return true;
    void *sym = dlsym(handle, "vkEnumerateInstanceExtensionProperties");
    if (!sym)
        return false;
    int32_t (*fn)(const char *, uint32_t *, void *);
    memcpy(&fn, &sym, sizeof(fn));
    uint32_t count = 0;
    if (fn(nullptr, &count, nullptr) != 0 || !count || count > 512)
        return false;
    struct {
        char name[256];
        uint32_t spec;
    } *exts = calloc(count, 260);
    if (!exts)
        return false;
    bool ok = false;
    if (fn(nullptr, &count, exts) == 0) {
        for (uint32_t i = 0; i < count; ++i) {
            if (!strcmp(exts[i].name, "VK_KHR_surface")) {
                ok = true;
                break;
            }
        }
    }
    free(exts);
    return ok;
}

static void *open_host_lib(const c64_host_lib_desc *desc) {
    pthread_mutex_lock(&host_lock);
    for (unsigned i = 0; i < lib_handle_count; ++i) {
        if (lib_handles[i].desc == desc) {
            void *h = lib_handles[i].handle;
            pthread_mutex_unlock(&host_lock);
            return h;
        }
    }
    void *h = nullptr;
    for (size_t i = 0; desc->host_names[i] && !h; ++i)
        h = dlopen(desc->host_names[i], RTLD_LAZY | RTLD_LOCAL);
    if (h && !strncmp(desc->soname_prefix, "libvulkan.so", 12) && !host_vulkan_has_icd(h)) {
        dlclose(h);
        h = nullptr;
    }
    if (lib_handle_count < sizeof(lib_handles) / sizeof(*lib_handles))
        lib_handles[lib_handle_count++] = (lib_handle_cache){desc, h, true};
    pthread_mutex_unlock(&host_lock);
    return h;
}

static const c64_host_lib_desc *match_lib_desc(const char *soname) {
    for (size_t i = 0; i < sizeof(cpu_libs) / sizeof(*cpu_libs); ++i)
        if (!strncmp(soname, cpu_libs[i].soname_prefix, strlen(cpu_libs[i].soname_prefix)))
            return &cpu_libs[i];
    if (!graphics_thunks_enabled())
        return nullptr;
    size_t gcount = 0;
    const c64_host_lib_desc *glibs = c64_graphics_lib_descs(&gcount);
    for (size_t i = 0; i < gcount; ++i)
        if (!strncmp(soname, glibs[i].soname_prefix, strlen(glibs[i].soname_prefix)))
            return &glibs[i];
    return nullptr;
}

bool c64_host_thunk_matches_soname(const char *soname) {
    return soname && *soname && match_lib_desc(soname) != nullptr;
}

static uint16_t rd16_ht(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32_ht(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64_ht(const uint8_t *p) {
    return (uint64_t)rd32_ht(p) | ((uint64_t)rd32_ht(p + 4) << 32);
}

bool c64_host_thunk_register_elf(c64_vm *vm, const char *soname, uint64_t load_bias,
                                 uint64_t map_addr, uint64_t map_size, const uint8_t *symbuf,
                                 uint64_t sym_sz, uint64_t sym_ent, const char *strbuf,
                                 uint64_t str_sz) {
    if (!host_thunks_enabled(vm) || !soname || !*soname)
        return false;
    const c64_host_lib_desc *lib = match_lib_desc(soname);
    if (!lib)
        return false;
    void *handle = open_host_lib(lib);
    if (!handle)
        return false;
    if (!ensure_thunk_regions(vm))
        return false;
    bool any = false;
    for (uint64_t off = 0; off + sym_ent <= sym_sz; off += sym_ent) {
        const uint8_t *s = symbuf + off;
        uint32_t st_name = rd32_ht(s);
        uint8_t st_info = s[4];
        uint16_t st_shndx = rd16_ht(s + 6);
        uint64_t st_value = rd64_ht(s + 8);
        unsigned type = st_info & 15u;
        if (!st_shndx || !st_value || st_name >= str_sz || (type != 2u && type != 10u))
            continue;
        uint64_t pc = load_bias + st_value;
        if (pc < map_addr || pc >= map_addr + map_size)
            continue;
        const char *name = strbuf + st_name;
        for (size_t i = 0; i < lib->sym_count; ++i) {
            if (!strcmp(lib->syms[i].name, name)) {
                void *hsym = dlsym(handle, name);
                if (!hsym)
                    break;
                uint16_t id = alloc_host_slot(hsym, &lib->syms[i]);
                if (id) {
                    c64_vm_register_thunk_pc(vm, pc, id, type == 10u);
                    any = true;
                }
                break;
            }
        }
    }
    return any;
}

uint64_t c64_host_thunk_dispatch(c64_native_frame *f, uint16_t kind) {
    if (!f || kind < C64_THUNK_HOST_BASE)
        return 0;
    unsigned idx = (unsigned)(kind - C64_THUNK_HOST_BASE);
    if (idx >= host_slot_count)
        return 0;
    host_slot slot = host_slots[idx];
    if (!slot.host_sym || !slot.desc)
        return 0;
    c64_engine *prev_eng = active_thunk_engine;
    active_thunk_engine = (c64_engine *)(void *)((char *)f->ctx - offsetof(c64_engine, context));
    uint64_t ok;
    if (slot.desc->custom)
        ok = slot.desc->custom(f, slot.host_sym);
    else
        ok = c64_thunk_call_sig(f, slot.host_sym, slot.desc->sig, slot.desc->require_exact_va);
    active_thunk_engine = prev_eng;
    return ok;
}
