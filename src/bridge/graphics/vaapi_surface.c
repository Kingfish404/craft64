#include "bridge/graphics/vaapi.h"
#include <limits.h>
#include <unistd.h>

enum {
	ATTR_MEMORY = 6, ATTR_EXTERNAL = 7, ATTR_MODIFIERS = 9,
	VALUE_INTEGER = 1, VALUE_FLOAT = 2, VALUE_POINTER = 3,
	DRM_PRIME = 0x20000000, DRM_PRIME_2 = 0x40000000,
	MAX_OBJECTS = 4, MAX_ATTRS = 256
};

typedef struct {
	unsigned type, flags, value_type;
	union {
		int32_t i;
		float real;
		void *ptr;
	} value;
} surface_attr;

typedef struct {
	uint32_t fourcc, width, height, num_objects;
	struct {
		int fd;
		uint32_t size;
		uint64_t modifier;
	} objects[MAX_OBJECTS];
	uint32_t num_layers;
	struct {
		uint32_t format, planes, index[4], offset[4], pitch[4];
	} layers[4];
} prime_descriptor;

typedef struct {
	uint32_t format, width, height, data_size, num_planes;
	uint32_t pitches[4], offsets[4];
	uintptr_t *buffers;
	uint32_t num_buffers, flags;
	void *private_data;
} external_buffers;

typedef struct {
	uint32_t count;
	uint64_t *values;
} modifier_list;

typedef struct {
	int32_t status;
	uint32_t start, end, type, count, reserved[3];
} decode_error;

static_assert(sizeof(surface_attr) == 24 && offsetof(surface_attr, value) == 16);
static_assert(sizeof(prime_descriptor) == 312 && offsetof(prime_descriptor, layers) == 84);
static_assert(sizeof(external_buffers) == 80 && offsetof(external_buffers, buffers) == 56);
static_assert(sizeof(modifier_list) == 16 && sizeof(decode_error) == 32);

int c64_va_query_surface_attributes(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	unsigned cap = 0;
	if (!c64_va_output(f, x[3], sizeof(cap)) ||
		(x[2] && (!c64_va_read(f, x[3], &cap, sizeof(cap)) || cap > VA_MAX_ITEMS)))
		return VA_BAD_ARGUMENT;
	surface_attr *attrs = cap ? calloc(cap, sizeof(*attrs)) : nullptr;
	if (cap && !attrs)
		return VA_NO_MEMORY;
	unsigned n = cap;
	int (*fn)(void *, uint32_t, surface_attr *, unsigned *);
	memcpy(&fn, &symbol, sizeof(fn));
	int rc = fn(d->host, (uint32_t)x[1], attrs, &n);
	if (!c64_va_write(f, x[3], &n, sizeof(n)))
		rc = VA_BAD_ARGUMENT;
	if (!rc && attrs) {
		if (n > cap)
			rc = VA_BAD_ARGUMENT;
		for (unsigned i = 0; !rc && i < n; ++i)
			if (attrs[i].value_type >= VALUE_POINTER)
				attrs[i].value.ptr = nullptr;
		if (!rc && !c64_va_write(f, x[2], attrs, n * sizeof(*attrs)))
			rc = VA_BAD_ARGUMENT;
	}
	free(attrs);
	return rc;
}

static bool valid_prime(const prime_descriptor *desc) {
	if (!desc->num_objects || desc->num_objects > MAX_OBJECTS || desc->num_layers > 4)
		return false;
	for (unsigned i = 0; i < desc->num_layers; ++i) {
		if (desc->layers[i].planes > 4)
			return false;
		for (unsigned j = 0; j < desc->layers[i].planes; ++j)
			if (desc->layers[i].index[j] >= desc->num_objects)
				return false;
	}
	return true;
}

typedef struct {
	prime_descriptor *objects;
	external_buffers legacy;
	uintptr_t *handles;
	modifier_list mods;
	uint64_t *modifiers;
	int *fds;
	size_t used;
} imports;

