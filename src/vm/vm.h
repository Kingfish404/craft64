#ifndef C64_VM_H
#define C64_VM_H
#include "craft64/engine.h"
#include <pthread.h>

typedef struct c64_page {
	uint64_t number, generation;
	unsigned permissions;
	uint8_t *shared_host; /* Out-of-line mapping, borrowed host buffer or lazy heap payload. */
	uint64_t device, inode, file_page;
	struct c64_page *alias_next;
	unsigned refs;
	bool shared_writable;
	bool external_host; /* Externally owned host pointer (e.g. GPU buffer); never munmap on free. */
	bool heap_data;     /* Lazy heap-allocated 4 KiB payload in shared_host; free() on release. */
	bool anon_mmap;     /* Contiguous host MAP_PRIVATE|MAP_ANONYMOUS backing in shared_host. */
	bool private_file; /* Read-only demand-paged host MAP_PRIVATE file page. */
	bool direct_only;  /* No trailing data[]. Backed by a Direct-VA alias or lazy storage. */
	bool zero_clean;   /* Anonymous page known to be zero (skip Direct-VA copy). */
	bool translated; /* At least one JIT block was frozen from this page since last code write. */
	bool static_code; /* Immutable read-only ELF or private-file executable page (cross-process shareable). */
	uint64_t shm_base; /* Guest attachment address for System V shared memory. */
	uint64_t anon_id; /* Linux private mapping identity, used only at syscall boundaries. */
	alignas(8) uint8_t data[];
} c64_page;
enum { C64_PAGE_FULL_SIZE = sizeof(c64_page) + C64_PAGE_SIZE };

typedef struct {
	alignas(8) c64_page *page;
	alignas(8) uint64_t epoch;
} c64_tlb_entry;

typedef struct {
	uint64_t *address; /* The owning context exposes this field in snapshots. */
	alignas(8) uint64_t epoch;
	unsigned size;
	uint64_t value;
	uint64_t value2;
} c64_reservation;
static_assert(offsetof(c64_reservation, size) == 16);

typedef struct {
	void *mapping;
	size_t length;
	uintptr_t bias;
	uint8_t *alias;
	uint64_t *generations;
	uint8_t *permissions;
	unsigned flags;
	int fd;
} c64_direct_va;

