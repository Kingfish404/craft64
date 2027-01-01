#include "core/base/checked.h"
#include "core/base/endian.h"
#include "core/host/linux/fault.h"
#include "runtime/jit/jit.h"
#include "runtime/jit/hi_tlb.h"
#include "core/vm/vm.h"
#include <string.h>

/* Generated direct stores stamp page versions from a per-call store clock.
	With one guest thread the clock is committed back so the next call and the
	single-thread exclusive monitor continue from it. Parallel guest threads
	each run a private clock and must not move the shared one backwards or
	clear another thread's monitor. Only code pages and aliased pages have
	version observers, and generated code never writes those directly: their
	versions advance through atomic checked stores and mapping stamps. */
void c64_native_commit_stores(c64_native_frame *f) {
	if (!__atomic_load_n(&f->vm->threaded, __ATOMIC_ACQUIRE) && f->vm->mutation != f->mutation) {
		f->vm->mutation = f->mutation;
		if (f->vm->monitor && f->vm->monitor->size && f->vm->monitor->epoch != f->mutation)
			c64_reservation_clear(f->vm->monitor);
	}
}

static inline uint64_t load_le_sized(const uint8_t *p, unsigned size) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	switch (size) {
	case 1:
		return p[0];
	case 2: {
		uint16_t v;
		memcpy(&v, p, sizeof(v));
		return v;
	}
	case 4: {
		uint32_t v;
		memcpy(&v, p, sizeof(v));
		return v;
	}
	default: {
		uint64_t v;
		memcpy(&v, p, sizeof(v));
		return v;
	}
	}
#else
	switch (size) {
	case 1:
		return p[0];
	case 2:
		return c64_load_le16(p);
	case 4:
		return c64_load_le32(p);
	default:
		return c64_load_le64(p);
	}
#endif
}

static inline void store_le_sized(uint8_t *p, uint64_t value, unsigned size) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	switch (size) {
	case 1:
		p[0] = (uint8_t)value;
		return;
	case 2: {
		uint16_t v = (uint16_t)value;
		memcpy(p, &v, sizeof(v));
		return;
	}
	case 4: {
		uint32_t v = (uint32_t)value;
		memcpy(p, &v, sizeof(v));
		return;
	}
	default:
		memcpy(p, &value, sizeof(value));
		return;
	}
#else
	switch (size) {
	case 1:
		p[0] = (uint8_t)value;
		return;
	case 2:
		c64_store_le16(p, (uint16_t)value);
		return;
	case 4:
		c64_store_le32(p, (uint32_t)value);
		return;
	default:
		c64_store_le64(p, value);
		return;
	}
#endif
}

