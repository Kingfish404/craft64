#ifndef C64_VM_H
#define C64_VM_H
#include "core/abi/thunk_hooks.h"
#include "core/base/lock_annot.h"
#include "core/vm/fast_va.h"
#include "core/vm/layout.h"

typedef struct {
	uint64_t pc;
	uint16_t kind;
	bool is_ifunc;
} c64_libc_slot;

typedef struct c64_libc_thunk_snap {
	struct c64_libc_thunk_snap *retired_next;
	unsigned count;
	c64_libc_slot slots[];
} c64_libc_thunk_snap;

enum {
	C64_THUNK_BLOOM_BITS = 4096u,
	C64_THUNK_BLOOM_MASK = C64_THUNK_BLOOM_BITS - 1u,
	C64_THUNK_BLOOM_WORDS = C64_THUNK_BLOOM_BITS / 64u,
};

typedef struct {
	uint64_t epoch;
	uint64_t first;
	uint64_t last;
} c64_code_inval;

typedef struct c64_mem_ops {
	c64_status (*read)(c64_vm *vm, uint64_t address, void *data, size_t size, c64_fault *fault);
	c64_status (*write)(c64_vm *vm, uint64_t address, const void *data, size_t size, c64_fault *fault);
} c64_mem_ops;

typedef struct {
	void *raw_base;
	uint8_t *host;
	uint8_t *perm;
	uint32_t slot;
} c64_hi_win_slot;

enum { C64_CODE_INVAL_SLOTS = 2048, C64_STATIC_INVAL_SLOTS = 64, C64_HI_WIN_MAX = 64 };

struct c64_vm {
	c64_page **pages; /* Sorted by guest page number. */
	alignas(8) size_t count;
	alignas(8) uint64_t limit, mapping_epoch, mutation;
	c64_reservation *monitor;
	c64_tlb_entry tlb[64];
	c64_direct_va direct;
	uint64_t code_epoch;
	uint64_t exec_map_epoch;
	uint64_t page_free_epoch;
	uint64_t hi_tlb_epoch;
	size_t capacity;
	struct c64_remote *remote;
	c64_rwlock lock;
	bool threaded;
	bool jit_multi;
	bool wall_clock;
	uint32_t strict_fp_budget;
	c64_libc_slot *libc_thunks;
	c64_libc_thunk_snap *libc_thunk_snap;
	c64_libc_thunk_snap *libc_thunk_retired;
	unsigned libc_thunk_count;
	unsigned libc_thunk_cap;
	unsigned pending_ifuncs;
	uint64_t thunk_bloom[C64_THUNK_BLOOM_WORDS];
	uint64_t ifunc_bloom[4];
	bool has_aliased C64_MEMBER_GUARDED_BY(lock);
	bool has_high_va;
	bool async_signals;
	bool no_fault_sig;
	bool has_fork_advice;
	bool direct_has_memfd;
	bool prefer_wide_aperture;
	bool prefer_64g_aperture;
	bool mid_aperture_tried;
	c64_page **shared_index C64_MEMBER_GUARDED_BY(lock);
	size_t shared_index_cap C64_MEMBER_GUARDED_BY(lock);
	size_t shared_index_count C64_MEMBER_GUARDED_BY(lock);
	size_t shared_index_used C64_MEMBER_GUARDED_BY(lock);
	uint64_t id;
	void (*before_direct_unmap)(void *ctx, uintptr_t start, uintptr_t end);
	void *before_direct_unmap_ctx;
	unsigned code_inval_lock;
	c64_code_inval code_inval[C64_CODE_INVAL_SLOTS];
	uint64_t static_code_epoch;
	unsigned static_code_inval_lock;
	c64_code_inval static_code_inval[C64_STATIC_INVAL_SLOTS];
	const c64_thunk_hooks *thunk_hooks;
	const c64_mem_ops *mem_ops;
	bool custom_malloc;
	bool gmalloc_grow_pending;
	void *gmalloc;
	uint64_t (*anon_alloc)(void *ctx, uint64_t hint, uint64_t limit, size_t size);
	void (*anon_free)(void *ctx, uint64_t addr, size_t size);
	void *anon_ctx;
	int64_t *hi_win_bias;
	c64_hi_win_slot *hi_win_slots;
	uint8_t *hi_win_index;
	unsigned hi_win_count;
};
static_assert(offsetof(c64_vm, mapping_epoch) == offsetof(c64_vm_hot, mapping_epoch) &&
				offsetof(c64_vm, mutation) == offsetof(c64_vm_hot, mutation) &&
				offsetof(c64_vm, monitor) == offsetof(c64_vm_hot, monitor) &&
				offsetof(c64_vm, tlb) == offsetof(c64_vm_hot, tlb) &&
				offsetof(c64_vm, direct.permissions) == offsetof(c64_vm_hot, direct.permissions) &&
				offsetof(c64_vm, code_epoch) == offsetof(c64_vm_hot, code_epoch));

