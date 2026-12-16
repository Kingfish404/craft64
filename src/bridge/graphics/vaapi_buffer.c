#include "bridge/graphics/vaapi.h"

typedef struct {
	uint32_t id;
	c64_va_image_format format;
	uint32_t buffer;
	uint16_t width, height;
	uint32_t data_size, num_planes, pitches[3], offsets[3];
	int32_t palette_entries, entry_bytes;
	int8_t component_order[4];
	uint32_t reserved[4];
} va_image;
static_assert(sizeof(va_image) == 120 && offsetof(va_image, buffer) == 52);
static_assert(offsetof(va_image, data_size) == 60);

struct c64_va_buffer {
	uint32_t id, image;
	unsigned size, count, capacity;
	bool from_image, busy;
	void *host, *mirror;
	uint64_t guest;
	size_t mapped;
	c64_va_buffer *next;
};

static void remember(c64_va_display *d, c64_va_buffer *b) {
	pthread_mutex_lock(&d->lock);
	b->next = d->buffers;
	d->buffers = b;
	pthread_mutex_unlock(&d->lock);
}

/* A reservation covers the driver call and gate upgrade without holding
	a mutex that another guest thread might need while inside the gate. */
static int reserve(c64_va_display *d, uint32_t id, bool by_image, c64_va_buffer **out) {
	pthread_mutex_lock(&d->lock);
	c64_va_buffer *b = d->buffers;
	while (b && !(by_image ? b->from_image && b->image == id : b->id == id))
		b = b->next;
	int rc = b ? (b->busy ? VA_BUSY : 0) : VA_BAD_BUFFER;
	if (!rc) {
		b->busy = true;
		*out = b;
	}
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static int release(c64_va_display *d, c64_va_buffer *b, int rc, bool destroy) {
	pthread_mutex_lock(&d->lock);
	if (destroy) {
		c64_va_buffer **link = &d->buffers;
		while (*link != b)
			link = &(*link)->next;
		*link = b->next;
		free(b);
	} else
		b->busy = false;
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static bool valid_size(unsigned size, unsigned count) {
	return size && count && (uint64_t)size * count <= UINT32_MAX;
}

int c64_va_create_buffer(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	unsigned type = (unsigned)x[2], size = (unsigned)x[3], n = (unsigned)x[4];
	if (!valid_size(size, n) || !c64_va_output(f, x[6], sizeof(uint32_t)))
		return VA_BAD_ARGUMENT;
	/* Flat decode buffers include streamout, HEVC subsets, context updates
		and the VVC parameter arrays. Coded output and VPP embed pointers. */
	if (type > 13 && !(type >= 56 && type <= 58) && !(type >= 62 && type <= 66))
		return VA_UNSUPPORTED_BUFFER;
	c64_va_buffer *b = calloc(1, sizeof(*b));
	if (!b)
		return VA_NO_MEMORY;
	void *owned = nullptr;
	const void *data = c64_gfx_read_buf(f, x[5], (size_t)size * n, &owned);
	if (x[5] && !data) {
		free(b);
		return VA_BAD_ARGUMENT;
	}
	int (*fn)(void *, uint32_t, unsigned, unsigned, unsigned, void *, uint32_t *);
	memcpy(&fn, &symbol, sizeof(fn));
	int rc = fn(d->host, (uint32_t)x[1], type, size, n, (void *)data, &b->id);
	free(owned);
	if (!rc && !c64_va_write(f, x[6], &b->id, sizeof(b->id))) {
		if (c64_va_api.destroy_buffer)
			(void)c64_va_api.destroy_buffer(d->host, b->id);
		rc = VA_BAD_ARGUMENT;
	}
	if (rc)
		free(b);
	else {
		b->size = size;
		b->count = b->capacity = n;
		remember(d, b);
	}
	return rc;
}

int c64_va_set_elements(c64_native_frame *f, c64_va_display *d, void *symbol) {
	c64_va_buffer *b = nullptr;
	int rc = reserve(d, (uint32_t)f->ctx->x[1], false, &b);
	if (rc)
		return rc;
	unsigned n = (unsigned)f->ctx->x[2];
	if (b->host || !n || n > b->capacity)
		return release(d, b, VA_BAD_ARGUMENT, false);
	int (*fn)(void *, uint32_t, unsigned);
	memcpy(&fn, &symbol, sizeof(fn));
	rc = fn(d->host, b->id, n);
	if (!rc)
		b->count = n;
	return release(d, b, rc, false);
}

int c64_va_buffer_info(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	unsigned type = 0, size = 0, count = 0;
	for (unsigned i = 3; i <= 5; ++i)
		if (!c64_va_output(f, x[i], sizeof(unsigned)))
			return VA_BAD_ARGUMENT;
	/* The exported libva ABI includes VAContextID before VABufferID. */
	int (*fn)(void *, uint32_t, uint32_t, unsigned *, unsigned *, unsigned *);
	memcpy(&fn, &symbol, sizeof(fn));
	int rc = fn(d->host, (uint32_t)x[1], (uint32_t)x[2], &type, &size, &count);
	if (!rc && (!c64_va_write(f, x[3], &type, sizeof(type)) ||
				!c64_va_write(f, x[4], &size, sizeof(size)) ||
				!c64_va_write(f, x[5], &count, sizeof(count))))
		return VA_BAD_ARGUMENT;
	return rc;
}

static int drop_mapping(c64_vm *vm, c64_va_display *d, c64_va_buffer *b,
						int (*unmap)(void *, uint32_t)) {
	if (!b->host)
		return VA_BAD_BUFFER;
	if (b->mapped && c64_thunk_vm_unmap_host(vm, b->guest, b->mapped) != C64_OK)
		return VA_FAILED;
	if (b->mirror) {
		memcpy(b->host, b->mirror, (size_t)b->size * b->count);
		free(b->mirror);
		b->mirror = nullptr;
	}
	b->guest = 0;
	b->mapped = 0;
	b->host = nullptr;
	return unmap(d->host, b->id);
}

int c64_va_map(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t output = f->ctx->x[2];
	if (!c64_va_output(f, output, sizeof(uint64_t)) || !c64_va_api.unmap)
		return VA_BAD_ARGUMENT;
	c64_va_buffer *b = nullptr;
	int rc = reserve(d, (uint32_t)f->ctx->x[1], false, &b);
	if (rc)
		return rc;
	if (b->host)
		return release(d, b, VA_BUSY, false);
	int (*fn)(void *, uint32_t, void **);
	memcpy(&fn, &symbol, sizeof(fn));
	void *host = nullptr;
	rc = fn(d->host, b->id, &host);
	if (rc)
		return release(d, b, rc, false);
	if (!host) {
		(void)c64_va_api.unmap(d->host, b->id);
		return release(d, b, VA_FAILED, false);
	}
	b->host = host;
	size_t bytes = (size_t)b->size * b->count;
	/* Mapping a partial page directly would expose neighboring host objects.
		Full pages (notably derived video images) can stay zero-copy. */
	if (((uintptr_t)host | bytes) & (C64_PAGE_SIZE - 1)) {
		size_t padded = (bytes + C64_PAGE_SIZE - 1) & ~(size_t)(C64_PAGE_SIZE - 1);
		b->mirror = aligned_alloc(C64_PAGE_SIZE, padded);
		if (b->mirror) {
			memcpy(b->mirror, host, bytes);
			memset((char *)b->mirror + bytes, 0, padded - bytes);
		}
		host = b->mirror;
	}
	if (!host || c64_thunk_vm_map_host(f->vm, host, bytes, C64_PERM_READ | C64_PERM_WRITE,
										&b->guest, &b->mapped) != C64_OK)
		rc = VA_NO_MEMORY;
	else if (!c64_va_write(f, output, &b->guest, sizeof(b->guest)))
		rc = VA_BAD_ARGUMENT;
	if (rc)
		(void)drop_mapping(f->vm, d, b, c64_va_api.unmap);
	return release(d, b, rc, false);
}

int c64_va_unmap(c64_native_frame *f, c64_va_display *d, void *symbol) {
	c64_va_buffer *b = nullptr;
	int rc = reserve(d, (uint32_t)f->ctx->x[1], false, &b);
	if (rc)
		return rc;
	typeof(c64_va_api.unmap) fn;
	memcpy(&fn, &symbol, sizeof(fn));
	rc = drop_mapping(f->vm, d, b, fn);
	return release(d, b, rc, false);
}

static int destroy(c64_native_frame *f, c64_va_display *d, void *symbol, bool image) {
	uint32_t id = (uint32_t)f->ctx->x[1];
	c64_va_buffer *b = nullptr;
	int rc = reserve(d, id, image, &b);
	if (rc)
		return rc;
	if (b->host)
		rc = drop_mapping(f->vm, d, b, c64_va_api.unmap);
	if (!rc) {
		int (*fn)(void *, uint32_t);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, id);
	}
	return release(d, b, rc, !rc);
}

int c64_va_destroy_buffer(c64_native_frame *f, c64_va_display *d, void *symbol) {
	return destroy(f, d, symbol, false);
}

void c64_va_cleanup_buffers(c64_vm *vm, c64_va_display *d) {
	while (d->buffers) {
		c64_va_buffer *b = d->buffers;
		d->buffers = b->next;
		if (b->host)
			(void)drop_mapping(vm, d, b, c64_va_api.unmap);
		free(b);
	}
	/* vaTerminate owns the remaining driver objects. */
}

static int make_image(c64_native_frame *f, c64_va_display *d, void *symbol, bool derive) {
	uint64_t *x = f->ctx->x;
	uint64_t out = x[derive ? 2 : 4];
	va_image image = {0};
	c64_va_image_format format;
	if (!c64_va_output(f, out, sizeof(image)) ||
		(!derive && !c64_va_read(f, x[1], &format, sizeof(format))))
		return VA_BAD_ARGUMENT;
	c64_va_buffer *b = calloc(1, sizeof(*b));
	if (!b)
		return VA_NO_MEMORY;
	int rc;
	if (derive) {
		int (*fn)(void *, uint32_t, va_image *);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, (uint32_t)x[1], &image);
	} else {
		int (*fn)(void *, c64_va_image_format *, int, int, va_image *);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, &format, (int)x[2], (int)x[3], &image);
	}
	if (!rc && (!image.data_size || !c64_va_write(f, out, &image, sizeof(image)))) {
		if (c64_va_api.destroy_image)
			(void)c64_va_api.destroy_image(d->host, image.id);
		rc = VA_BAD_ARGUMENT;
	}
	if (rc)
		free(b);
	else {
		b->from_image = true;
		b->image = image.id;
		b->id = image.buffer;
		b->size = image.data_size;
		b->count = b->capacity = 1;
		remember(d, b);
	}
	return rc;
}

