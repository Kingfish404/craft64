#define _GNU_SOURCE
#include "bridge/thunk/host_thunk.h"
#include "bridge/thunk/thunk_cpu_internal.h"
#include "bridge/thunk/thunk_media.h"
#include "core/base/endian.h"
#include "runtime/state/session.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

enum {
	HOST_SLOT_MAX = 8192,
	CB_SLOT_MAX = 64,
	STR_CACHE_MAX = 512
};
static_assert(C64_THUNK_HOST_BASE + HOST_SLOT_MAX <= C64_THUNK_HOST_LEAF);

enum {
	SIG_RET_INVALID = 0,
	SIG_RET_V,
	SIG_RET_I,
	SIG_RET_U,
	SIG_RET_L,
	SIG_RET_P,
	SIG_RET_S,
	SIG_RET_F,
	SIG_RET_D
};

enum {
	SIG_ARG_I = 1,
	SIG_ARG_U,
	SIG_ARG_B,
	SIG_ARG_L,
	SIG_ARG_P,
	SIG_ARG_W,
	SIG_ARG_O,
	SIG_ARG_C,
	SIG_ARG_F,
	SIG_ARG_D
};

typedef struct {
	uint8_t ret_kind;
	uint8_t nargs;
	uint8_t ni, nf, nd;
	bool valid;
	bool pure_int_fast;
	uint8_t arg_kinds[16];
} sig_plan;

typedef struct {
	void *host_sym;
	const c64_host_sym_desc *desc;
	sig_plan plan;
	uint8_t gl_gate; /* 0=always, 1=skip when guest GLX active, 2=only when host EGL active */
} host_slot;

typedef struct {
	uint64_t vm_id;
	uint64_t guest_pc;
	bool in_use;
} cb_slot;

typedef struct {
	const char *host_ptr;
	uint64_t guest_addr;
} str_cache_entry;

typedef struct {
	unsigned slot_idx;
	uint64_t stub_pc;
} stub_cache_entry;

typedef struct vm_arena_state {
	uint64_t vm_id;
	uint64_t arena_cursor;
	uint64_t stub_cursor;
	str_cache_entry *str_cache;
	unsigned str_cache_count;
	unsigned str_cache_cap;
	stub_cache_entry *stub_cache;
	unsigned stub_cache_count;
	unsigned stub_cache_cap;
	struct vm_arena_state *next;
} vm_arena_state;

static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;
static host_slot host_slots[HOST_SLOT_MAX];
static unsigned host_slot_count;
static thread_local int tls_gl_domain;

void c64_thunk_set_tls_gl_domain(int domain) {
	tls_gl_domain = domain;
}

int c64_thunk_get_tls_gl_domain(void) {
	return tls_gl_domain;
}

static pthread_mutex_t cb_lock = PTHREAD_MUTEX_INITIALIZER;
static cb_slot cb_slots[CB_SLOT_MAX];

static pthread_mutex_t arena_lock = PTHREAD_MUTEX_INITIALIZER;
static vm_arena_state *vm_arenas;

static vm_arena_state *vm_arena_get_locked(uint64_t vm_id, bool create) {
	for (vm_arena_state *st = vm_arenas; st; st = st->next) {
		if (st->vm_id == vm_id)
			return st;
	}
	if (!create)
		return nullptr;
	vm_arena_state *st = calloc(1, sizeof(*st));
	if (!st)
		return nullptr;
	st->vm_id = vm_id;
	st->stub_cursor = C64_THUNK_STUB_FIRST;
	st->next = vm_arenas;
	vm_arenas = st;
	return st;
}

static thread_local c64_engine *active_thunk_engine;

enum { C64_HOST_PROVIDER_MAX = 8 };
typedef struct {
	c64_host_lib_provider_fn fn;
	bool (*enabled)(void);
	void (*cleanup)(c64_vm *);
} host_lib_provider;

static pthread_mutex_t provider_lock = PTHREAD_MUTEX_INITIALIZER;
static host_lib_provider extra_providers[C64_HOST_PROVIDER_MAX];
static unsigned extra_provider_count;
static const c64_thunk_os_hooks *thunk_os_hooks;

void c64_host_thunk_register_custom_provider(c64_host_lib_provider_fn provider,
											bool (*enabled)(void), void (*cleanup)(c64_vm *)) {
	if (!provider)
		return;
	pthread_mutex_lock(&provider_lock);
	for (unsigned i = 0; i < extra_provider_count; ++i) {
		if (extra_providers[i].fn == provider) {
			pthread_mutex_unlock(&provider_lock);
			return;
		}
	}
	if (extra_provider_count < C64_HOST_PROVIDER_MAX) {
		extra_providers[extra_provider_count] = (host_lib_provider){provider, enabled, cleanup};
		__atomic_store_n(&extra_provider_count, extra_provider_count + 1u, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&provider_lock);
}

void c64_host_thunk_set_os_hooks(const c64_thunk_os_hooks *hooks) {
	__atomic_store_n(&thunk_os_hooks, hooks, __ATOMIC_RELEASE);
}

int c64_thunk_dup_guest_fd(int guest_fd) {
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	if (os && os->dup_guest_fd)
		return os->dup_guest_fd(guest_fd);
	errno = EBADF;
	return -1;
}

int c64_thunk_install_host_fd(int host_fd) {
	return c64_thunk_install_host_fd_flags(host_fd, true);
}

int c64_thunk_install_host_fd_flags(int host_fd, bool cloexec) {
	if (host_fd < 0)
		return -1;
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	if (os && os->install_host_fd_flags)
		return os->install_host_fd_flags(host_fd, cloexec);
	if (os && os->install_host_fd)
		return os->install_host_fd(host_fd);
	close(host_fd);
	errno = ENOSYS;
	return -1;
}

int c64_thunk_close_guest_fd(int guest_fd) {
	if (guest_fd < 0) {
		errno = EBADF;
		return -1;
	}
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	if (os && os->close_guest_fd)
		return os->close_guest_fd(guest_fd);
	errno = ENOSYS;
	return -1;
}

int c64_thunk_v4l2_open(uint64_t path, unsigned flags, int (*invoke)(const char *, int, ...)) {
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	if (os && os->v4l2_open)
		return os->v4l2_open(path, flags, invoke);
	errno = ENOSYS;
	return -1;
}

int64_t c64_thunk_v4l2_ioctl(int fd, unsigned long op, uint64_t arg, int (*invoke)(int, unsigned long, ...)) {
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	return os && os->v4l2_ioctl ? os->v4l2_ioctl(fd, op, arg, invoke) : -ENOSYS;
}

static bool host_thunks_enabled(const c64_vm *vm) {
	if (!vm || !vm->wall_clock)
		return false;
	const char *env = getenv("CRAFT64_HOST_THUNKS");
	if (env && (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "false")))
		return false;
	return true;
}