/* AArch64 EL0 hardware TBI0 (TCR_EL1.TBI0 = 1): ignore bits [63:56] on user VAs (bit 55 == 0). */
static inline uint64_t c64_vm_untag(uint64_t address) {
	return (address & (UINT64_C(1) << 55)) ? address : (address & UINT64_C(0x00ffffffffffffff));
}

bool c64_vm_strict_fp(const c64_vm *vm);

void c64_vm_bump_code_epoch(c64_vm *vm, uint64_t first_page, uint64_t last_page);
void c64_vm_bump_code_epoch_kind(c64_vm *vm, uint64_t first_page, uint64_t last_page,
								bool affects_static);
void c64_vm_invalidate_all_code(c64_vm *vm);
typedef struct c64_page_slab {
	size_t live;
	alignas(c64_page) uint8_t storage[];
} c64_page_slab;
typedef struct {
	uint64_t bytes, remaps;
} c64_fork_copy;
typedef struct {
	uint64_t first, last;
} c64_page_span;
enum { C64_EXEC_PRESERVE_MAX = 32 };
typedef struct {
	c64_page_span exec_ranges[C64_EXEC_PRESERVE_MAX];
	unsigned exec_count;
	bool overflow;
} c64_exec_preserve;
bool c64_direct_fork_child(c64_vm *vm, c64_fork_copy *copy);
bool c64_direct_vfork_child(c64_vm *vm);
bool c64_direct_materialize_memfd(c64_vm *vm);
bool c64_direct_transfer_exec(c64_vm *old_vm, c64_vm *new_vm);
bool c64_direct_transfer_exec_ex(c64_vm *old_vm, c64_vm *new_vm, c64_exec_preserve *preserved);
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
	return !p->slab_owned && p->alias_next && p->alias_next != p;
}
static inline unsigned c64_vm_aperture_bits(const c64_vm *vm) {
	return vm ? c64_direct_aperture_bits(&vm->direct) : C64_APERTURE_BITS;
}
static inline uint64_t c64_vm_aperture(const c64_vm *vm) {
	return vm ? c64_direct_aperture(&vm->direct) : C64_APERTURE;
}
static inline uint64_t c64_vm_aperture_pages(const c64_vm *vm) {
	return vm ? c64_direct_aperture_pages(&vm->direct) : (C64_APERTURE / C64_PAGE_SIZE);
}
static inline bool c64_vm_in_aperture(const c64_vm *vm, uint64_t page_number) {
	return page_number < c64_vm_aperture_pages(vm);
}
static inline void c64_vm_note_page_num(c64_vm *vm, uint64_t last_page_num) {
	if (!c64_vm_in_aperture(vm, last_page_num) &&
		!__atomic_load_n(&vm->has_high_va, __ATOMIC_RELAXED))
		__atomic_store_n(&vm->has_high_va, true, __ATOMIC_RELEASE);
}
extern const uint8_t c64_zero_page[C64_PAGE_SIZE];
/* Slim pages outside the aperture have no inline storage. Readers can use
	the shared zero page, but writers and futex waiters need a stable address. */
