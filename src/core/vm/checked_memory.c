#include "core/vm/vm.h"
#include "core/base/checked.h"
#include "core/base/endian.h"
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
	page_span span;
	if (!size || size > C64_PAGE_SIZE - address % C64_PAGE_SIZE ||
		resolve_span(vm, address, size, access, 1, nullptr, &span) != C64_OK)
		return nullptr;
	c64_page *p = span.single;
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

static c64_status read_bytes(c64_vm *vm, uint64_t address, void *out, size_t size, c64_access access,
							unsigned alignment, c64_fault *fault) {
	if (!vm || (size && !out))
		return C64_ERR_ARGUMENT;
	c64_vm_rdlock(vm);
	if (!vm->remote && vm->direct.mapping && vm->direct.permissions && size &&
		(unsigned)access <= C64_ACCESS_READ && c64_is_power_of_two(alignment) &&
		address % alignment == 0 && address < C64_APERTURE && size <= C64_APERTURE - address) {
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
			memcpy(out, (const void *)(vm->direct.bias + address), size);
			c64_vm_rdunlock(vm);
			return C64_OK;
		}
	}
	page_span span;
	c64_status st = resolve_span(vm, address, size, access, alignment, fault, &span);
	if (st != C64_OK) {
		c64_vm_rdunlock(vm);
		return st;
	}
	uint8_t *dst = out;
	for (size_t i = 0; i < span.count; ++i) {
		size_t n = chunk(address, size);
		c64_page *p = span.pages[i];
		memcpy(dst, c64_page_data(vm, p) + address % C64_PAGE_SIZE, n);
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
	/* A data write does not change the page array. Concurrent writers to the
		same bytes are a guest data race. Versions are published atomically. */
	c64_vm_rdlock(vm);
	if (!vm->remote && vm->direct.mapping && vm->direct.permissions && size &&
		address < C64_APERTURE && size <= C64_APERTURE - address) {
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
			memcpy((void *)(vm->direct.bias + address), data, size);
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
	c64_vm_mutated(vm);
	uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
	const uint8_t *src = data;
	for (size_t i = 0; i < span.count; ++i) {
		c64_page *p = span.pages[i];
		size_t n = chunk(address, size);
		memcpy(c64_page_data(vm, p) + address % C64_PAGE_SIZE, src, n);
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
	/* Aligned instructions occupy exactly one page. While the execution
		gate holds the mapping stable, check the same Direct-VA permissions
		as read_bytes without the variable-length probe and lock round trip. */
	const unsigned mask = C64_PERM_READ | C64_PERM_EXEC;
	if (vm && c64_vm_gate_held && !vm->remote && vm->direct.mapping && vm->direct.permissions &&
		!(address & 3u) && address < C64_APERTURE &&
		(vm->direct.permissions[address / C64_PAGE_SIZE] & mask) == mask) {
		*word = c64_load_le32((const uint8_t *)(vm->direct.bias + address));
		return C64_OK;
	}
	uint8_t bytes[4];
	c64_status st = read_bytes(vm, address, bytes, sizeof(bytes), C64_ACCESS_FETCH, 4, fault);
	if (st == C64_OK)
		*word = c64_load_le32(bytes);
	return st;
}