typedef enum {
	C64_LIBC_NONE = 0,
	/* Fast-path libc memory & string thunks (return in x0 via thunk_ret). */
	C64_LIBC_MEMCPY,
	C64_LIBC_MEMMOVE,
	C64_LIBC_MEMSET,
	C64_LIBC_MEMCMP,
	C64_LIBC_BCMP,
	C64_LIBC_STRLEN,
	C64_LIBC_STRNLEN,
	C64_LIBC_STRCMP,
	C64_LIBC_STRNCMP,
	C64_LIBC_STRCHR,
	C64_LIBC_STRCHRNUL,
	C64_LIBC_STRRCHR,
	C64_LIBC_MEMCHR,
	C64_LIBC_MEMRCHR,
	C64_LIBC_RAWMEMCHR,
	C64_LIBC_STRCPY,
	C64_LIBC_STPCPY,
	C64_LIBC_STRNCPY,
	C64_LIBC_STRCAT,
	C64_LIBC_STRNCAT,
	C64_LIBC_STRSTR,
	C64_LIBC_MEMMEM,
	C64_LIBC_STRSPN,
	C64_LIBC_STRCSPN,
	C64_LIBC_STRPBRK,
	C64_LIBC_MEMCPY_CHK,
	C64_LIBC_MEMMOVE_CHK,
	C64_LIBC_MEMSET_CHK,
	C64_LIBC_STRCPY_CHK,
	C64_LIBC_STPCPY_CHK,
	C64_LIBC_STRNCPY_CHK,
	C64_LIBC_STRCAT_CHK,
	C64_LIBC_STRNCAT_CHK,
	C64_LIBC_BZERO,
	C64_LIBC_WMEMCPY,
	C64_LIBC_WMEMMOVE,
	C64_LIBC_WMEMSET,
	C64_LIBC_WMEMCMP,
	C64_LIBC_WCSLEN,
	C64_LIBC_STRCASECMP,
	C64_LIBC_STRNCASECMP,
	C64_LIBC_SINCOS,
	C64_LIBC_SINCOSF,
	/* Fast-path vDSO / wall-clock thunks (return in x0 via thunk_ret). */
	C64_LIBC_CLOCK_GETTIME,
	C64_LIBC_GETTIMEOFDAY,
	C64_LIBC_CLOCK_GETRES,
	/* Fast-path libm thunks (read/write ctx->v[0..2], leave x0 intact). */
	C64_LIBM_FIRST,
	C64_LIBM_SIN = C64_LIBM_FIRST,
	C64_LIBM_COS,
	C64_LIBM_TAN,
	C64_LIBM_ASIN,
	C64_LIBM_ACOS,
	C64_LIBM_ATAN,
	C64_LIBM_SINH,
	C64_LIBM_COSH,
	C64_LIBM_TANH,
	C64_LIBM_ASINH,
	C64_LIBM_ACOSH,
	C64_LIBM_ATANH,
	C64_LIBM_EXP,
	C64_LIBM_EXP2,
	C64_LIBM_EXPM1,
	C64_LIBM_LOG,
	C64_LIBM_LOG2,
	C64_LIBM_LOG10,
	C64_LIBM_LOG1P,
	C64_LIBM_CBRT,
	C64_LIBM_ERF,
	C64_LIBM_ERFC,
	C64_LIBM_TGAMMA,
	C64_LIBM_FLOOR,
	C64_LIBM_CEIL,
	C64_LIBM_TRUNC,
	C64_LIBM_ROUND,
	C64_LIBM_RINT,
	C64_LIBM_NEARBYINT,
	C64_LIBM_ATAN2,
	C64_LIBM_POW,
	C64_LIBM_HYPOT,
	C64_LIBM_FMOD,
	C64_LIBM_REMAINDER,
	C64_LIBM_COPYSIGN,
	C64_LIBM_FMA,
	C64_LIBM_LDEXP,
	C64_LIBM_SCALBN,
	C64_LIBM_SINF,
	C64_LIBM_COSF,
	C64_LIBM_TANF,
	C64_LIBM_ASINF,
	C64_LIBM_ACOSF,
	C64_LIBM_ATANF,
	C64_LIBM_SINHF,
	C64_LIBM_COSHF,
	C64_LIBM_TANHF,
	C64_LIBM_ASINHF,
	C64_LIBM_ACOSHF,
	C64_LIBM_ATANHF,
	C64_LIBM_EXPF,
	C64_LIBM_EXP2F,
	C64_LIBM_EXPM1F,
	C64_LIBM_LOGF,
	C64_LIBM_LOG2F,
	C64_LIBM_LOG10F,
	C64_LIBM_LOG1PF,
	C64_LIBM_CBRTF,
	C64_LIBM_ERFF,
	C64_LIBM_ERFCF,
	C64_LIBM_TGAMMAF,
	C64_LIBM_FLOORF,
	C64_LIBM_CEILF,
	C64_LIBM_TRUNCF,
	C64_LIBM_ROUNDF,
	C64_LIBM_RINTF,
	C64_LIBM_NEARBYINTF,
	C64_LIBM_ATAN2F,
	C64_LIBM_POWF,
	C64_LIBM_HYPOTF,
	C64_LIBM_FMODF,
	C64_LIBM_REMAINDERF,
	C64_LIBM_COPYSIGNF,
	C64_LIBM_FMAF,
	C64_LIBM_LDEXPF,
	C64_LIBM_SCALBNF,
	C64_LIBM_LAST = C64_LIBM_SCALBNF,
	/* General host-library thunks (full AAPCS64 context sync + reverse callbacks). */
	C64_THUNK_HOST_BASE = 256
} c64_libc_kind;