static inline bool c64_page_needs_backing(const c64_vm *vm, const c64_page *p) {
	return p->direct_only && !(vm->direct.alias && c64_vm_in_aperture(vm, p->number)) &&
			!__atomic_load_n(&p->shared_host, __ATOMIC_ACQUIRE);
}
static inline void c64_page_mark_dirty(c64_page *p) {
	if (__atomic_load_n(&p->zero_clean, __ATOMIC_RELAXED))
		__atomic_store_n(&p->zero_clean, false, __ATOMIC_RELAXED);
}
static inline uint8_t *c64_page_data(const c64_vm *vm, c64_page *p) {
	if (p->direct_only && !(vm->direct.alias && c64_vm_in_aperture(vm, p->number))) {
		uint8_t *data = __atomic_load_n(&p->shared_host, __ATOMIC_ACQUIRE);
		return data ? data : (uint8_t *)(uintptr_t)c64_zero_page;
	}
	if (p->shared_host)
		return p->shared_host;
	if (vm->direct.alias && c64_vm_in_aperture(vm, p->number))
		return vm->direct.alias + p->number * C64_PAGE_SIZE;
	return p->data;
}
bool c64_page_materialize(c64_vm *vm, c64_page *p);
c64_status c64_vm_map_zero_slim(c64_vm *vm, c64_guest_range range, unsigned permissions);
c64_status c64_vm_map_anon_host(c64_vm *vm, c64_guest_range range, unsigned permissions,
								void *anon_host);

/* A direct store updates the dense generation map without chasing a page
	descriptor. Mapping changes copy the current generations back to pages. */
static inline uint64_t c64_page_version(const c64_vm *vm, const c64_page *p) {
	return (vm->direct.generations && c64_vm_in_aperture(vm, p->number))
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
c64_status c64_vm_protect_fast(c64_vm *vm, c64_guest_range range, unsigned perm);
size_t c64_page_position(const c64_vm *vm, uint64_t number);
void c64_reservation_clear(c64_reservation *monitor);
void c64_vm_mutated(c64_vm *vm);
c64_page *c64_translate_page(c64_vm *vm, uint64_t number);
c64_status c64_vm_probe(c64_vm *vm, uint64_t address, size_t size, c64_access access,
						unsigned alignment, c64_fault *fault);
/* As c64_vm_probe, for a caller that holds the VM lock or the execution gate. */
c64_status c64_vm_probe_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access,
								unsigned alignment, c64_fault *fault) C64_REQUIRES_SHARED(vm->lock);
bool c64_vm_probe_bus_locked(c64_vm *vm, c64_page *page, uint64_t address, size_t size,
							c64_access access, c64_fault *fault) C64_REQUIRES_SHARED(vm->lock);
c64_status c64_vm_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset, bool replace);
c64_status c64_vm_map_private_file(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
									uint64_t offset, bool replace);
c64_status c64_vm_map_host_buffer(c64_vm *vm, void *host_ptr, size_t size, unsigned permissions,
									uint64_t *guest_va_out, size_t *mapped_size_out);
uint8_t *c64_vm_host_ptr(c64_vm *vm, uint64_t address, size_t size, c64_access access);
/* The caller holds the VM lock while using this pointer or retaining its page. */
uint8_t *c64_vm_host_ptr_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access)
		C64_REQUIRES_SHARED(vm->lock);
bool c64_vm_shared_index_ensure(c64_vm *vm, size_t extra) C64_REQUIRES(vm->lock);
void c64_vm_shared_index_link(c64_vm *vm, c64_page *p) C64_REQUIRES(vm->lock);
void c64_page_free(c64_page *p);
void c64_pages_free(c64_page *const *pages, size_t count);
void c64_page_unlink(c64_vm *vm, c64_page *p) C64_REQUIRES(vm->lock);
bool c64_vm_mark_translated(c64_vm *vm, uint64_t address);
bool c64_vm_mark_translated_ex(c64_vm *vm, uint64_t address, uint64_t *generation_out);
void c64_vm_publish_write(c64_vm *vm, c64_page *page, uint64_t version);
void c64_vm_register_libc_elf(c64_vm *vm, int fd, uint64_t map_addr, uint64_t map_off,
								uint64_t map_size);
