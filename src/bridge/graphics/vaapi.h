#ifndef C64_GRAPHICS_VAAPI_H
#define C64_GRAPHICS_VAAPI_H
#include "bridge/graphics/internal.h"

/* libva.so.2 LP64. VAStatus is int, object IDs are uint32_t and only
	VADisplay is opaque. Never pass a guest display token to a host driver. */
enum {
	VA_FAILED = 1,
	VA_NO_MEMORY = 2,
	VA_BAD_DISPLAY = 3,
	VA_BAD_BUFFER = 7,
	VA_UNSUPPORTED_ATTRIBUTE = 10,
	VA_UNSUPPORTED_BUFFER = 15,
	VA_BAD_ARGUMENT = 18,
	VA_BUSY = 0x22,
	VA_UNSUPPORTED_MEMORY = 0x24,
	VA_MAX_ITEMS = 65536
};

typedef struct {
	uint32_t fourcc, byte_order, bits_per_pixel, depth;
	uint32_t red_mask, green_mask, blue_mask, alpha_mask, reserved[4];
} c64_va_image_format;

typedef struct c64_va_buffer c64_va_buffer;
typedef struct c64_va_display {
	uint64_t vm_id, token;
	void *host;
	int fd;
	unsigned users;
	pthread_mutex_t lock;
	c64_va_buffer *buffers;
	void *errors;
	uint64_t error_va;
	size_t error_bytes;
	struct c64_va_display *next;
} c64_va_display;

typedef struct {
	int (*terminate)(void *);
	int (*profiles)(void *);
	int (*entries)(void *);
	int (*attributes)(void *);
	int (*formats)(void *);
	int (*unmap)(void *, uint32_t);
	int (*destroy_buffer)(void *, uint32_t);
	int (*destroy_image)(void *, uint32_t);
	int (*destroy_surfaces)(void *, uint32_t *, int);
} c64_va_helpers;
extern c64_va_helpers c64_va_api;

static inline bool c64_va_read(c64_native_frame *f, uint64_t addr, void *data, size_t n) {
	return !n || (addr && c64_vm_read(f->vm, addr, data, n, nullptr) == C64_OK);
}

static inline bool c64_va_output(c64_native_frame *f, uint64_t addr, size_t n) {
	return addr && c64_vm_probe(f->vm, addr, n, C64_ACCESS_WRITE, 1, nullptr) == C64_OK;
}

static inline bool c64_va_write(c64_native_frame *f, uint64_t addr, const void *data, size_t n) {
	return !n || (addr && c64_vm_write(f->vm, addr, data, n, nullptr) == C64_OK);
}

typedef int c64_va_method(c64_native_frame *, c64_va_display *, void *);
c64_va_method c64_va_create_buffer, c64_va_set_elements, c64_va_map, c64_va_unmap;
c64_va_method c64_va_destroy_buffer, c64_va_buffer_info, c64_va_create_image, c64_va_derive_image;
c64_va_method c64_va_destroy_image, c64_va_get_image, c64_va_put_image;
c64_va_method c64_va_create_surfaces, c64_va_query_surface_attributes, c64_va_export_surface;
c64_va_method c64_va_surface_error;
void c64_va_cleanup_buffers(c64_vm *vm, c64_va_display *d);
#endif