typedef struct {
	uint64_t pc;
	uint16_t kind;
	bool is_ifunc;
} c64_libc_slot;

typedef struct {
	uint64_t epoch;
	uint64_t first;
	uint64_t last;
} c64_code_inval;

typedef struct {
	uint64_t start_page;
	uint64_t end_page;
	uint64_t file_off;
	int fd;
} c64_vm_ro_file;

enum { C64_CODE_INVAL_SLOTS = 1024, C64_VM_RO_FILES = 8 };

struct c64_vm {
	c64_page **pages; /* Sorted by guest page number. */
	alignas(8) size_t count;
	alignas(8) uint64_t limit, mapping_epoch, mutation;
	c64_reservation *monitor;
	c64_tlb_entry tlb[64];
	c64_direct_va direct;
	uint64_t code_epoch;
	uint64_t exec_map_epoch;
	size_t capacity;
	struct c64_remote *remote;
	pthread_rwlock_t lock;
	bool threaded;
	bool jit_multi;
	bool wall_clock;
	c64_libc_slot *libc_thunks;
	unsigned libc_thunk_count;
	unsigned libc_thunk_cap;
	unsigned pending_ifuncs;
	uint64_t thunk_bloom[8];
	uint64_t ifunc_bloom[4];
	bool has_aliased;
	bool has_high_va;
	uint32_t shared_ino_counts[2048];
	uint64_t id;
	void (*before_direct_unmap)(void *ctx, uintptr_t start, uintptr_t end);
	void *before_direct_unmap_ctx;
	c64_vm_ro_file ro_files[C64_VM_RO_FILES];
	unsigned ro_file_count;
	c64_code_inval code_inval[C64_CODE_INVAL_SLOTS];
};

void c64_vm_close_ro_files(c64_vm *vm);

void c64_vm_bump_code_epoch(c64_vm *vm, uint64_t first_page, uint64_t last_page);

