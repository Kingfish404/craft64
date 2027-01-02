#include "core/vm/vm.h"
#include "core/host/linux/fault.h"
#include <stdlib.h>

thread_local bool c64_vm_gate_held;
#include <string.h>
#ifdef __linux__
#include <sys/mman.h>
#include <unistd.h>
#endif

static c64_page *const C64_SHARED_TOMB = (c64_page *)(uintptr_t)1;

static inline size_t shared_page_hash(uint64_t device, uint64_t inode, uint64_t file_page) {
	uint64_t h = file_page * UINT64_C(0x9e3779b97f4a7c15) ^
				inode * UINT64_C(0xbf58476d1ce4e5b9) ^
				device * UINT64_C(0x94d049bb133111eb);
	h ^= h >> 30;
	h *= UINT64_C(0xbf58476d1ce4e5b9);
	h ^= h >> 27;
	return (size_t)h;
}

bool c64_vm_shared_index_ensure(c64_vm *vm, size_t extra) {
	size_t need_used = vm->shared_index_used + extra;
	if (need_used < extra)
		return false;
	if (vm->shared_index && vm->shared_index_cap && need_used <= vm->shared_index_cap / 2u)
		return true;
	size_t target_live = vm->shared_index_count + extra;
	if (target_live < extra)
		return false;
	size_t cap = vm->shared_index_cap ? vm->shared_index_cap : 256u;
	while (cap / 2u < target_live) {
		if (cap > SIZE_MAX / 2u)
			return false;
		cap *= 2u;
	}
	c64_page **fresh = calloc(cap, sizeof(*fresh));
	if (!fresh)
		return false;
	size_t mask = cap - 1u;
	for (size_t i = 0; i < vm->shared_index_cap; ++i) {
		c64_page *p = vm->shared_index[i];
		if (!p || p == C64_SHARED_TOMB)
			continue;
		size_t pos = shared_page_hash(p->device, p->inode, p->file_page) & mask;
		while (fresh[pos])
			pos = (pos + 1u) & mask;
		fresh[pos] = p;
	}
	free(vm->shared_index);
	vm->shared_index = fresh;
	vm->shared_index_cap = cap;
	vm->shared_index_used = vm->shared_index_count;
	return true;
}

void c64_vm_shared_index_link(c64_vm *vm, c64_page *p) {
	size_t mask = vm->shared_index_cap - 1u;
	size_t pos = shared_page_hash(p->device, p->inode, p->file_page) & mask;
	size_t first_tomb = SIZE_MAX;
	for (;;) {
		c64_page *cur = vm->shared_index[pos];
		if (!cur) {
			p->alias_next = p;
			if (first_tomb != SIZE_MAX) {
				vm->shared_index[first_tomb] = p;
			} else {
				vm->shared_index[pos] = p;
				++vm->shared_index_used;
			}
			++vm->shared_index_count;
			return;
		}
		if (cur == C64_SHARED_TOMB) {
			if (first_tomb == SIZE_MAX)
				first_tomb = pos;
		} else if (cur->device == p->device && cur->inode == p->inode &&
				cur->file_page == p->file_page) {
			p->alias_next = cur->alias_next;
			cur->alias_next = p;
			vm->has_aliased = true;
			return;
		}
		pos = (pos + 1u) & mask;
	}
}

/* Only mapped descriptors participate in alias rings. Futex pins can retain
	an unlinked descriptor after the guest mapping disappears. */
void c64_page_unlink(c64_vm *vm, c64_page *p) {
	if (p->slab_owned)
		return;
	if (p->alias_next) {
		c64_page *next = p->alias_next;
		if (next != p) {
			c64_page *prev = next;
			while (prev->alias_next != p)
				prev = prev->alias_next;
			prev->alias_next = next;
		}
		if (vm && vm->shared_index && vm->shared_index_cap) {
			size_t mask = vm->shared_index_cap - 1u;
			size_t pos = shared_page_hash(p->device, p->inode, p->file_page) & mask;
			for (;;) {
				c64_page *cur = vm->shared_index[pos];
				if (!cur)
					break;
				if (cur != C64_SHARED_TOMB && cur->device == p->device &&
					cur->inode == p->inode && cur->file_page == p->file_page) {
					if (next == p) {
						vm->shared_index[pos] = C64_SHARED_TOMB;
						if (vm->shared_index_count)
							--vm->shared_index_count;
					} else if (cur == p) {
						vm->shared_index[pos] = next;
					}
					break;
				}
				pos = (pos + 1u) & mask;
			}
		}
	}
	p->alias_next = nullptr;
}

