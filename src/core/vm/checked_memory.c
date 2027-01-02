#include "core/vm/vm.h"
#include "core/base/checked.h"
#include "core/base/endian.h"
#include "core/host/linux/fault.h"
#include <string.h>

static size_t chunk(uint64_t addr, size_t left) {
	size_t available = C64_PAGE_SIZE - (size_t)(addr % C64_PAGE_SIZE);
	return left < available ? left : available;
}

/* Valid for the duration of the read lock or execution gate. Single-page
	accesses use the TLB. Larger ranges walk the sorted page array once. */
typedef struct {
	c64_page *single;
	c64_page *const *pages;
	size_t count;
} page_span;

static c64_status resolve_span(c64_vm *vm, uint64_t address, size_t size, c64_access access,
								unsigned alignment, c64_fault *fault, page_span *span) {
	static const unsigned permissions[] = {C64_PERM_EXEC, C64_PERM_READ, C64_PERM_WRITE};
	if (!vm || (unsigned)access > C64_ACCESS_WRITE || !c64_is_power_of_two(alignment))
		return C64_ERR_ARGUMENT;
	address = c64_vm_untag(address);
	uint64_t addr = address;
	c64_fault_kind kind = C64_FAULT_ALIGNMENT;
	if (addr % alignment)
		goto faulted;
	span->count = 0;
	if (!size)
		return C64_OK;
	kind = C64_FAULT_UNMAPPED;
	size_t available;
	if (size <= C64_PAGE_SIZE - address % C64_PAGE_SIZE) {
		span->single = c64_translate_page(vm, address / C64_PAGE_SIZE);
		span->pages = &span->single;
		available = 1;
	} else {
		size_t pos = c64_page_position(vm, address / C64_PAGE_SIZE);
		if (pos == vm->count)
			goto faulted;
		span->pages = vm->pages + pos;
		available = vm->count - pos;
	}
	for (size_t left = size; left;) {
		if (span->count == available)
			goto faulted;
		c64_page *page = span->pages[span->count++];
		if (!page || page->number != addr / C64_PAGE_SIZE)
			goto faulted;
		if (!(page->permissions & permissions[access])) {
			kind = C64_FAULT_PROTECTION;
			goto faulted;
		}
		size_t n = chunk(addr, left);
		addr += n;
		left -= n;
	}
	return C64_OK;
faulted:
	if (fault)
		*fault = (c64_fault){{addr}, access, kind, {size}};
	if (kind == C64_FAULT_UNMAPPED)
		return C64_ERR_NOT_FOUND;
	return kind == C64_FAULT_PROTECTION ? C64_ERR_PERMISSION : C64_ERR_ALIGNMENT;
}

c64_status c64_vm_probe_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access,
								unsigned alignment, c64_fault *fault) {
	page_span span;
	return resolve_span(vm, address, size, access, alignment, fault, &span);
}

bool c64_vm_probe_bus_locked(c64_vm *vm, c64_page *page, uint64_t address, size_t size,
							c64_access access, c64_fault *fault) {
	if (!page || (!page->may_bus && !page->private_file))
		return true;
	const uint8_t *ptr = c64_page_data(vm, page) + (address % C64_PAGE_SIZE);
	if (c64_host_bus_probe(ptr))
		return true;
	if (fault)
		*fault = (c64_fault){{address}, access, C64_FAULT_BUS, {size}};
	return false;
}

c64_status c64_vm_probe(c64_vm *vm, uint64_t address, size_t size, c64_access access,
						unsigned alignment, c64_fault *fault) {
	if (!vm)
		return C64_ERR_ARGUMENT;
	c64_vm_rdlock(vm);
	c64_status st = c64_vm_probe_locked(vm, address, size, access, alignment, fault);
	c64_vm_rdunlock(vm);
	return st;
}