#define C64_APERTURE_BITS 35u
#define C64_APERTURE (UINT64_C(1) << C64_APERTURE_BITS)
#define C64_APERTURE_HEAD 65536u
void c64_direct_open(c64_vm *vm, c64_va_mode mode);
void c64_direct_close(c64_vm *vm, bool preserve);
void c64_direct_protect(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map_nozero(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset);
void c64_direct_map_private(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset);
void c64_direct_zero(c64_vm *vm, c64_guest_range range);
typedef struct {
	uint64_t bytes, remaps;
} c64_fork_copy;
bool c64_direct_fork_child(c64_vm *vm, c64_fork_copy *copy);
bool c64_direct_transfer_exec(c64_vm *old_vm, c64_vm *new_vm);
void c64_direct_unmap(c64_vm *vm, c64_guest_range range);
static inline bool c64_page_shared(const c64_page *p) {
	return !p->direct_only && !p->private_file && !p->anon_mmap && p->shared_host;
}
/* A waiter may release its pin outside the execution gate. Never change
	the address of an inline or lazy payload while that pin is held. */
static inline bool c64_page_can_promote(const c64_page *p) {
	return (!p->shared_host || p->heap_data || p->anon_mmap) &&
			__atomic_load_n(&p->refs, __ATOMIC_ACQUIRE) == 1;
}
/* A file page mapped at more than one guest address. Writes through any member
	must publish a new version to all of them. */
static inline bool c64_page_aliased(const c64_page *p) {
	return p->alias_next && p->alias_next != p;
}
/* Effective host permissions mapped in vm->direct.bias for a guest page.
	Pages without C64_PERM_READ are mapped PROT_NONE in d->bias (so checked
	slow paths handle write-only/exec-only semantics), and aliased shared
	pages are mapped read-only in d->bias (so writes update peer generations). */
static inline uint8_t c64_direct_perm_bits(unsigned perm, bool aliased) {
	if (!(perm & C64_PERM_READ))
		return 0;
	if (aliased)
		perm &= ~(unsigned)C64_PERM_WRITE;
	return (uint8_t)perm;
}
static inline bool c64_in_aperture(uint64_t page_number) {
	return page_number < C64_APERTURE / C64_PAGE_SIZE;
}
static inline void c64_vm_note_page_num(c64_vm *vm, uint64_t last_page_num) {
	if (!c64_in_aperture(last_page_num) && !__atomic_load_n(&vm->has_high_va, __ATOMIC_RELAXED))
		__atomic_store_n(&vm->has_high_va, true, __ATOMIC_RELEASE);
}
extern const uint8_t c64_zero_page[C64_PAGE_SIZE];
/* Slim pages outside the aperture have no inline storage. Readers can use
	the shared zero page, but writers and futex waiters need a stable address. */
static inline bool c64_page_needs_backing(const c64_vm *vm, const c64_page *p) {
	return p->direct_only && !(vm->direct.alias && c64_in_aperture(p->number)) &&
			!__atomic_load_n(&p->shared_host, __ATOMIC_ACQUIRE);
}
static inline void c64_page_mark_dirty(c64_page *p) {
	if (__atomic_load_n(&p->zero_clean, __ATOMIC_RELAXED))
		__atomic_store_n(&p->zero_clean, false, __ATOMIC_RELAXED);
}
static inline uint8_t *c64_page_data(const c64_vm *vm, c64_page *p) {
	if (p->direct_only && !(vm->direct.alias && c64_in_aperture(p->number))) {
		uint8_t *data = __atomic_load_n(&p->shared_host, __ATOMIC_ACQUIRE);
		return data ? data : (uint8_t *)(uintptr_t)c64_zero_page;
	}
	if (p->shared_host)
		return p->shared_host;
	if (vm->direct.alias && c64_in_aperture(p->number))
		return vm->direct.alias + p->number * C64_PAGE_SIZE;
	return p->data;
}
bool c64_page_materialize(c64_vm *vm, c64_page *p);
c64_status c64_vm_map_zero_slim(c64_vm *vm, c64_guest_range range, unsigned permissions);

/* A direct store updates the dense generation map without chasing a page
	descriptor. Mapping changes copy the current generations back to pages. */
static inline uint64_t c64_page_version(const c64_vm *vm, const c64_page *p) {
	return (vm->direct.generations && c64_in_aperture(p->number))
				? vm->direct.generations[p->number]
				: p->generation;
}

typedef struct {
	uint64_t address, offset, filesz, memsz;
	unsigned permissions;
} c64_file_segment;

/* Create unpublished pages from sorted, non-overlapping byte ranges. The file
	spans and page count come from a checked image plan. */
c64_status c64_vm_stage_file(uint8_t va_bits, c64_byte_span file, const c64_file_segment *segments,
							size_t count, size_t page_count, c64_vm **out);

/* Transfer all staged pages in one commit. A failed install preserves both VMs. */
c64_status c64_vm_install(c64_vm *vm, c64_vm *staged, bool replace);
c64_status c64_vm_zero_anonymous(c64_vm *vm, c64_guest_range range);
c64_status c64_vm_madvise_fast(c64_vm *vm, c64_guest_range range, bool advisory_only);
size_t c64_page_position(const c64_vm *vm, uint64_t number);
void c64_reservation_clear(c64_reservation *monitor);
void c64_vm_mutated(c64_vm *vm);
c64_page *c64_translate_page(c64_vm *vm, uint64_t number);
c64_status c64_vm_probe(c64_vm *vm, uint64_t address, size_t size, c64_access access,
						unsigned alignment, c64_fault *fault);
/* As c64_vm_probe, for a caller that holds the VM lock or the execution gate. */
c64_status c64_vm_probe_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access,
								unsigned alignment, c64_fault *fault);
c64_status c64_vm_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset, bool replace);
c64_status c64_vm_map_private_file(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
									uint64_t offset, bool replace);