int c64_va_create_image(c64_native_frame *f, c64_va_display *d, void *symbol) {
	return make_image(f, d, symbol, false);
}

int c64_va_derive_image(c64_native_frame *f, c64_va_display *d, void *symbol) {
	return make_image(f, d, symbol, true);
}

int c64_va_destroy_image(c64_native_frame *f, c64_va_display *d, void *symbol) {
	return destroy(f, d, symbol, true);
}

int c64_va_get_image(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	int (*fn)(void *, uint32_t, int, int, unsigned, unsigned, uint32_t);
	memcpy(&fn, &symbol, sizeof(fn));
	return fn(d->host, (uint32_t)x[1], (int)x[2], (int)x[3], (unsigned)x[4], (unsigned)x[5],
				(uint32_t)x[6]);
}

int c64_va_put_image(c64_native_frame *f, c64_va_display *d, void *symbol) {
	uint64_t *x = f->ctx->x;
	/* AAPCS64 places arguments 8 through 10 in 8-byte stack slots. */
	uint64_t stack[3];
	if (!c64_va_read(f, f->ctx->sp, stack, sizeof(stack)))
		return VA_BAD_ARGUMENT;
	int (*fn)(void *, uint32_t, uint32_t, int, int, unsigned, unsigned, int, int, unsigned, unsigned);
	memcpy(&fn, &symbol, sizeof(fn));
	return fn(d->host, (uint32_t)x[1], (uint32_t)x[2], (int)x[3], (int)x[4], (unsigned)x[5],
				(unsigned)x[6], (int)x[7], (int)stack[0], (unsigned)stack[1], (unsigned)stack[2]);
}