uint8_t *c64_vm_host_ptr_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access) {
	address = c64_vm_untag(address);
	if (!vm || !size || size > C64_PAGE_SIZE - address % C64_PAGE_SIZE)
		return nullptr;
	if (!vm->remote && vm->direct.mapping && (unsigned)access <= C64_ACCESS_WRITE) {
		uint64_t ap = c64_vm_aperture(vm);
		uint8_t req = (uint8_t)(access == C64_ACCESS_FETCH
									? (C64_PERM_EXEC | C64_PERM_READ)
									: (access == C64_ACCESS_WRITE ? C64_PERM_WRITE : C64_PERM_READ));
		uint8_t forbid = (uint8_t)(C64_PERM_MAY_BUS |
									(access == C64_ACCESS_WRITE ? C64_PERM_EXEC : 0u));
		if (address < ap && size <= ap - address && vm->direct.permissions) {
			uint8_t p = vm->direct.permissions[address >> 12];
			if ((p & (req | forbid)) == req)
				return (uint8_t *)(vm->direct.bias + address);
		} else if (address >= ap) {
			uint64_t slot = address >> C64_HI_WIN_SHIFT;
			uint8_t *whost = nullptr;
			const uint8_t *wperm = nullptr;
			if (c64_hi_win_lookup_slot(vm, slot, &whost, &wperm)) {
				uint64_t off = address - (slot << C64_HI_WIN_SHIFT);
				if ((wperm[off >> 12] & (req | forbid)) == req)
					return whost + off;
			}
		}
	}
	page_span span;
	if (resolve_span(vm, address, size, access, 1, nullptr, &span) != C64_OK)
		return nullptr;
	c64_page *p = span.single;
	if (p->may_bus || p->private_file)
		return nullptr;
	if (access == C64_ACCESS_WRITE && !c64_page_materialize(vm, p))
		return nullptr;
	return c64_page_data(vm, p) + address % C64_PAGE_SIZE;
}

uint8_t *c64_vm_host_ptr(c64_vm *vm, uint64_t address, size_t size, c64_access access) {
	if (!vm) return nullptr;
	c64_vm_rdlock(vm);
	uint8_t *ptr = c64_vm_host_ptr_locked(vm, address, size, access);
	c64_vm_rdunlock(vm);
	return ptr;
}

static void guest_copy_from(void *dst, const void *src, size_t n, bool threaded) {
	if (threaded && (n == 1 || n == 2 || n == 4 || n == 8) && (((uintptr_t)src & (n - 1u)) == 0)) {
		if (n == 1) {
			uint8_t v = __atomic_load_n((const uint8_t *)src, __ATOMIC_RELAXED);
			memcpy(dst, &v, 1);
		} else if (n == 2) {
			uint16_t v = __atomic_load_n((const uint16_t *)src, __ATOMIC_RELAXED);
			memcpy(dst, &v, 2);
		} else if (n == 4) {
			uint32_t v = __atomic_load_n((const uint32_t *)src, __ATOMIC_RELAXED);
			memcpy(dst, &v, 4);
		} else {
			uint64_t v = __atomic_load_n((const uint64_t *)src, __ATOMIC_RELAXED);
			memcpy(dst, &v, 8);
		}
		return;
	}
	memcpy(dst, src, n);
}

static void guest_copy_to(void *dst, const void *src, size_t n, bool threaded) {
	if (threaded && (n == 1 || n == 2 || n == 4 || n == 8) && (((uintptr_t)dst & (n - 1u)) == 0)) {
		if (n == 1) {
			uint8_t v;
			memcpy(&v, src, 1);
			__atomic_store_n((uint8_t *)dst, v, __ATOMIC_RELAXED);
		} else if (n == 2) {
			uint16_t v;
			memcpy(&v, src, 2);
			__atomic_store_n((uint16_t *)dst, v, __ATOMIC_RELAXED);
		} else if (n == 4) {
			uint32_t v;
			memcpy(&v, src, 4);
			__atomic_store_n((uint32_t *)dst, v, __ATOMIC_RELAXED);
		} else {
			uint64_t v;
			memcpy(&v, src, 8);
			__atomic_store_n((uint64_t *)dst, v, __ATOMIC_RELAXED);
		}
		return;
	}
	memcpy(dst, src, n);
}