c64_status c64_vm_map_host_buffer(c64_vm *vm, void *host_ptr, size_t size, unsigned permissions,
									uint64_t *guest_va_out, size_t *mapped_size_out);
uint8_t *c64_vm_host_ptr(c64_vm *vm, uint64_t address, size_t size, c64_access access);
/* The caller holds the VM lock while using this pointer or retaining its page. */
uint8_t *c64_vm_host_ptr_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access);
static inline unsigned c64_shared_ino_slot(uint64_t device, uint64_t inode) {
	uint64_t h = inode * UINT64_C(0x9e3779b97f4a7c15) ^ device * UINT64_C(0xbf58476d1ce4e5b9);
	return (unsigned)((h ^ (h >> 32)) & 2047u);
}
void c64_page_free(c64_page *p);
void c64_pages_free(c64_page *const *pages, size_t count);
void c64_page_unlink(c64_vm *vm, c64_page *p);
bool c64_vm_mark_translated(c64_vm *vm, uint64_t address);
void c64_vm_publish_write(c64_vm *vm, c64_page *page, uint64_t version);
void c64_vm_register_libc_elf(c64_vm *vm, int fd, uint64_t map_addr, uint64_t map_off,
								uint64_t map_size);
void c64_vm_register_libc_memory(c64_vm *vm, const uint8_t *elf, size_t size, uint64_t load_bias);
void c64_vm_register_thunk_pc(c64_vm *vm, uint64_t pc, uint16_t kind, bool is_ifunc);
void c64_vm_unregister_libc_range(c64_vm *vm, uint64_t start, uint64_t size);
uint16_t c64_vm_lookup_libc_thunk(const c64_vm *vm, uint64_t pc, bool *is_ifunc);
void c64_vm_resolve_libc_ifunc(c64_vm *vm, uint64_t resolver_pc, uint64_t impl_pc);
static inline bool c64_vm_maybe_pending_ifunc(const c64_vm *vm, uint64_t pc) {
	if (!__atomic_load_n(&vm->pending_ifuncs, __ATOMIC_ACQUIRE))
		return false;
	uint64_t h1 = (pc >> 2) ^ (pc >> 14) ^ (pc >> 26);
	uint64_t h2 = (pc >> 5) ^ (pc >> 17) ^ (pc >> 29);
	unsigned b1 = (unsigned)(h1 & 255u), b2 = (unsigned)(h2 & 255u);
	return ((__atomic_load_n(&vm->ifunc_bloom[b1 >> 6], __ATOMIC_RELAXED) >> (b1 & 63u)) & 1u) &&
			((__atomic_load_n(&vm->ifunc_bloom[b2 >> 6], __ATOMIC_RELAXED) >> (b2 & 63u)) & 1u);
}

/* Locking for a VM shared by guest threads.
	- Structural changes (the page array, permissions, the Direct-VA aperture)
	take the write lock. The desktop runtime additionally makes every
	structural change while holding its process execution gate exclusively.
	- Accesses that only read the structure, including data writes, take the
	read lock. A thread executing guest code holds the execution gate shared,
	which already excludes structural changes, and sets c64_vm_gate_held so
	its accesses skip the lock and its shared cache line entirely. */
extern thread_local bool c64_vm_gate_held;
static inline bool c64_vm_locking(const c64_vm *vm) {
	return __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE) && !c64_vm_gate_held;
}
static inline void c64_vm_rdlock(c64_vm *vm) {
	if (c64_vm_locking(vm))
		pthread_rwlock_rdlock(&vm->lock);
}
static inline void c64_vm_rdunlock(c64_vm *vm) {
	if (c64_vm_locking(vm))
		pthread_rwlock_unlock(&vm->lock);
}
static inline void c64_vm_wrlock(c64_vm *vm) {
	if (__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE))
		pthread_rwlock_wrlock(&vm->lock);
}
static inline void c64_vm_unlock(c64_vm *vm) {
	if (__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE))
		pthread_rwlock_unlock(&vm->lock);
}
#endif