static int import_buffers(c64_native_frame *f, imports *in, surface_attr *attr, unsigned memory,
							unsigned surfaces) {
	uint64_t addr = (uintptr_t)attr->value.ptr;
	if (memory == DRM_PRIME_2) {
		in->objects = calloc(surfaces, sizeof(*in->objects));
		in->fds = calloc(surfaces, MAX_OBJECTS * sizeof(*in->fds));
		if (!in->objects || !in->fds)
			return VA_NO_MEMORY;
		if (!c64_va_read(f, addr, in->objects, surfaces * sizeof(*in->objects)))
			return VA_BAD_ARGUMENT;
		for (unsigned i = 0; i < surfaces; ++i) {
			prime_descriptor *desc = &in->objects[i];
			if (!valid_prime(desc))
				return VA_BAD_ARGUMENT;
			for (unsigned j = 0; j < desc->num_objects; ++j) {
				int fd = c64_thunk_dup_guest_fd(desc->objects[j].fd);
				if (fd < 0)
					return VA_BAD_ARGUMENT;
				in->fds[in->used++] = fd;
				desc->objects[j].fd = fd;
			}
		}
		attr->value.ptr = in->objects;
	} else if (memory == DRM_PRIME) {
		external_buffers *ext = &in->legacy;
		if (!c64_va_read(f, addr, ext, sizeof(*ext)) || ext->num_planes > 4 ||
			ext->num_buffers != surfaces || ext->private_data)
			return VA_BAD_ARGUMENT;
		in->handles = calloc(surfaces, sizeof(*in->handles));
		in->fds = calloc(surfaces, sizeof(*in->fds));
		if (!in->handles || !in->fds)
			return VA_NO_MEMORY;
		if (!c64_va_read(f, (uintptr_t)ext->buffers, in->handles, surfaces * sizeof(*in->handles)))
			return VA_BAD_ARGUMENT;
		for (unsigned i = 0; i < surfaces; ++i) {
			if (in->handles[i] > INT_MAX)
				return VA_BAD_ARGUMENT;
			int fd = c64_thunk_dup_guest_fd((int)in->handles[i]);
			if (fd < 0)
				return VA_BAD_ARGUMENT;
			in->fds[in->used++] = fd;
			in->handles[i] = (uintptr_t)fd;
		}
		ext->buffers = in->handles;
		attr->value.ptr = ext;
	} else
		return VA_UNSUPPORTED_MEMORY;
	return 0;
}

static int translate_attrs(c64_native_frame *f, surface_attr *attrs, unsigned n, unsigned surfaces,
							imports *in) {
	unsigned memory = 0;
	surface_attr *ext = nullptr;
	for (unsigned i = 0; i < n; ++i) {
		surface_attr *a = &attrs[i];
		if (a->type == ATTR_EXTERNAL) {
			if (ext || a->value_type != VALUE_POINTER)
				return VA_BAD_ARGUMENT;
			ext = a;
		} else if (a->type == ATTR_MODIFIERS) {
			if (in->modifiers || a->value_type != VALUE_POINTER ||
				!c64_va_read(f, (uintptr_t)a->value.ptr, &in->mods, sizeof(in->mods)) ||
				!in->mods.count || in->mods.count > VA_MAX_ITEMS)
				return VA_BAD_ARGUMENT;
			size_t bytes = in->mods.count * sizeof(*in->modifiers);
			in->modifiers = malloc(bytes);
			if (!in->modifiers)
				return VA_NO_MEMORY;
			if (!c64_va_read(f, (uintptr_t)in->mods.values, in->modifiers, bytes))
				return VA_BAD_ARGUMENT;
			in->mods.values = in->modifiers;
			a->value.ptr = &in->mods;
		} else if (a->type == ATTR_MEMORY) {
			if (memory || a->value_type != VALUE_INTEGER || !a->value.i)
				return VA_BAD_ARGUMENT;
			memory = (unsigned)a->value.i;
		} else if (a->value_type != VALUE_INTEGER && a->value_type != VALUE_FLOAT)
			return VA_UNSUPPORTED_ATTRIBUTE;
	}
	return ext ? import_buffers(f, in, ext, memory, surfaces) : 0;
}

int c64_va_create_surfaces(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	unsigned count = (unsigned)x[5], n = (unsigned)x[7];
	surface_attr attrs[MAX_ATTRS];
	if (!count || count > VA_MAX_ITEMS || n > MAX_ATTRS ||
		!c64_va_output(f, x[4], count * sizeof(uint32_t)) ||
		!c64_va_read(f, x[6], attrs, n * sizeof(*attrs)))
		return VA_BAD_ARGUMENT;
	uint32_t *ids = calloc(count, sizeof(*ids));
	if (!ids)
		return VA_NO_MEMORY;
	imports in = {0};
	int rc = translate_attrs(f, attrs, n, count, &in);
	if (!rc) {
		int (*fn)(void *, unsigned, unsigned, unsigned, uint32_t *, unsigned, surface_attr *, unsigned);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, (unsigned)x[1], (unsigned)x[2], (unsigned)x[3], ids, count,
				n ? attrs : nullptr, n);
		if (!rc && !c64_va_write(f, x[4], ids, count * sizeof(*ids))) {
			if (c64_va_api.destroy_surfaces)
				(void)c64_va_api.destroy_surfaces(d->host, ids, (int)count);
			rc = VA_BAD_ARGUMENT;
		}
	}
	while (in.used)
		close(in.fds[--in.used]);
	free(in.fds);
	free(in.objects);
	free(in.handles);
	free(in.modifiers);
	free(ids);
	return rc;
}