static c64_status read_bytes(c64_vm *vm, uint64_t address, void *out, size_t size, c64_access access,
							unsigned alignment, c64_fault *fault) {
	if (!vm || (size && !out))
		return C64_ERR_ARGUMENT;
	address = c64_vm_untag(address);
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	c64_vm_rdlock(vm);
	uint64_t ap = c64_vm_aperture(vm);
	if (!vm->remote && vm->direct.mapping && vm->direct.permissions && size &&
		(unsigned)access <= C64_ACCESS_READ && c64_is_power_of_two(alignment) &&
		address % alignment == 0 && address < ap && size <= ap - address) {
		const uint8_t *perm = vm->direct.permissions;
		uint8_t mask = (uint8_t)(access == C64_ACCESS_FETCH ? (C64_PERM_EXEC | C64_PERM_READ)
															: C64_PERM_READ);
		uint64_t first = address >> 12, last = (address + size - 1) >> 12;
		bool ok = true;
		for (uint64_t pg = first; pg <= last; ++pg) {
			if ((perm[pg] & mask) != mask) {
				ok = false;
				break;
			}
		}
		if (ok) {
			guest_copy_from(out, (const void *)(vm->direct.bias + address), size, threaded);
			c64_vm_rdunlock(vm);
			return C64_OK;
		}
	} else if (!vm->remote && vm->direct.mapping && size && (unsigned)access <= C64_ACCESS_READ &&
				c64_is_power_of_two(alignment) && address % alignment == 0 && address >= ap &&
				size <= UINT64_MAX - address) {
		uint64_t slot = address >> C64_HI_WIN_SHIFT;
		if (((address + size - 1u) >> C64_HI_WIN_SHIFT) == slot) {
			uint8_t *whost = nullptr;
			const uint8_t *wperm = nullptr;
			if (c64_hi_win_lookup_slot(vm, slot, &whost, &wperm)) {
				uint8_t mask = (uint8_t)(access == C64_ACCESS_FETCH
											? (C64_PERM_EXEC | C64_PERM_READ)
											: C64_PERM_READ);
				uint8_t check = (uint8_t)(mask | C64_PERM_MAY_BUS);
				uint64_t off = address - (slot << C64_HI_WIN_SHIFT);
				uint64_t first = off >> 12, last = (off + size - 1u) >> 12;
				bool ok = true;
				for (uint64_t pg = first; pg <= last; ++pg) {
					if ((wperm[pg] & check) != mask) {
						ok = false;
						break;
					}
				}
				if (ok) {
					guest_copy_from(out, whost + off, size, threaded);
					c64_vm_rdunlock(vm);
					return C64_OK;
				}
			}
		}
	}
	page_span span;
	c64_status st = resolve_span(vm, address, size, access, alignment, fault, &span);
	if (st != C64_OK) {
		c64_vm_rdunlock(vm);
		return st;
	}
	size_t orig_size = size;
	uint8_t *dst = out;
	for (size_t i = 0; i < span.count; ++i) {
		size_t n = chunk(address, size);
		c64_page *p = span.pages[i];
		const uint8_t *src = c64_page_data(vm, p) + address % C64_PAGE_SIZE;
		if (p->may_bus || p->private_file) {
			if (!c64_host_bus_copy(dst, src, n, src, n, threaded, false)) {
				if (fault)
					*fault = (c64_fault){{address}, access, C64_FAULT_BUS, {orig_size}};
				c64_vm_rdunlock(vm);
				return C64_ERR_BUS;
			}
		} else {
			guest_copy_from(dst, src, n, threaded);
		}
		dst += n;
		address += n;
		size -= n;
	}
	c64_vm_rdunlock(vm);
	return C64_OK;
}

c64_status c64_vm_read(c64_vm *vm, uint64_t address, void *out, size_t size, c64_fault *fault) {
	return read_bytes(vm, address, out, size, C64_ACCESS_READ, 1, fault);
}