bool c64_thunk_env_bool(const char *name, bool *out) {
	const char *env = getenv(name);
	if (!env || !env[0])
		return false;
	if (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "false")) {
		*out = false;
		return true;
	}
	if (!strcmp(env, "1") || !strcmp(env, "on") || !strcmp(env, "true")) {
		*out = true;
		return true;
	}
	return false;
}

bool c64_graphics_thunks_enabled(void) {
	bool explicit_val = false;
	if (c64_thunk_env_bool("CRAFT64_GRAPHICS_THUNKS", &explicit_val))
		return explicit_val;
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

bool c64_video_thunks_enabled(void) {
	bool explicit_val = false;
	if (c64_thunk_env_bool("CRAFT64_VIDEO_THUNKS", &explicit_val))
		return explicit_val;
	return c64_graphics_thunks_enabled();
}

void c64_host_thunk_register_provider(c64_host_lib_provider_fn provider, bool graphics_gated) {
	c64_host_thunk_register_custom_provider(provider,
											graphics_gated ? c64_graphics_thunks_enabled : nullptr,
											nullptr);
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
	uint64_t ap = c64_vm_aperture(vm);
	if (perm && guest_addr < ap && check <= ap - guest_addr) {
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
		if (p->number != first_num + i || p->may_bus)
			return nullptr;
		if (write) {
			if ((p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE ||
				c64_page_aliased(p) || !c64_page_materialize(vm, p))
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
	if (p >= f->bias && p - f->bias < c64_vm_aperture(f->vm))
		return (uint64_t)(p - f->bias);
	return (uint64_t)p;
}

uint64_t c64_thunk_mirror_cstr(c64_vm *vm, const char *host_str) {
	if (!vm || !host_str)
		return 0;
	size_t len = strlen(host_str) + 1;
	if (len > C64_THUNK_ARENA_SIZE / 4)
		return 0;
	pthread_mutex_lock(&arena_lock);
	vm_arena_state *st = vm_arena_get_locked(vm->id, true);
	if (!st) {
		pthread_mutex_unlock(&arena_lock);
		return 0;
	}
	for (unsigned i = 0; i < st->str_cache_count; ++i) {
		if (st->str_cache[i].host_ptr == host_str) {
			uint64_t cached = st->str_cache[i].guest_addr;
			pthread_mutex_unlock(&arena_lock);
			return cached;
		}
	}
	if (st->arena_cursor + len > C64_THUNK_ARENA_SIZE) {
		st->arena_cursor = 0;
		st->str_cache_count = 0;
	}
	uint64_t gaddr = C64_THUNK_ARENA_BASE + st->arena_cursor;
	bool copied = false;
	if (vm->direct.permissions && gaddr < c64_vm_aperture(vm) &&
		(vm->direct.permissions[gaddr >> 12] & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) ==
			(C64_PERM_READ | C64_PERM_WRITE)) {
		memcpy((void *)(vm->direct.bias + gaddr), host_str, len);
		copied = true;
	} else if (c64_vm_write(vm, gaddr, host_str, len, nullptr) == C64_OK) {
		copied = true;
	}
	if (copied) {
		st->arena_cursor = (st->arena_cursor + len + 7u) & ~UINT64_C(7);
		if (st->str_cache_count < STR_CACHE_MAX) {
			if (st->str_cache_count == st->str_cache_cap) {
				unsigned ncap = st->str_cache_cap ? st->str_cache_cap * 2u : 32u;
				if (ncap > STR_CACHE_MAX)
					ncap = STR_CACHE_MAX;
				str_cache_entry *grown = realloc(st->str_cache, ncap * sizeof(*grown));
				if (grown) {
					st->str_cache = grown;
					st->str_cache_cap = ncap;
				}
			}
			if (st->str_cache_count < st->str_cache_cap)
				st->str_cache[st->str_cache_count++] = (str_cache_entry){host_str, gaddr};
		}
	} else {
		gaddr = 0;
	}
	pthread_mutex_unlock(&arena_lock);
	return gaddr;
}

static bool desc_is_leaf_host(const c64_host_sym_desc *desc, bool from_cpu_lib) {
	if (!desc || (desc->flags & C64_HOST_FULL) || (desc->sig && strchr(desc->sig, 'c')))
		return false;
	if (from_cpu_lib)
		return true;
	return !desc->custom && desc->sig && desc->sig[0] != 's';
}

static sig_plan compile_sig_plan(const char *sig) {
	sig_plan p = {0};
	if (!sig || sig[1] != ':')
		return p;
	switch (sig[0]) {
	case 'v': p.ret_kind = SIG_RET_V; break;
	case 'i': p.ret_kind = SIG_RET_I; break;
	case 'u': p.ret_kind = SIG_RET_U; break;
	case 'l': p.ret_kind = SIG_RET_L; break;
	case 'p': p.ret_kind = SIG_RET_P; break;
	case 's': p.ret_kind = SIG_RET_S; break;
	case 'f': p.ret_kind = SIG_RET_F; break;
	case 'd': p.ret_kind = SIG_RET_D; break;
	default: return p;
	}
	bool pure_int = p.ret_kind != SIG_RET_F && p.ret_kind != SIG_RET_D;
	for (const char *s = sig + 2; *s; ++s) {
		if (p.nargs >= 16)
			return (sig_plan){0};
		uint8_t k = 0;
		switch (*s) {
		case 'i': k = SIG_ARG_I; ++p.ni; break;
		case 'u': k = SIG_ARG_U; ++p.ni; break;
		case 'b': k = SIG_ARG_B; ++p.ni; break;
		case 'l': k = SIG_ARG_L; ++p.ni; break;
		case 'p': k = SIG_ARG_P; ++p.ni; pure_int = false; break;
		case 'w': k = SIG_ARG_W; ++p.ni; pure_int = false; break;
		case 'o': k = SIG_ARG_O; ++p.ni; pure_int = false; break;
		case 'c': k = SIG_ARG_C; ++p.ni; pure_int = false; break;
		case 'f':
			if (p.nf + p.nd >= 8)
				return (sig_plan){0};
			k = SIG_ARG_F;
			++p.nf;
			pure_int = false;
			break;
		case 'd':
			if (p.nf + p.nd >= 8)
				return (sig_plan){0};
			k = SIG_ARG_D;
			++p.nd;
			pure_int = false;
			break;
		default:
			return (sig_plan){0};
		}
		if (p.ni > 16)
			return (sig_plan){0};
		p.arg_kinds[p.nargs++] = k;
	}
	p.pure_int_fast = pure_int && p.ni <= 8;
	p.valid = true;
	return p;
}

static uint16_t alloc_host_slot(void *host_sym, const c64_host_sym_desc *desc, bool is_leaf,
								uint8_t gl_gate) {
	uint16_t leaf_bit = is_leaf ? (uint16_t)C64_THUNK_HOST_LEAF : 0u;
	pthread_mutex_lock(&host_lock);
	for (unsigned i = 0; i < host_slot_count; ++i) {
		if (host_slots[i].host_sym == host_sym && host_slots[i].desc == desc &&
			host_slots[i].gl_gate == gl_gate) {
			uint16_t id = (uint16_t)((C64_THUNK_HOST_BASE + i) | leaf_bit);
			pthread_mutex_unlock(&host_lock);
			return id;
		}
	}
	if (host_slot_count >= HOST_SLOT_MAX) {
		pthread_mutex_unlock(&host_lock);
		return C64_LIBC_NONE;
	}
	unsigned idx = host_slot_count;
	sig_plan plan = (!desc->custom && desc->sig) ? compile_sig_plan(desc->sig) : (sig_plan){0};
	host_slots[idx] =
		(host_slot){.host_sym = host_sym, .desc = desc, .plan = plan, .gl_gate = gl_gate};
	__atomic_store_n(&host_slot_count, idx + 1, __ATOMIC_RELEASE);
	uint16_t id = (uint16_t)((C64_THUNK_HOST_BASE + idx) | leaf_bit);
	pthread_mutex_unlock(&host_lock);
	return id;
}

uint64_t c64_thunk_alloc_dynamic_stub(c64_vm *vm, void *host_sym, const c64_host_sym_desc *desc) {
	if (!vm || !host_sym || !desc)
		return 0;
	uint16_t id = alloc_host_slot(host_sym, desc, desc_is_leaf_host(desc, false), 0u);
	if (!id)
		return 0;
	unsigned idx = (unsigned)((id & ~(uint16_t)C64_THUNK_HOST_LEAF) - C64_THUNK_HOST_BASE);
	pthread_mutex_lock(&arena_lock);
	vm_arena_state *st = vm_arena_get_locked(vm->id, true);
	if (!st) {
		pthread_mutex_unlock(&arena_lock);
		return 0;
	}
	for (unsigned i = 0; i < st->stub_cache_count; ++i) {
		if (st->stub_cache[i].slot_idx == idx) {
			uint64_t cached = st->stub_cache[i].stub_pc;
			pthread_mutex_unlock(&arena_lock);
			return cached;
		}
	}
	if (st->stub_cursor + 8 > C64_THUNK_STUB_BASE + C64_THUNK_STUB_SIZE) {
		pthread_mutex_unlock(&arena_lock);
		return 0;
	}
	uint64_t pc = st->stub_cursor;
	st->stub_cursor += 8;
	pthread_mutex_unlock(&arena_lock);

	/* Register the thunk PC with the VM before publishing it in stub_cache so
		concurrent callers never observe an unregistered stub PC. */
	c64_vm_register_thunk_pc(vm, pc, id, false);

	pthread_mutex_lock(&arena_lock);
	st = vm_arena_get_locked(vm->id, true);
	if (!st) {
		pthread_mutex_unlock(&arena_lock);
		return pc;
	}
	for (unsigned i = 0; i < st->stub_cache_count; ++i) {
		if (st->stub_cache[i].slot_idx == idx) {
			uint64_t cached = st->stub_cache[i].stub_pc;
			pthread_mutex_unlock(&arena_lock);
			return cached;
		}
	}
	if (st->stub_cache_count == st->stub_cache_cap) {
		unsigned ncap = st->stub_cache_cap ? st->stub_cache_cap * 2u : 32u;
		stub_cache_entry *grown = realloc(st->stub_cache, ncap * sizeof(*grown));
		if (grown) {
			st->stub_cache = grown;
			st->stub_cache_cap = ncap;
		}
	}
	if (st->stub_cache_count < st->stub_cache_cap)
		st->stub_cache[st->stub_cache_count++] = (stub_cache_entry){idx, pc};
	pthread_mutex_unlock(&arena_lock);
	return pc;
}

c64_status c64_thunk_vm_map_host(c64_vm *vm, void *host_ptr, size_t size, unsigned perm,
								uint64_t *guest_va_out, size_t *mapped_size_out) {
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	bool held = os && os->gate_upgrade_enter && os->gate_upgrade_enter();
	c64_status st = c64_vm_map_host_buffer(vm, host_ptr, size, perm, guest_va_out, mapped_size_out);
	if (held && os->gate_upgrade_leave)
		os->gate_upgrade_leave();
	return st;
}

c64_status c64_thunk_vm_unmap_host(c64_vm *vm, uint64_t guest_va, size_t mapped_size) {
	c64_guest_range r = {{guest_va & ~(uint64_t)(C64_PAGE_SIZE - 1)}, {mapped_size}};
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	bool held = os && os->gate_upgrade_enter && os->gate_upgrade_enter();
	c64_status st = c64_vm_unmap(vm, r);
	if (held && os->gate_upgrade_leave)
		os->gate_upgrade_leave();
	return st;
}

/* --- Reverse-Callback Bridge (Host -> Guest Re-entrant Execution) --- */

uint64_t c64_thunk_invoke_guest(uint64_t expected_vm_id, uint64_t guest_pc, uint64_t a0,
								uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
								uint64_t a5, uint64_t a6, uint64_t a7) {
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	c64_engine *prev_engine = active_thunk_engine;
	c64_engine *e = prev_engine;
	if (!e && os && os->current_engine)
		e = os->current_engine();
	if (!e || !guest_pc || (expected_vm_id && e->vm && e->vm->id != expected_vm_id))
		return 0;
	active_thunk_engine = e;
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
		if (v.kind == C64_EXIT_SYSCALL && os && os->handle_syscall &&
			os->handle_syscall(e, v.svc_immediate))
			continue;
		break;
	}
	uint64_t ret = e->context.x[0];
	e->context = saved_ctx;
	e->reservation = saved_res;
	active_thunk_engine = prev_engine;
	return ret;
}

static uint64_t cb_dispatch(unsigned idx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
							uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
	pthread_mutex_lock(&cb_lock);
	bool in_use = cb_slots[idx].in_use;
	uint64_t vm_id = cb_slots[idx].vm_id;
	uint64_t pc = cb_slots[idx].guest_pc;
	pthread_mutex_unlock(&cb_lock);
	if (!in_use || !pc)
		return 0;
	return c64_thunk_invoke_guest(vm_id, pc, a0, a1, a2, a3, a4, a5, a6, a7);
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
	uint64_t vm_id = vm ? vm->id : 0;
	pthread_mutex_lock(&cb_lock);
	for (unsigned i = 0; i < CB_SLOT_MAX; ++i) {
		if (cb_slots[i].in_use && cb_slots[i].vm_id == vm_id && cb_slots[i].guest_pc == guest_pc) {
			void *p = nullptr;
			cb_fn_t fn = cb_table[i];
			memcpy(&p, &fn, sizeof(p));
			pthread_mutex_unlock(&cb_lock);
			return p;
		}
	}
	for (unsigned i = 0; i < CB_SLOT_MAX; ++i) {
		if (!cb_slots[i].in_use) {
			cb_slots[i] = (cb_slot){.vm_id = vm_id, .guest_pc = guest_pc, .in_use = true};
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

enum { CB_U32_SLOT_MAX = 16 };
static cb_slot cb_u32_slots[CB_U32_SLOT_MAX];

static uint32_t cb_u32_dispatch(unsigned idx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
	pthread_mutex_lock(&cb_lock);
	bool in_use = cb_u32_slots[idx].in_use;
	uint64_t vm_id = cb_u32_slots[idx].vm_id;
	uint64_t pc = cb_u32_slots[idx].guest_pc;
	pthread_mutex_unlock(&cb_lock);
	if (!in_use || !pc)
		return 0;
	return (uint32_t)c64_thunk_invoke_guest(vm_id, pc, a0, a1, a2, a3, 0, 0, 0, 0);
}

#define DEF_CB_U32(N)                                                                              \
	static uint32_t cb_u32_tramp_##N(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {         \
		return cb_u32_dispatch(N, a0, a1, a2, a3);                                                 \
	}
DEF_CB_U32(0)  DEF_CB_U32(1)  DEF_CB_U32(2)  DEF_CB_U32(3)
DEF_CB_U32(4)  DEF_CB_U32(5)  DEF_CB_U32(6)  DEF_CB_U32(7)
DEF_CB_U32(8)  DEF_CB_U32(9)  DEF_CB_U32(10) DEF_CB_U32(11)
DEF_CB_U32(12) DEF_CB_U32(13) DEF_CB_U32(14) DEF_CB_U32(15)
#undef DEF_CB_U32

typedef uint32_t (*cb_u32_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t);

static const cb_u32_fn_t cb_u32_table[CB_U32_SLOT_MAX] = {
	cb_u32_tramp_0,  cb_u32_tramp_1,  cb_u32_tramp_2,  cb_u32_tramp_3,
	cb_u32_tramp_4,  cb_u32_tramp_5,  cb_u32_tramp_6,  cb_u32_tramp_7,
	cb_u32_tramp_8,  cb_u32_tramp_9,  cb_u32_tramp_10, cb_u32_tramp_11,
	cb_u32_tramp_12, cb_u32_tramp_13, cb_u32_tramp_14, cb_u32_tramp_15,
};

void *c64_thunk_callback_alloc_u32(c64_vm *vm, uint64_t guest_pc) {
	if (!guest_pc)
		return nullptr;
	uint64_t vm_id = vm ? vm->id : 0;
	pthread_mutex_lock(&cb_lock);
	for (unsigned i = 0; i < CB_U32_SLOT_MAX; ++i) {
		if (cb_u32_slots[i].in_use && cb_u32_slots[i].vm_id == vm_id &&
			cb_u32_slots[i].guest_pc == guest_pc) {
			void *p = nullptr;
			cb_u32_fn_t fn = cb_u32_table[i];
			memcpy(&p, &fn, sizeof(p));
			pthread_mutex_unlock(&cb_lock);
			return p;
		}
	}
	for (unsigned i = 0; i < CB_U32_SLOT_MAX; ++i) {
		if (!cb_u32_slots[i].in_use) {
			cb_u32_slots[i] = (cb_slot){.vm_id = vm_id, .guest_pc = guest_pc, .in_use = true};
			void *p = nullptr;
			cb_u32_fn_t fn = cb_u32_table[i];
			memcpy(&p, &fn, sizeof(p));
			pthread_mutex_unlock(&cb_lock);
			return p;
		}
	}
	pthread_mutex_unlock(&cb_lock);
	return nullptr;
}

typedef struct {
	uint64_t vm_id;
	uint64_t xsync_pc;
	uint64_t xflush_pc;
} guest_x11_sync_slot;

enum { C64_GUEST_X11_SYNC_MAX = 16 };
static guest_x11_sync_slot guest_x11_syncs[C64_GUEST_X11_SYNC_MAX];

static void record_guest_x11_sync(uint64_t vm_id, uint64_t xsync_pc, uint64_t xflush_pc) {
	if (!vm_id || (!xsync_pc && !xflush_pc))
		return;
	pthread_mutex_lock(&cb_lock);
	for (unsigned i = 0; i < C64_GUEST_X11_SYNC_MAX; ++i) {
		if (guest_x11_syncs[i].vm_id == vm_id) {
			if (xsync_pc)
				guest_x11_syncs[i].xsync_pc = xsync_pc;
			if (xflush_pc)
				guest_x11_syncs[i].xflush_pc = xflush_pc;
			pthread_mutex_unlock(&cb_lock);
			return;
		}
	}
	for (unsigned i = 0; i < C64_GUEST_X11_SYNC_MAX; ++i) {
		if (!guest_x11_syncs[i].vm_id) {
			guest_x11_syncs[i] = (guest_x11_sync_slot){vm_id, xsync_pc, xflush_pc};
			break;
		}
	}
	pthread_mutex_unlock(&cb_lock);
}

uint64_t c64_thunk_guest_x11_sync_pc(c64_vm *vm) {
	if (!vm || !vm->id)
		return 0;
	uint64_t pc = 0;
	pthread_mutex_lock(&cb_lock);
	for (unsigned i = 0; i < C64_GUEST_X11_SYNC_MAX; ++i) {
		if (guest_x11_syncs[i].vm_id == vm->id) {
			pc = guest_x11_syncs[i].xsync_pc ? guest_x11_syncs[i].xsync_pc
											: guest_x11_syncs[i].xflush_pc;
			break;
		}
	}
	pthread_mutex_unlock(&cb_lock);
	return pc;
}

void c64_host_thunk_vm_cleanup(c64_vm *vm) {
	if (!vm)
		return;
	uint64_t vm_id = vm->id;
	pthread_mutex_lock(&cb_lock);
	for (unsigned i = 0; i < CB_SLOT_MAX; ++i)
		if (cb_slots[i].in_use && cb_slots[i].vm_id == vm_id)
			cb_slots[i] = (cb_slot){0};
	for (unsigned i = 0; i < CB_U32_SLOT_MAX; ++i)
		if (cb_u32_slots[i].in_use && cb_u32_slots[i].vm_id == vm_id)
			cb_u32_slots[i] = (cb_slot){0};
	for (unsigned i = 0; i < C64_GUEST_X11_SYNC_MAX; ++i)
		if (guest_x11_syncs[i].vm_id == vm_id)
			guest_x11_syncs[i] = (guest_x11_sync_slot){0};
	pthread_mutex_unlock(&cb_lock);

	pthread_mutex_lock(&arena_lock);
	for (vm_arena_state **pp = &vm_arenas; *pp; pp = &(*pp)->next) {
		if ((*pp)->vm_id == vm_id) {
			vm_arena_state *dead = *pp;
			*pp = dead->next;
			free(dead->str_cache);
			free(dead->stub_cache);
			free(dead);
			break;
		}
	}
	pthread_mutex_unlock(&arena_lock);
	c64_zlib_stream_cleanup(vm);
	c64_zstd_stream_cleanup(vm);
	c64_lzma_stream_cleanup(vm);
	c64_bz2_stream_cleanup(vm);
	c64_fftw_plan_cleanup(vm);
	c64_sws_cleanup(vm);
	c64_swr_cleanup(vm);
	c64_opus_cleanup(vm);
	c64_lame_cleanup(vm);
	c64_flac_cleanup(vm);
	c64_dav1d_cleanup(vm);
	unsigned n = __atomic_load_n(&extra_provider_count, __ATOMIC_ACQUIRE);
	for (unsigned i = 0; i < n; ++i)
		if (extra_providers[i].cleanup)
			extra_providers[i].cleanup(vm);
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

static inline uint64_t thunk_marshal_u32(uint64_t raw) {
#if defined(__riscv) && __riscv_xlen == 64
	/* RV64 LP64D psABI requires 32-bit unsigned arguments to be sign-extended to XLEN. */
	return (uint64_t)(int64_t)(int32_t)raw;
#else
	return raw & UINT32_MAX;
#endif
}

/* Generic ABI-level FFI dispatcher intentionally invokes host symbols through
	canonical register-passing function pointer prototypes. */
#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
static uint64_t c64_thunk_call_plan(c64_native_frame *f, void *host_sym, const sig_plan *plan,
									bool require_exact_va) {
	if (!f || !host_sym || !plan || !plan->valid)
		return 0;
	if (require_exact_va && f->bias != 0)
		return 0;
	uint8_t ret_k = plan->ret_kind;
	uint64_t res = 0;
	if (plan->pure_int_fast) {
		uint64_t a[8] = {0};
		const uint64_t *x = f->ctx->x;
		for (unsigned k = 0; k < plan->nargs; ++k) {
			uint8_t ak = plan->arg_kinds[k];
			if (ak == SIG_ARG_I)
				a[k] = (uint64_t)(int64_t)(int32_t)x[k];
			else if (ak == SIG_ARG_U)
				a[k] = thunk_marshal_u32(x[k]);
			else if (ak == SIG_ARG_B)
				a[k] = x[k] & 0xffu;
			else
				a[k] = x[k];
		}
		typedef uint64_t (*fn8_t)(uint64_t, uint64_t, uint64_t, uint64_t,
								uint64_t, uint64_t, uint64_t, uint64_t);
		fn8_t fn;
		memcpy(&fn, &host_sym, sizeof(fn));
		res = fn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
		goto write_ret;
	}
	uint64_t iargs[16] = {0};
	float fargs[8] = {0};
	double dargs[8] = {0};
	unsigned ni = 0, nf = 0, nd = 0;
	for (unsigned k = 0; k < plan->nargs; ++k) {
		uint8_t ak = plan->arg_kinds[k];
		if (ak == SIG_ARG_F) {
			fargs[nf] = ctx_f32(f->ctx, nf + nd);
			++nf;
			continue;
		}
		if (ak == SIG_ARG_D) {
			dargs[nd] = ctx_f64(f->ctx, nf + nd);
			++nd;
			continue;
		}
		uint64_t raw = ni < 8u ? f->ctx->x[ni] : read_guest_arg(f, ni);
		switch (ak) {
		case SIG_ARG_I:
			iargs[ni++] = (uint64_t)(int64_t)(int32_t)raw;
			break;
		case SIG_ARG_U:
			iargs[ni++] = thunk_marshal_u32(raw);
			break;
		case SIG_ARG_B:
			iargs[ni++] = raw & 0xffu;
			break;
		case SIG_ARG_L:
			iargs[ni++] = raw;
			break;
		case SIG_ARG_P: {
			if (!raw) {
				iargs[ni++] = 0;
			} else {
				void *h = c64_thunk_g2h(f, raw, 0, false);
				if (!h)
					return 0;
				iargs[ni++] = (uintptr_t)h;
			}
			break;
		}
		case SIG_ARG_W: {
			if (!raw) {
				iargs[ni++] = 0;
			} else {
				void *h = c64_thunk_g2h(f, raw, 0, true);
				if (!h)
					return 0;
				iargs[ni++] = (uintptr_t)h;
			}
			break;
		}
		case SIG_ARG_O: {
			if (!raw || raw < 0x10000u) {
				iargs[ni++] = raw;
			} else {
				void *h = c64_thunk_g2h(f, raw, 0, false);
				if (!h)
					h = c64_thunk_g2h(f, raw, 1, false);
				iargs[ni++] = h ? (uintptr_t)h : raw;
			}
			break;
		}
		case SIG_ARG_C: {
			void *cb = raw ? c64_thunk_callback_alloc(f->vm, raw) : nullptr;
			if (raw && !cb)
				return 0;
			iargs[ni++] = (uintptr_t)cb;
			break;
		}
		default:
			return 0;
		}
	}

	if (!nf && !nd && ret_k != SIG_RET_F && ret_k != SIG_RET_D) {
		typedef uint64_t (*fn16_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
									uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
									uint64_t, uint64_t, uint64_t, uint64_t);
		fn16_t fn;
		memcpy(&fn, &host_sym, sizeof(fn));
		res = fn(iargs[0], iargs[1], iargs[2], iargs[3], iargs[4], iargs[5], iargs[6], iargs[7],
				iargs[8], iargs[9], iargs[10], iargs[11], iargs[12], iargs[13], iargs[14],
				iargs[15]);
	} else if (nd == 0 && ret_k == SIG_RET_V) {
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
	} else if (nf == 0 && nd == 1 && ni == 0 && ret_k == SIG_RET_V) {
		void (*fn)(double);
		memcpy(&fn, &host_sym, sizeof(fn));
		fn(dargs[0]);
	} else if (nf == 0 && nd == 2 && ni == 0 && ret_k == SIG_RET_V) {
		void (*fn)(double, double);
		memcpy(&fn, &host_sym, sizeof(fn));
		fn(dargs[0], dargs[1]);
	} else if (ret_k == SIG_RET_F && !nf && !nd) {
		float (*fn)(uint64_t, uint64_t, uint64_t, uint64_t);
		memcpy(&fn, &host_sym, sizeof(fn));
		ctx_set_f32(f->ctx, fn(iargs[0], iargs[1], iargs[2], iargs[3]));
		return 1;
	} else if (ret_k == SIG_RET_D && !nf && !nd) {
		double (*fn)(uint64_t, uint64_t, uint64_t, uint64_t);
		memcpy(&fn, &host_sym, sizeof(fn));
		ctx_set_f64(f->ctx, fn(iargs[0], iargs[1], iargs[2], iargs[3]));
		return 1;
	} else {
		return 0;
	}

write_ret:
	if (ret_k == SIG_RET_S) {
		const char *str = nullptr;
		uintptr_t rp = (uintptr_t)res;
		memcpy(&str, &rp, sizeof(str));
		f->ctx->x[0] = str ? c64_thunk_mirror_cstr(f->vm, str) : 0;
	} else if (ret_k == SIG_RET_P) {
		void *hp = nullptr;
		uintptr_t rp = (uintptr_t)res;
		memcpy(&hp, &rp, sizeof(hp));
		f->ctx->x[0] = c64_thunk_h2g(f, hp);
	} else if (ret_k == SIG_RET_I) {
		f->ctx->x[0] = (uint64_t)(int64_t)(int32_t)res;
	} else if (ret_k == SIG_RET_U) {
		f->ctx->x[0] = res & UINT32_MAX;
	} else if (ret_k == SIG_RET_L) {
		f->ctx->x[0] = res;
	}
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

typedef struct {
	const c64_host_lib_desc *desc;
	void *handle;
	bool tried;
} lib_handle_cache;

static lib_handle_cache lib_handles[128];
static unsigned lib_handle_count;

static bool host_vulkan_has_icd(void *handle) {
	if (!getenv("VK_ICD_FILENAMES") && !getenv("VK_DRIVER_FILES"))
		return true;
	void *sym = c64_dlsym(handle, "vkEnumerateInstanceExtensionProperties");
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

static bool blas_soname(const char *name) {
	return !strncmp(name, "libopenblas", 11) || !strncmp(name, "libblas", 7) ||
			!strncmp(name, "libcblas", 8) || !strncmp(name, "liblapack", 9);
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
	for (size_t i = 0; desc->host_names[i] && !h; ++i) {
		h = c64_dlopen(desc->host_names[i]);
		/* A generic libblas.so or liblapack.so may itself be an OpenBLAS symlink. */
		if (h && blas_soname(desc->soname_prefix) && !c64_openblas_lp64(h)) {
			c64_dlclose(h);
			h = nullptr;
		}
	}
	if (h && !c64_media_abi_matches(desc, h)) {
		c64_dlclose(h);
		h = nullptr;
	}
	if (h && !strncmp(desc->soname_prefix, "libvulkan.so", 12) && !host_vulkan_has_icd(h)) {
		c64_dlclose(h);
		h = nullptr;
	}
	if (lib_handle_count < sizeof(lib_handles) / sizeof(*lib_handles))
		lib_handles[lib_handle_count++] = (lib_handle_cache){desc, h, true};
	pthread_mutex_unlock(&host_lock);
	return h;
}

void *c64_media_symbol(const c64_host_lib_desc *lib, const char *name) {
	void *h = open_host_lib(lib);
	return h ? c64_dlsym(h, name) : nullptr;
}

bool c64_media_open_file(uint64_t path, bool write, int *fd) {
	const c64_thunk_os_hooks *os = __atomic_load_n(&thunk_os_hooks, __ATOMIC_ACQUIRE);
	if (!os || !os->open_guest_file)
		return false;
	*fd = os->open_guest_file(path, write);
	return true;
}

static bool blas_is_ilp64_soname(const char *soname) {
	if (strcasestr(soname, "ilp64"))
		return true;
	const char *so = strstr(soname, ".so");
	const char *p = soname;
	while ((p = strstr(p, "64")) != nullptr && (!so || p < so)) {
		bool arch =
			(p >= soname + 3 && !strncasecmp(p - 3, "arm", 3)) ||
			(p >= soname + 5 && !strncasecmp(p - 5, "aarch", 5)) ||
			(p >= soname + 4 && !strncasecmp(p - 4, "x86_", 4)) ||
			(p >= soname + 5 && !strncasecmp(p - 5, "riscv", 5)) ||
			(p >= soname + 3 && !strncasecmp(p - 3, "ppc", 3)) ||
			(p >= soname + 4 && !strncasecmp(p - 4, "mips", 4)) ||
			(p >= soname + 9 && !strncasecmp(p - 9, "loongarch", 9));
		bool ver = p > soname && ((p[-1] >= '0' && p[-1] <= '9') || p[-1] == '.');
		char next = p[2];
		if (!arch && !ver &&
			(next == '\0' || next == '_' || next == '-' || next == '.' ||
			next == 'p' || next == 'o' || next == 's'))
			return true;
		p += 2;
	}
	return false;
}

static const c64_host_lib_desc *match_lib_desc(const char *soname, bool *from_cpu_out) {
	if (from_cpu_out)
		*from_cpu_out = false;
	/* Reject ILP64 BLAS/OpenBLAS SONAMEs without excluding LP64 arm64/aarch64 builds. */
	if (blas_soname(soname) && blas_is_ilp64_soname(soname))
		return nullptr;
	size_t ccount = 0;
	const c64_host_lib_desc *clibs = c64_cpu_lib_descs(&ccount);
	for (size_t i = 0; i < ccount; ++i)
		if (!strncmp(soname, clibs[i].soname_prefix, strlen(clibs[i].soname_prefix))) {
			if (from_cpu_out)
				*from_cpu_out = true;
			return &clibs[i];
		}
	const c64_host_lib_desc *media = c64_media_lib(soname, from_cpu_out);
	if (media)
		return media;
	unsigned n = __atomic_load_n(&extra_provider_count, __ATOMIC_ACQUIRE);
	for (unsigned p = 0; p < n; ++p) {
		if (extra_providers[p].enabled && !extra_providers[p].enabled())
			continue;
		size_t pcount = 0;
		const c64_host_lib_desc *plibs = extra_providers[p].fn(&pcount);
		for (size_t i = 0; i < pcount; ++i)
			if (!strncmp(soname, plibs[i].soname_prefix, strlen(plibs[i].soname_prefix))) {
				if (from_cpu_out)
					*from_cpu_out = !extra_providers[p].enabled;
				return &plibs[i];
			}
	}
	return nullptr;
}

bool c64_host_thunk_matches_soname(const char *soname) {
	if (!soname || !*soname)
		return false;
	if (!strncmp(soname, "libX11.so", 9))
		return true;
	return match_lib_desc(soname, nullptr) != nullptr;
}

void *c64_host_thunk_cpu_handle(const char *soname) {
	bool cpu = false;
	const c64_host_lib_desc *lib = soname ? match_lib_desc(soname, &cpu) : nullptr;
	return lib && cpu ? open_host_lib(lib) : nullptr;
}

/* Resolve companion functions (e.g. stream destructors) from the same cached library. */
void *c64_thunk_host_symbol(const char *soname, const char *name) {
	const c64_host_lib_desc *lib = match_lib_desc(soname, nullptr);
	void *handle = lib ? open_host_lib(lib) : nullptr;
	return handle ? c64_dlsym(handle, name) : nullptr;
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

static bool is_guest_angle_lib(const char *soname, const uint8_t *symbuf, uint64_t sym_sz,
								uint64_t sym_ent, const char *strbuf, uint64_t str_sz) {
	if (strcmp(soname, "libEGL.so") != 0 && strcmp(soname, "libGLESv2.so") != 0)
		return false;
	for (uint64_t off = 0; off + sym_ent <= sym_sz; off += sym_ent) {
		const uint8_t *s = symbuf + off;
		uint32_t st_name = rd32_ht(s);
		if (st_name >= str_sz)
			continue;
		const char *name = strbuf + st_name;
		if (!strcmp(name, "eglCreateDeviceANGLE") || !strcmp(name, "EGL_CreateDeviceANGLE") ||
			!strcmp(name, "ANGLEGetDisplayPlatform"))
			return true;
	}
	return false;
}

bool c64_host_thunk_register_elf(c64_vm *vm, const char *soname, uint64_t load_bias,
								uint64_t map_addr, uint64_t map_size, const uint8_t *symbuf,
								uint64_t sym_sz, uint64_t sym_ent, const char *strbuf,
								uint64_t str_sz) {
	if (!host_thunks_enabled(vm) || !soname || !*soname)
		return false;
	if (!strncmp(soname, "libX11.so", 9)) {
		uint64_t xsync_pc = 0, xflush_pc = 0;
		for (uint64_t off = 0; off + sym_ent <= sym_sz; off += sym_ent) {
			const uint8_t *s = symbuf + off;
			uint32_t st_name = rd32_ht(s);
			uint8_t st_info = s[4];
			uint16_t st_shndx = rd16_ht(s + 6);
			uint64_t st_value = rd64_ht(s + 8);
			unsigned type = st_info & 15u;
			if (!st_shndx || !st_value || st_name >= str_sz || type != 2u)
				continue;
			uint64_t pc = load_bias + st_value;
			if (pc < map_addr || pc >= map_addr + map_size)
				continue;
			const char *name = strbuf + st_name;
			if (!strcmp(name, "XSync"))
				xsync_pc = pc;
			else if (!strcmp(name, "XFlush"))
				xflush_pc = pc;
		}
		record_guest_x11_sync(vm ? vm->id : 0, xsync_pc, xflush_pc);
		return false;
	}
	bool from_cpu = false;
	const c64_host_lib_desc *lib = match_lib_desc(soname, &from_cpu);
	if (!lib)
		return false;
	bool gbm = !strcmp(lib->soname_prefix, "libgbm.so");
	if (gbm) {
		const char *enabled = getenv("CRAFT64_GBM_THUNKS");
		if (!enabled || strcmp(enabled, "1") != 0)
			return false;
	}
	/* Preserve bundled Chromium/Electron libANGLE (libEGL.so / libGLESv2.so) as
		the guest EGL/GLES frontend so Chromium gets genuine ANGLE extensions
		(ANGLEGetDisplayPlatform, GL_ANGLE_robust_client_memory, Passthrough
		command decoder, and PowerVR driver workarounds), while ANGLE's gles-egl
		backend dlopens system libEGL.so.1 / libGLESv2.so.2 which remain thunked
		to host PowerVR hardware GLES 3.2. Set CRAFT64_THUNK_GUEST_ANGLE=1 to
		force direct host-driver replacement of bundled ANGLE. */
	const char *thunk_angle = getenv("CRAFT64_THUNK_GUEST_ANGLE");
	if ((!thunk_angle || strcmp(thunk_angle, "1") != 0) &&
		is_guest_angle_lib(soname, symbuf, sym_sz, sym_ent, strbuf, str_sz))
		return false;
	/* Vulkan create/submit structs carry nested guest pointers (C64_HOST_EXACT_VA),
		so avoid splitting libvulkan across host/guest on biased Sv39 apertures. */
	if (!strncmp(lib->soname_prefix, "libvulkan.so", 12) && vm->direct.bias != 0)
		return false;
	bool in_process = !lib->host_names || !lib->host_names[0] || !lib->host_names[0][0];
	void *handle = in_process ? nullptr : open_host_lib(lib);
	if (!in_process && !handle)
		return false;
	uint8_t lib_gl_gate = 0u;
	if (!strncmp(lib->soname_prefix, "libGLESv2.so", 12) ||
		!strncmp(lib->soname_prefix, "libGLESv3.so", 12))
		lib_gl_gate = 1u;
	else if (!strcmp(lib->soname_prefix, "libGL.so"))
		lib_gl_gate = 2u;
	if (gbm) {
		for (uint64_t off = 0; off + sym_ent <= sym_sz; off += sym_ent) {
			const uint8_t *sym = symbuf + off;
			uint32_t name_off = rd32_ht(sym);
			if (!rd16_ht(sym + 6) || name_off >= str_sz || (sym[4] & 15u) != 2u)
				continue;
			const char *name = strbuf + name_off;
			if (strncmp(name, "gbm_", 4) != 0)
				continue;
			size_t index = 0;
			while (index < lib->sym_count && strcmp(lib->syms[index].name, name) != 0)
				++index;
			if (index == lib->sym_count || !c64_dlsym(handle, name))
				return false;
		}
	}
	if (!ensure_thunk_regions(vm))
		return false;
	/* Guest ANGLE libEGL.so / libGLESv2.so export extension entry points
		(eglCreateSyncKHR, eglGetPlatformDisplayEXT, gl*OES/EXT) directly in
		.dynsym, whereas host Mesa/PowerVR libEGL.so.1 only exposes them via
		eglGetProcAddress(). Fall back to eglGetProcAddress() so guest dlsym()
		never lands in unthunked ANGLE code with a host EGLDisplay handle. */
	void *(*egl_gpa)(const char *) = nullptr;
	if (!strncmp(lib->soname_prefix, "libEGL.so", 9) ||
		!strncmp(lib->soname_prefix, "libGLESv2.so", 12) ||
		!strncmp(lib->soname_prefix, "libGLESv3.so", 12) ||
		!strcmp(lib->soname_prefix, "libGL.so")) {
		void *egl_h = !strncmp(lib->soname_prefix, "libEGL.so", 9) ? handle : nullptr;
		if (!egl_h) {
			const c64_host_lib_desc *egl_desc = match_lib_desc("libEGL.so", nullptr);
			if (egl_desc)
				egl_h = open_host_lib(egl_desc);
		}
		if (egl_h) {
			void *gpa_sym = c64_dlsym(egl_h, "eglGetProcAddress");
			if (gpa_sym)
				memcpy(&egl_gpa, &gpa_sym, sizeof(egl_gpa));
		}
	}
	bool any = false;
	c64_libc_slot *batch = nullptr;
	size_t batch_n = 0, batch_cap = 0;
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
				bool obs = (lib->syms[i].flags & C64_HOST_OBSERVER) != 0;
				if (lib_gl_gate == 2u && !obs && !strncmp(name, "glX", 3))
					break;
				void *hsym = (obs || (in_process && lib->syms[i].custom))
								? (void *)(uintptr_t)1
								: (handle ? c64_dlsym(handle, name) : nullptr);
				if (!hsym && egl_gpa)
					hsym = egl_gpa(name);
				if (!hsym)
					break;
				uint8_t gate = obs ? 0u : lib_gl_gate;
				uint16_t id = alloc_host_slot(
					hsym, &lib->syms[i], !obs && desc_is_leaf_host(&lib->syms[i], from_cpu), gate);
				if (id) {
					if (batch_n == batch_cap) {
						size_t ncap = batch_cap ? batch_cap * 2u : 64u;
						c64_libc_slot *nb = realloc(batch, ncap * sizeof(*nb));
						if (nb) { batch = nb; batch_cap = ncap; }
					}
					if (batch_n < batch_cap)
						batch[batch_n++] = (c64_libc_slot){.pc = pc, .kind = id, .is_ifunc = type == 10u};
					else
						c64_vm_register_thunk_pc(vm, pc, id, type == 10u);
					any = true;
				}
				break;
			}
		}
	}
	if (batch_n)
		c64_vm_register_thunk_batch(vm, batch, batch_n);
	free(batch);
	return any;
}

uint64_t c64_host_thunk_dispatch(c64_native_frame *f, uint16_t kind) {
	uint16_t raw = (uint16_t)(kind & ~(uint16_t)C64_THUNK_HOST_LEAF);
	if (!f || raw < C64_THUNK_HOST_BASE)
		return 0;
	unsigned idx = (unsigned)(raw - C64_THUNK_HOST_BASE);
	if (idx >= __atomic_load_n(&host_slot_count, __ATOMIC_ACQUIRE))
		return 0;
	const host_slot *slot = &host_slots[idx];
	if (!slot->host_sym || !slot->desc)
		return 0;
	if ((slot->gl_gate == 1u && tls_gl_domain == C64_GL_DOMAIN_GUEST_GLX) ||
		(slot->gl_gate == 2u && tls_gl_domain != C64_GL_DOMAIN_HOST_EGL))
		return 0;
	c64_engine *prev_eng = active_thunk_engine;
	active_thunk_engine = (c64_engine *)(void *)((char *)f->ctx - offsetof(c64_engine, context));
	uint64_t ok;
	if (slot->desc->custom)
		ok = slot->desc->custom(f, slot->host_sym);
	else
		ok = c64_thunk_call_plan(f, slot->host_sym, &slot->plan,
								(slot->desc->flags & C64_HOST_EXACT_VA) != 0);
	if (!ok && slot->desc->name && !(slot->desc->flags & C64_HOST_OBSERVER)) {
		static thread_local int trace_fb = -1;
		if (trace_fb < 0) {
			const char *e = getenv("CRAFT64_GFX_TRACE");
			trace_fb = (e && !strcmp(e, "1")) ? 1 : 0;
		}
		if (trace_fb)
			fprintf(stderr, "[c64-gfx] THUNK_FALLBACK %s x0=0x%llx x1=0x%llx x2=0x%llx\n",
					slot->desc->name, (unsigned long long)f->ctx->x[0],
					(unsigned long long)f->ctx->x[1], (unsigned long long)f->ctx->x[2]);
	}
	active_thunk_engine = prev_eng;
	return ok;
}