int c64_va_export_surface(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	unsigned memory = (unsigned)x[2];
	bool legacy = memory == DRM_PRIME;
	if (!legacy && memory != DRM_PRIME_2)
		return VA_UNSUPPORTED_MEMORY;
	prime_descriptor prime = {0};
	external_buffers ext = {0};
	uintptr_t handle = UINTPTR_MAX;
	uint64_t guest_handles = 0;
	for (unsigned i = 0; i < MAX_OBJECTS; ++i)
		prime.objects[i].fd = -1;
	if (legacy) {
		if (!c64_va_read(f, x[4], &ext, sizeof(ext)))
			return VA_BAD_ARGUMENT;
		guest_handles = (uintptr_t)ext.buffers;
		if (!c64_va_output(f, guest_handles, sizeof(handle)))
			return VA_BAD_ARGUMENT;
		ext = (external_buffers){.buffers = &handle, .num_buffers = 1};
	}
	size_t bytes = legacy ? sizeof(ext) : sizeof(prime);
	if (!c64_va_output(f, x[4], bytes))
		return VA_BAD_ARGUMENT;
	int (*fn)(void *, uint32_t, uint32_t, uint32_t, void *);
	memcpy(&fn, &symbol, sizeof(fn));
	void *out = legacy ? (void *)&ext : (void *)&prime;
	int rc = fn(d->host, (uint32_t)x[1], memory, (uint32_t)x[3], out);
	if (rc)
		return rc;
	if (legacy) {
		if (ext.num_buffers != 1 || ext.buffers != &handle || handle > INT_MAX) {
			if (handle <= INT_MAX)
				close((int)handle);
			return VA_FAILED;
		}
		prime.num_objects = 1;
		prime.objects[0].fd = (int)handle;
		ext.buffers = (uintptr_t *)(uintptr_t)guest_handles;
		ext.private_data = nullptr;
	}
	unsigned installed = 0;
	if (!valid_prime(&prime))
		rc = VA_FAILED;
	while (!rc && installed < prime.num_objects) {
		int *fd = &prime.objects[installed].fd;
		*fd = c64_thunk_install_host_fd(*fd);
		if (*fd < 0)
			rc = VA_NO_MEMORY;
		else
			++installed;
	}
	if (!rc && legacy) {
		handle = (uintptr_t)prime.objects[0].fd;
		if (!c64_va_write(f, guest_handles, &handle, sizeof(handle)))
			rc = VA_BAD_ARGUMENT;
	}
	if (!rc && !c64_va_write(f, x[4], out, bytes))
		rc = VA_BAD_ARGUMENT;
	if (rc) {
		for (unsigned i = 0; i < prime.num_objects && i < MAX_OBJECTS; ++i) {
			int fd = prime.objects[i].fd;
			if (i < installed)
				(void)c64_thunk_close_guest_fd(fd);
			else if (fd >= 0)
				close(fd);
		}
	}
	return rc;
}

int c64_va_surface_error(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	if (!c64_va_output(f, x[3], sizeof(uint64_t)))
		return VA_BAD_ARGUMENT;
	int (*fn)(void *, uint32_t, int, void **);
	memcpy(&fn, &symbol, sizeof(fn));
	void *host = nullptr;
	int rc = fn(d->host, (uint32_t)x[1], (int)x[2], &host);
	if (rc)
		return rc;
	uint64_t guest = 0;
	if (host) {
		const decode_error *errors = host;
		size_t n = 0;
		while (n < VA_MAX_ITEMS && errors[n].status != -1)
			++n;
		if (n == VA_MAX_ITEMS)
			return VA_FAILED;
		size_t bytes = (n + 1) * sizeof(*errors);
		size_t padded = (bytes + C64_PAGE_SIZE - 1) & ~(size_t)(C64_PAGE_SIZE - 1);
		void *copy = aligned_alloc(C64_PAGE_SIZE, padded);
		if (!copy)
			return VA_NO_MEMORY;
		memset(copy, 0, padded);
		memcpy(copy, errors, n * sizeof(*errors));
		((decode_error *)copy)[n].status = -1;
		size_t mapped = 0;
		if (c64_thunk_vm_map_host(f->vm, copy, padded, C64_PERM_READ, &guest, &mapped) != C64_OK) {
			free(copy);
			return VA_NO_MEMORY;
		}
		pthread_mutex_lock(&d->lock);
		void *previous = d->errors;
		uint64_t old_va = d->error_va;
		size_t old_bytes = d->error_bytes;
		d->errors = copy;
		d->error_va = guest;
		d->error_bytes = mapped;
		pthread_mutex_unlock(&d->lock);
		if (previous) {
			(void)c64_thunk_vm_unmap_host(f->vm, old_va, old_bytes);
			free(previous);
		}
	}
	return c64_va_write(f, x[3], &guest, sizeof(guest)) ? 0 : VA_BAD_ARGUMENT;
}