c64_status c64_vm_write(c64_vm *vm, uint64_t address, const void *data, size_t size, c64_fault *fault) {
	if (!vm || (size && !data))
		return C64_ERR_ARGUMENT;
	address = c64_vm_untag(address);
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	/* A data write does not change the page array. Concurrent writers to the
		same bytes are a guest data race. Versions are published atomically. */
	c64_vm_rdlock(vm);
	uint64_t ap = c64_vm_aperture(vm);
	if (!vm->remote && vm->direct.mapping && vm->direct.permissions && size &&
		address < ap && size <= ap - address) {
		const uint8_t *perm = vm->direct.permissions;
		uint64_t first = address >> 12, last = (address + size - 1) >> 12;
		bool ok = true;
		for (uint64_t pg = first; pg <= last; ++pg) {
			if ((perm[pg] & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE) {
				ok = false;
				break;
			}
		}
		if (ok && vm->has_aliased) {
			size_t pos = c64_page_position(vm, first);
			for (uint64_t pg = first; pg <= last; ++pg, ++pos) {
				if (pos >= vm->count || vm->pages[pos]->number != pg ||
					c64_page_aliased(vm->pages[pos])) {
					ok = false;
					break;
				}
			}
		}
		if (ok) {
			if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX) {
				c64_vm_rdunlock(vm);
				return C64_ERR_OVERFLOW;
			}
			c64_vm_mutated(vm);
			uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
			guest_copy_to((void *)(vm->direct.bias + address), data, size, threaded);
			if (vm->direct.generations) {
				for (uint64_t pg = first; pg <= last; ++pg)
					__atomic_store_n(&vm->direct.generations[pg], mut, __ATOMIC_RELEASE);
			}
			c64_vm_rdunlock(vm);
			return C64_OK;
		}
	}
	page_span span;
	c64_status st = resolve_span(vm, address, size, C64_ACCESS_WRITE, 1, fault, &span);
	if (st != C64_OK || !size) {
		c64_vm_rdunlock(vm);
		return st;
	}
	if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX) {
		c64_vm_rdunlock(vm);
		return C64_ERR_OVERFLOW;
	}
	/* Allocation failure on the last page must not commit a prefix or
		invalidate a reservation. Allocate before publishing the mutation. */
	for (size_t i = 0; i < span.count; ++i)
		if (!c64_page_materialize(vm, span.pages[i])) {
			c64_vm_rdunlock(vm);
			return C64_ERR_NOMEM;
		}
	size_t orig_size = size;
	c64_vm_mutated(vm);
	uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
	const uint8_t *src = data;
	for (size_t i = 0; i < span.count; ++i) {
		c64_page *p = span.pages[i];
		size_t n = chunk(address, size);
		uint8_t *dst = c64_page_data(vm, p) + address % C64_PAGE_SIZE;
		if (p->may_bus || p->private_file) {
			if (!c64_host_bus_copy(dst, src, n, dst, n, threaded, true)) {
				if (fault)
					*fault = (c64_fault){{address}, C64_ACCESS_WRITE, C64_FAULT_BUS, {orig_size}};
				c64_vm_rdunlock(vm);
				return C64_ERR_BUS;
			}
		} else {
			guest_copy_to(dst, src, n, threaded);
		}
		c64_vm_publish_write(vm, p, mut);
		src += n;
		address += n;
		size -= n;
	}
	c64_vm_rdunlock(vm);
	return C64_OK;
}

c64_status c64_vm_fetch(c64_vm *vm, uint64_t address, uint32_t *word, c64_fault *fault) {
	if (!word)
		return C64_ERR_ARGUMENT;
	address = c64_vm_untag(address);
	/* Aligned instructions occupy exactly one page. While the execution
		gate holds the mapping stable, check the same Direct-VA permissions
		as read_bytes without the variable-length probe and lock round trip. */
	const unsigned mask = C64_PERM_READ | C64_PERM_EXEC;
	if (vm && c64_vm_gate_held && !vm->remote && vm->direct.mapping && !(address & 3u)) {
		uint64_t ap = c64_vm_aperture(vm);
		bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
		if (address < ap && vm->direct.permissions) {
			uint8_t perm = threaded
								? __atomic_load_n(&vm->direct.permissions[address / C64_PAGE_SIZE],
												__ATOMIC_ACQUIRE)
								: vm->direct.permissions[address / C64_PAGE_SIZE];
			if ((perm & (mask | C64_PERM_MAY_BUS)) == mask) {
				if (threaded)
					*word = __atomic_load_n((const uint32_t *)(vm->direct.bias + address),
											__ATOMIC_RELAXED);
				else
					*word = c64_load_le32((const uint8_t *)(vm->direct.bias + address));
				return C64_OK;
			}
		} else if (address >= ap) {
			uint64_t slot = address >> C64_HI_WIN_SHIFT;
			uint8_t *whost = nullptr;
			const uint8_t *wperm = nullptr;
			if (c64_hi_win_lookup_slot(vm, slot, &whost, &wperm)) {
				uint64_t off = address - (slot << C64_HI_WIN_SHIFT);
				uint8_t perm = threaded ? __atomic_load_n(&wperm[off >> 12], __ATOMIC_ACQUIRE)
										: wperm[off >> 12];
				if ((perm & (mask | C64_PERM_MAY_BUS)) == mask) {
					if (threaded)
						*word = __atomic_load_n((const uint32_t *)(const void *)(whost + off),
												__ATOMIC_RELAXED);
					else
						*word = c64_load_le32(whost + off);
					return C64_OK;
				}
			}
		}
	}
	uint8_t bytes[4];
	c64_status st = read_bytes(vm, address, bytes, sizeof(bytes), C64_ACCESS_FETCH, 4, fault);
	if (st == C64_OK)
		*word = c64_load_le32(bytes);
	return st;
}