void c64_vm_bump_code_epoch_kind(c64_vm *vm, uint64_t first_page, uint64_t last_page,
								bool affects_static) {
	if (affects_static) {
		while (__atomic_exchange_n(&vm->static_code_inval_lock, 1u, __ATOMIC_ACQUIRE))
			;
		uint64_t snext = __atomic_load_n(&vm->static_code_epoch, __ATOMIC_RELAXED) + 1u;
		c64_code_inval *ss = &vm->static_code_inval[snext & (C64_STATIC_INVAL_SLOTS - 1u)];
		__atomic_store_n(&ss->epoch, 0, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		__atomic_store_n(&ss->first, first_page, __ATOMIC_RELAXED);
		__atomic_store_n(&ss->last, last_page, __ATOMIC_RELAXED);
		__atomic_store_n(&ss->epoch, snext, __ATOMIC_RELEASE);
		__atomic_store_n(&vm->static_code_epoch, snext, __ATOMIC_RELEASE);
		__atomic_store_n(&vm->static_code_inval_lock, 0u, __ATOMIC_RELEASE);
	}
	while (__atomic_exchange_n(&vm->code_inval_lock, 1u, __ATOMIC_ACQUIRE))
		;
	uint64_t next = __atomic_load_n(&vm->code_epoch, __ATOMIC_RELAXED) + 1u;
	c64_code_inval *s = &vm->code_inval[next & (C64_CODE_INVAL_SLOTS - 1u)];
	__atomic_store_n(&s->epoch, 0, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&s->first, first_page, __ATOMIC_RELAXED);
	__atomic_store_n(&s->last, last_page, __ATOMIC_RELAXED);
	__atomic_store_n(&s->epoch, next, __ATOMIC_RELEASE);
	__atomic_store_n(&vm->code_epoch, next, __ATOMIC_RELEASE);
	__atomic_store_n(&vm->code_inval_lock, 0u, __ATOMIC_RELEASE);
}

void c64_vm_bump_code_epoch(c64_vm *vm, uint64_t first_page, uint64_t last_page) {
	c64_vm_bump_code_epoch_kind(vm, first_page, last_page, true);
}

void c64_vm_invalidate_all_code(c64_vm *vm) {
	while (__atomic_exchange_n(&vm->static_code_inval_lock, 1u, __ATOMIC_ACQUIRE))
		;
	uint64_t snext = __atomic_load_n(&vm->static_code_epoch, __ATOMIC_RELAXED) +
					C64_STATIC_INVAL_SLOTS + 1u;
	__atomic_store_n(&vm->static_code_epoch, snext, __ATOMIC_RELEASE);
	__atomic_store_n(&vm->static_code_inval_lock, 0u, __ATOMIC_RELEASE);
	while (__atomic_exchange_n(&vm->code_inval_lock, 1u, __ATOMIC_ACQUIRE))
		;
	uint64_t next = __atomic_load_n(&vm->code_epoch, __ATOMIC_RELAXED) +
					C64_CODE_INVAL_SLOTS + 1u;
	__atomic_store_n(&vm->code_epoch, next, __ATOMIC_RELEASE);
	__atomic_store_n(&vm->code_inval_lock, 0u, __ATOMIC_RELEASE);
}

void c64_vm_publish_write(c64_vm *vm, c64_page *page, uint64_t version) {
	c64_page *p = page;
	bool code = false, static_changed = false;
	uint64_t first = UINT64_MAX, last = 0;
	do {
		__atomic_store_n(&p->generation, version, __ATOMIC_SEQ_CST);
		if (vm->direct.generations && c64_vm_in_aperture(vm, p->number))
			__atomic_store_n(&vm->direct.generations[p->number], version, __ATOMIC_RELEASE);
		if ((p->permissions & C64_PERM_EXEC) &&
			__atomic_exchange_n(&p->translated, false, __ATOMIC_SEQ_CST)) {
			code = true;
			if (p->static_code)
				static_changed = true;
			if (p->number < first)
				first = p->number;
			if (p->number > last)
				last = p->number;
		}
		p = p->slab_owned ? nullptr : p->alias_next;
	} while (p && p != page);
	if (code)
		c64_vm_bump_code_epoch_kind(vm, first, last, static_changed);
}

alignas(64) const uint8_t c64_zero_page[C64_PAGE_SIZE];

bool c64_page_materialize(c64_vm *vm, c64_page *p) {
	if (c64_page_needs_backing(vm, p)) {
		uint8_t *buf = calloc(1, C64_PAGE_SIZE);
		if (!buf)
			return false;
		/* Mark heap ownership before the release CAS so any acquire observer
			of shared_host sees heap_data set. Only the CAS winner owns buf. */
		__atomic_store_n(&p->heap_data, true, __ATOMIC_RELAXED);
		uint8_t *empty = nullptr;
		if (!__atomic_compare_exchange_n(&p->shared_host, &empty, buf, false,
										__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			free(buf);
	}
	c64_page_mark_dirty(p);
	return true;
}

/* Release only the last reference. Merge adjacent owned file mappings, never
	a lazy heap payload, a pinned page, or a borrowed host buffer. */
void c64_pages_free(c64_page *const *pages, size_t count) {
#ifdef __linux__
	uint8_t *base = nullptr;
	size_t bytes = 0;
#endif
	c64_page_slab *cur_slab = nullptr;
	size_t slab_batch = 0;
	for (size_t i = 0; i < count; ++i) {
		c64_page *p = pages[i];
		if (!p || __atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL) != 0)
			continue;
		if (p->heap_data)
			free(p->shared_host);
#ifdef __linux__
		else if (p->shared_host && !p->external_host && !p->direct_borrowed) {
			if (bytes && (uintptr_t)p->shared_host == (uintptr_t)base + bytes) {
				bytes += C64_PAGE_SIZE;
			} else {
				if (bytes)
					munmap(base, bytes);
				base = p->shared_host;
				bytes = C64_PAGE_SIZE;
			}
		}
#endif
		if (p->slab_owned) {
			c64_page_slab *sl = p->slab;
			if (sl == cur_slab) {
				++slab_batch;
			} else {
				if (cur_slab && __atomic_sub_fetch(&cur_slab->live, slab_batch, __ATOMIC_ACQ_REL) == 0)
					free(cur_slab);
				cur_slab = sl;
				slab_batch = 1;
			}
		} else {
			free(p);
		}
	}
	if (cur_slab && __atomic_sub_fetch(&cur_slab->live, slab_batch, __ATOMIC_ACQ_REL) == 0)
		free(cur_slab);
#ifdef __linux__
	if (bytes)
		munmap(base, bytes);
#endif
}

void c64_page_free(c64_page *p) {
	c64_pages_free(&p, 1);
}

void c64_reservation_clear(c64_reservation *r) {
	if (r) {
		r->size = 0;
		r->epoch = 0;
		*r->address = 0;
	}
}

bool c64_vm_strict_fp(const c64_vm *vm) {
	static int strict_env = -1;
	int s = __atomic_load_n(&strict_env, __ATOMIC_RELAXED);
	if (s < 0) {
		const char *env = getenv("CRAFT64_STRICT_FP");
		s = (env && env[0] && env[0] != '0') ? 1 : 0;
		__atomic_store_n(&strict_env, s, __ATOMIC_RELAXED);
	}
	return s != 0 || (vm && __atomic_load_n(&vm->strict_fp_budget, __ATOMIC_RELAXED) != 0);
}
void c64_vm_mutated(c64_vm *vm) {
	if (__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE))
		__atomic_fetch_add(&vm->mutation, 1, __ATOMIC_RELAXED);
	else {
		++vm->mutation;
		c64_reservation_clear(vm->monitor);
	}
}

size_t c64_page_position(const c64_vm *vm, uint64_t number) {
	size_t first = 0, end = vm->count;
	while (first < end) {
		size_t mid = first + (end - first) / 2;
		if (vm->pages[mid]->number < number)
			first = mid + 1;
		else
			end = mid;
	}
	return first;
}

static uint64_t next_vm_id;

c64_status c64_vm_create(uint8_t va_bits, c64_vm **out) {
	if (!out)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	if (va_bits < 39 || va_bits > 52)
		return C64_ERR_ARGUMENT;
	c64_vm *vm = calloc(1, sizeof(*vm));
	if (!vm)
		return C64_ERR_NOMEM;
	vm->limit = UINT64_C(1) << va_bits;
	vm->mapping_epoch = vm->mutation = vm->code_epoch = vm->exec_map_epoch = vm->page_free_epoch =
		vm->hi_tlb_epoch = 1;
	vm->id = __atomic_fetch_add(&next_vm_id, 1, __ATOMIC_RELAXED) + 1;
	pthread_rwlock_init(&vm->lock, nullptr);
	*out = vm;
	return C64_OK;
}

void c64_vm_destroy(c64_vm *vm) {
	if (!vm)
		return;
	const c64_thunk_hooks *th = __atomic_load_n(&vm->thunk_hooks, __ATOMIC_ACQUIRE);
	if (th && th->on_vm_destroy)
		th->on_vm_destroy(vm);
	c64_direct_close(vm, false);
	c64_pages_free(vm->pages, vm->count);
	free(vm->pages);
	free(vm->shared_index);
	free(vm->libc_thunks);
	free(vm->libc_thunk_snap);
	for (c64_libc_thunk_snap *rs = vm->libc_thunk_retired; rs;) {
		c64_libc_thunk_snap *next = rs->retired_next;
		free(rs);
		rs = next;
	}
	pthread_rwlock_destroy(&vm->lock);
	free(vm);
}

c64_status c64_vm_clone(const c64_vm *source, c64_vm **out) {
	if (!out || !source)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	c64_vm *copy = calloc(1, sizeof(*copy));
	if (!copy)
		return C64_ERR_NOMEM;
	pthread_rwlock_init(&copy->lock, nullptr);
	copy->limit = source->limit;
	copy->mapping_epoch = source->mapping_epoch;
	copy->mutation = source->mutation;
	copy->code_epoch = source->code_epoch;
	copy->exec_map_epoch = source->exec_map_epoch;
	copy->page_free_epoch = 1;
	copy->hi_tlb_epoch = source->hi_tlb_epoch;
	copy->has_high_va = __atomic_load_n(&source->has_high_va, __ATOMIC_ACQUIRE);
	copy->prefer_wide_aperture = source->prefer_wide_aperture;
	copy->prefer_64g_aperture = source->prefer_64g_aperture;
	copy->thunk_hooks = __atomic_load_n(&source->thunk_hooks, __ATOMIC_ACQUIRE);
	copy->id = __atomic_fetch_add(&next_vm_id, 1, __ATOMIC_RELAXED) + 1;
	if (copy->thunk_hooks && copy->thunk_hooks->clone_thunks)
		copy->thunk_hooks->clone_thunks(source, copy);
	if (source->count) {
		copy->pages = calloc(source->count, sizeof(*copy->pages));
		if (!copy->pages)
			goto fail;
		copy->capacity = source->count;
	}
	while (copy->count < source->count) {
		c64_page *src = source->pages[copy->count];
		bool zero = src->zero_clean && !source->direct.mapping &&
					!(source->direct.alias && c64_vm_in_aperture(source, src->number));
		bool slim = zero && src->direct_only;
		c64_page *p = slim   ? calloc(1, sizeof(*p))
						: zero ? calloc(1, C64_PAGE_FULL_SIZE)
							: malloc(C64_PAGE_FULL_SIZE);
		if (!p)
			goto fail;
		memcpy(p, src, sizeof(*p));
		p->refs = 1;
		p->shared_host = nullptr;
		p->alias_next = nullptr;
		p->direct_only = slim;
		p->direct_borrowed = false;
		p->slab_owned = false;
		if (src->slab_owned)
			p->slab = nullptr;
		p->smc_tainted = src->smc_tainted;
		p->heap_data = false;
		p->anon_mmap = false;
		p->private_file = false;
		p->zero_clean = zero;
		p->shm_base = 0;
		p->generation = c64_page_version(source, src);
		if (!zero) {
			const uint8_t *src_data = c64_page_data(source, src);
			if (src->may_bus || src->private_file) {
				if (!c64_host_bus_copy(p->data, src_data, C64_PAGE_SIZE, src_data, C64_PAGE_SIZE,
										false, false))
					memset(p->data, 0, C64_PAGE_SIZE);
			} else {
				memcpy(p->data, src_data, C64_PAGE_SIZE);
			}
		}
		copy->pages[copy->count++] = p;
	}
	*out = copy;
	return C64_OK;
fail:
	c64_vm_destroy(copy);
	return C64_ERR_NOMEM;
}

uint64_t c64_vm_mapping_epoch(const c64_vm *vm) {
	return vm->mapping_epoch;
}
uint64_t c64_vm_page_generation(c64_vm *vm, uint64_t address) {
	c64_vm_rdlock(vm);
	uint64_t num = address / C64_PAGE_SIZE;
	if (vm->direct.generations && vm->direct.permissions && c64_vm_in_aperture(vm, num) &&
		vm->direct.permissions[num]) {
		uint64_t generation = __atomic_load_n(&vm->direct.generations[num], __ATOMIC_ACQUIRE);
		c64_vm_rdunlock(vm);
		return generation;
	}
	c64_page *p = c64_translate_page(vm, num);
	uint64_t generation = p ? c64_page_version(vm, p) : 0;
	c64_vm_rdunlock(vm);
	return generation;
}

bool c64_vm_mark_translated_ex(c64_vm *vm, uint64_t address, uint64_t *generation_out) {
	c64_vm_rdlock(vm);
	uint64_t num = address / C64_PAGE_SIZE;
	c64_page *p = c64_translate_page(vm, num);
	bool is_static = false;
	uint64_t generation = 0;
	if (p) {
		is_static = p->static_code && !(p->permissions & C64_PERM_WRITE);
		if (!is_static || !__atomic_load_n(&p->translated, __ATOMIC_ACQUIRE))
			__atomic_store_n(&p->translated, true, __ATOMIC_SEQ_CST);
		if (generation_out)
			generation = c64_page_version(vm, p);
	}
	c64_vm_rdunlock(vm);
	if (generation_out)
		*generation_out = generation;
	return is_static;
}

bool c64_vm_mark_translated(c64_vm *vm, uint64_t address) {
	return c64_vm_mark_translated_ex(vm, address, nullptr);
}

/* Segments are already in address order. Construct each page once, including
	pages containing the boundary between two disjoint byte ranges. */
c64_status c64_vm_stage_file(uint8_t va_bits, c64_byte_span file, const c64_file_segment *segments,
							size_t count, size_t page_count, c64_vm **out) {
	if (!out) return C64_ERR_ARGUMENT;
	*out = nullptr;
	c64_vm *vm;
	c64_status st = c64_vm_create(va_bits, &vm);
	if (st != C64_OK) return st;
	vm->pages = calloc(page_count, sizeof(*vm->pages));
	if (!vm->pages) goto nomem;
	vm->capacity = page_count;
	for (size_t i = 0; i < count; ++i) {
		const c64_file_segment *s = &segments[i];
		uint64_t end = s->address + s->memsz, file_end = s->address + s->filesz;
		for (uint64_t addr = s->address & ~UINT64_C(4095); addr < end; addr += C64_PAGE_SIZE) {
			uint64_t number = addr / C64_PAGE_SIZE;
			uint64_t first = addr < s->address ? s->address : addr;
			uint64_t last = file_end < addr + C64_PAGE_SIZE ? file_end : addr + C64_PAGE_SIZE;
			bool has_data = first < last;
			c64_page *p = vm->count ? vm->pages[vm->count - 1] : nullptr;
			if (!p || p->number != number) {
				if (vm->count >= page_count || number >= vm->limit / C64_PAGE_SIZE) {
					c64_vm_destroy(vm);
					return C64_ERR_FORMAT;
				}
				p = calloc(1, has_data ? C64_PAGE_FULL_SIZE : sizeof(*p));
				if (!p) goto nomem;
				p->refs = 1;
				p->number = number;
				if (!has_data) {
					p->direct_only = true;
					p->zero_clean = true;
				}
				vm->pages[vm->count++] = p;
			} else if (has_data && p->direct_only) {
				c64_page *full = calloc(1, C64_PAGE_FULL_SIZE);
				if (!full) goto nomem;
				*full = *p;
				full->direct_only = false;
				full->zero_clean = false;
				free(p);
				p = full;
				vm->pages[vm->count - 1] = p;
			}
			p->permissions |= s->permissions;
			if (has_data)
				memcpy(p->data + (first - addr), file.data + s->offset + (first - s->address),
						(size_t)(last - first));
		}
	}
	for (size_t i = 0; i < vm->count; ++i) {
		c64_page *p = vm->pages[i];
		p->static_code = (p->permissions & C64_PERM_EXEC) && !(p->permissions & C64_PERM_WRITE);
	}
	if (vm->count)
		c64_vm_note_page_num(vm, vm->pages[vm->count - 1]->number);
	*out = vm;
	return C64_OK;
nomem:
	c64_vm_destroy(vm);
	return C64_ERR_NOMEM;
}