void c64_vm_register_libc_memory(c64_vm *vm, const uint8_t *elf, size_t size, uint64_t load_bias);
void c64_vm_register_thunk_pc(c64_vm *vm, uint64_t pc, uint16_t kind, bool is_ifunc);
void c64_vm_register_thunk_batch(c64_vm *vm, const c64_libc_slot *slots, size_t count);
void c64_vm_unregister_libc_range(c64_vm *vm, uint64_t start, uint64_t size);
uint16_t c64_vm_lookup_libc_thunk(const c64_vm *vm, uint64_t pc, bool *is_ifunc);
void c64_vm_resolve_libc_ifunc(c64_vm *vm, uint64_t resolver_pc, uint64_t impl_pc);
static inline bool c64_vm_thunk_bloom_maybe(const c64_vm *vm, uint64_t pc) {
	uint64_t h1 = (pc >> 2) ^ (pc >> 14) ^ (pc >> 26);
	uint64_t h2 = (pc >> 5) ^ (pc >> 17) ^ (pc >> 29);
	unsigned t1 = (unsigned)(h1 & C64_THUNK_BLOOM_MASK);
	unsigned t2 = (unsigned)(h2 & C64_THUNK_BLOOM_MASK);
	return ((__atomic_load_n(&vm->thunk_bloom[t1 >> 6], __ATOMIC_RELAXED) >> (t1 & 63u)) & 1u) &&
			((__atomic_load_n(&vm->thunk_bloom[t2 >> 6], __ATOMIC_RELAXED) >> (t2 & 63u)) & 1u);
}
static inline bool c64_vm_maybe_pending_ifunc(const c64_vm *vm, uint64_t pc) {
	if (!__atomic_load_n(&vm->pending_ifuncs, __ATOMIC_RELAXED))
		return false;
	if (__builtin_expect(__atomic_load_n(&vm->threaded, __ATOMIC_RELAXED), 0))
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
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
typedef bool c64_exec_gate C64_CAPABILITY("exec_gate");
extern thread_local c64_exec_gate c64_vm_gate_held;
static inline bool c64_vm_locking(const c64_vm *vm) {
	return __builtin_expect(__atomic_load_n(&vm->threaded, __ATOMIC_RELAXED), 0) &&
			!c64_vm_gate_held;
}
/* Model logical access even when the execution gate or single-threaded
	ownership lets us elide the physical pthread operation. */
static inline void c64_vm_rdlock(c64_vm *vm)
		C64_ACQUIRE_SHARED(vm->lock) C64_NO_THREAD_SAFETY_ANALYSIS {
	if (c64_vm_locking(vm))
		pthread_rwlock_rdlock(&vm->lock);
}
static inline void c64_vm_rdunlock(c64_vm *vm)
		C64_RELEASE_SHARED(vm->lock) C64_NO_THREAD_SAFETY_ANALYSIS {
	if (c64_vm_locking(vm))
		pthread_rwlock_unlock(&vm->lock);
}
static inline void c64_vm_wrlock(c64_vm *vm)
		C64_EXCLUDES(c64_vm_gate_held) C64_ACQUIRE(vm->lock) C64_NO_THREAD_SAFETY_ANALYSIS {
	if (__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE))
		pthread_rwlock_wrlock(&vm->lock);
}
static inline void c64_vm_unlock(c64_vm *vm)
		C64_RELEASE(vm->lock) C64_NO_THREAD_SAFETY_ANALYSIS {
	if (__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE))
		pthread_rwlock_unlock(&vm->lock);
}
static inline c64_status c64_vm_access_read(c64_vm *vm, uint64_t address, void *data, size_t size,
											c64_fault *fault) {
	const c64_mem_ops *ops = __atomic_load_n(&vm->mem_ops, __ATOMIC_ACQUIRE);
	return ops && ops->read ? ops->read(vm, address, data, size, fault)
							: c64_vm_read(vm, address, data, size, fault);
}
static inline c64_status c64_vm_access_write(c64_vm *vm, uint64_t address, const void *data,
											size_t size, c64_fault *fault) {
	const c64_mem_ops *ops = __atomic_load_n(&vm->mem_ops, __ATOMIC_ACQUIRE);
	return ops && ops->write ? ops->write(vm, address, data, size, fault)
							: c64_vm_write(vm, address, data, size, fault);
}
#endif