static bool page_has_translated_code(const c64_page *page) {
	if (!page)
		return false;
	const c64_page *p = page;
	do {
		if ((p->permissions & C64_PERM_EXEC) && __atomic_load_n(&p->translated, __ATOMIC_ACQUIRE))
			return true;
		p = p->slab_owned ? nullptr : p->alias_next;
	} while (p && p != page);
	return false;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static uint64_t native_memory_slow(c64_native_frame *f, uint64_t address, uint64_t value,
									unsigned size, unsigned alignment, bool store, bool threaded) {
	uint64_t prev_mutation = f->mutation;
	uint8_t bytes[8] = {0};
	if (f->vm->direct.mapping && !threaded)
		c64_native_commit_stores(f);
	if (f->exact & 1u) {
		if (f->vm->direct.mapping)
			++f->direct_slow;
		else
			++f->misses;
	}
	if (alignment > 1)
		f->status = c64_vm_probe(f->vm, address, size, store ? C64_ACCESS_WRITE : C64_ACCESS_READ,
								alignment, &f->fault);
	if (f->status != C64_OK)
		return 0;
	if (store) {
		c64_store_le64(bytes, value);
		c64_page *page = c64_translate_page(f->vm, address / C64_PAGE_SIZE);
		if (page_has_translated_code(page))
			f->stop = 1;
		if ((address % C64_PAGE_SIZE) + size > C64_PAGE_SIZE) {
			page = c64_translate_page(f->vm, (address + size - 1) / C64_PAGE_SIZE);
			if (page_has_translated_code(page))
				f->stop = 1;
		}
		f->status = c64_vm_write(f->vm, address, bytes, size, &f->fault);
		if (!threaded && f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
	} else
		f->status = c64_vm_read(f->vm, address, bytes, size, &f->fault);
	f->mutation = __atomic_load_n(&f->vm->mutation, __ATOMIC_RELAXED);
	if (!store && f->reservation) {
		c64_reservation *r = (c64_reservation *)f->reservation;
		if (r->size && r->epoch == prev_mutation)
			r->epoch = f->mutation;
	}
	return c64_load_le64(bytes);
}

uint64_t c64_native_memory(c64_native_frame *f, uint64_t address, uint64_t value, uint64_t desc) {
	address = c64_vm_untag(address);
	unsigned size = (unsigned)desc & 255, alignment = (unsigned)(desc >> 8) & 255;
	bool store = (desc >> 16) != 0;
	if (!c64_is_power_of_two(size) || size > 8 || !c64_is_power_of_two(alignment) ||
		(desc >> 16) > 1) {
		f->status = C64_ERR_FORMAT;
		return 0;
	}
	bool threaded = __atomic_load_n(&f->vm->threaded, __ATOMIC_RELAXED);
	uint64_t off = address & (C64_PAGE_SIZE - 1);
	if (!(f->exact & 1u) && off + size <= C64_PAGE_SIZE && (alignment <= 1 || !(address & (alignment - 1)))) {
		uint64_t vpn = address >> 12;
		c64_page *page = c64_translate_page(f->vm, vpn);
		if (page) {
			unsigned tlb_flags = c64_hi_tlb_access(f->jit, f->vm, page, threaded);
			uint8_t *host_page = c64_page_data(f->vm, page);
			if (f->jit)
				f->hi_tlb = f->jit->hi_tlb;
			if (!store && (tlb_flags & C64_HI_READ))
				return load_le_sized(host_page + off, size);
			if (!store && (tlb_flags & C64_HI_BUS_READ)) {
				uint8_t buf[8] = {0};
				if (c64_host_bus_copy(buf, host_page + off, size, host_page + off, size, threaded,
										false))
					return load_le_sized(buf, size);
			}
			if (store && (tlb_flags & C64_HI_FAST_WRITE)) {
				store_le_sized(host_page + off, value, size);
				if (!threaded) {
					c64_reservation *r = (c64_reservation *)f->reservation;
					if (r && (r->size || *r->address))
						c64_reservation_clear(r);
				}
				return 0;
			}
			if (store && (tlb_flags & C64_HI_BUS_WRITE)) {
				uint8_t buf[8];
				c64_store_le64(buf, value);
				if (c64_host_bus_copy(host_page + off, buf, size, host_page + off, size, threaded,
										true)) {
					if (!threaded) {
						c64_reservation *r = (c64_reservation *)f->reservation;
						if (r && (r->size || *r->address))
							c64_reservation_clear(r);
					}
					return 0;
				}
			}
		}
	}
	return native_memory_slow(f, address, value, size, alignment, store, threaded);
}

uint8_t *c64_native_vector_address(c64_native_frame *f, uint64_t addr, unsigned desc) {
	addr = c64_vm_untag(addr);
	unsigned size = desc & 255;
	bool store = (desc & 256) != 0;
	bool valid = size && size <= 64 && (size < 16 ? !(size & (size - 1)) : !(size % 16));
	if (!valid || addr % C64_PAGE_SIZE > C64_PAGE_SIZE - size)
		return nullptr;
	c64_vm *vm = f->vm;
	bool allow_bus = (desc & 512) != 0 && !(f->exact & 1u) && vm->direct.mapping != nullptr;
	c64_page *p = c64_translate_page(vm, addr / C64_PAGE_SIZE);
	if (!p || (p->may_bus && !allow_bus) ||
		!(p->permissions & (store ? C64_PERM_WRITE : C64_PERM_READ)))
		return nullptr;
	if (store && (c64_page_aliased(p) || (p->permissions & C64_PERM_EXEC) ||
				!c64_page_materialize(vm, p)))
		return nullptr;
	bool threaded = !(f->exact & 1u) && __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	if (store && !threaded) {
		if (vm->direct.mapping)
			c64_native_commit_stores(f);
		if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX)
			return nullptr;
		c64_vm_mutated(vm);
		uint64_t version = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
		f->mutation = version;
		__atomic_store_n(&p->generation, version, __ATOMIC_RELAXED);
		if (vm->direct.generations && c64_vm_in_aperture(vm, p->number))
			__atomic_store_n(&vm->direct.generations[p->number], version, __ATOMIC_RELAXED);
	}
	if (!(f->exact & 1u) && f->jit && !c64_vm_in_aperture(vm, p->number)) {
		c64_hi_tlb_access(f->jit, vm, p, threaded);
		f->hi_tlb = f->jit->hi_tlb;
	}
	return c64_page_data(vm, p) + addr % C64_PAGE_SIZE;
}
