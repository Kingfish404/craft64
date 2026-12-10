#define _GNU_SOURCE
#include "loader/graphics/internal.h"

/* --- GLES Pixel Size Calculator & High-VA Bounce Marshallers --- */

static size_t gl_bytes_per_pixel(uint32_t format, uint32_t type) {
	switch (type) {
	case C64_GL_UNSIGNED_SHORT_5_6_5:
	case C64_GL_UNSIGNED_SHORT_4_4_4_4:
	case C64_GL_UNSIGNED_SHORT_5_5_5_1:
		return 2;
	case C64_GL_UNSIGNED_INT_2_10_10_10_REV:
	case C64_GL_UNSIGNED_INT_24_8:
	case C64_GL_UNSIGNED_INT_10F_11F_11F_REV:
	case C64_GL_UNSIGNED_INT_5_9_9_9_REV:
		return 4;
	case C64_GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
		return 8;
	default:
		break;
	}
	size_t comps = 4;
	switch (format) {
	case C64_GL_RED:
	case C64_GL_RED_INTEGER:
	case C64_GL_ALPHA:
	case C64_GL_LUMINANCE:
	case C64_GL_DEPTH_COMPONENT:
		comps = 1;
		break;
	case C64_GL_RG:
	case C64_GL_RG_INTEGER:
	case C64_GL_LUMINANCE_ALPHA:
	case C64_GL_DEPTH_STENCIL:
		comps = 2;
		break;
	case C64_GL_RGB:
	case C64_GL_RGB_INTEGER:
		comps = 3;
		break;
	case C64_GL_RGBA:
	case C64_GL_RGBA_INTEGER:
	case C64_GL_BGRA:
	default:
		comps = 4;
		break;
	}
	size_t bpc = 1;
	switch (type) {
	case C64_GL_BYTE:
	case C64_GL_UNSIGNED_BYTE:
		bpc = 1;
		break;
	case C64_GL_SHORT:
	case C64_GL_UNSIGNED_SHORT:
	case C64_GL_HALF_FLOAT:
	case C64_GL_HALF_FLOAT_OES:
		bpc = 2;
		break;
	case C64_GL_INT:
	case C64_GL_UNSIGNED_INT:
	case C64_GL_FLOAT:
	default:
		bpc = 4;
		break;
	}
	return comps * bpc;
}

static size_t gl_image_byte_size(int32_t w, int32_t h, int32_t d, uint32_t format, uint32_t type,
								bool pack) {
	if (w <= 0 || h <= 0 || d <= 0)
		return 0;
	size_t bpp = gl_bytes_per_pixel(format, type);
	int32_t align = c64_gfx_host_gl_get_int(pack ? C64_GL_PACK_ALIGNMENT : C64_GL_UNPACK_ALIGNMENT, 4);
	if (align != 1 && align != 2 && align != 4 && align != 8)
		align = 4;
	int32_t row_len = c64_gfx_host_gl_get_int(pack ? C64_GL_PACK_ROW_LENGTH : C64_GL_UNPACK_ROW_LENGTH, 0);
	int32_t skip_px = c64_gfx_host_gl_get_int(pack ? C64_GL_PACK_SKIP_PIXELS : C64_GL_UNPACK_SKIP_PIXELS, 0);
	int32_t skip_rows = c64_gfx_host_gl_get_int(pack ? C64_GL_PACK_SKIP_ROWS : C64_GL_UNPACK_SKIP_ROWS, 0);
	int32_t img_h = pack ? 0 : c64_gfx_host_gl_get_int(C64_GL_UNPACK_IMAGE_HEIGHT, 0);
	int32_t skip_imgs = pack ? 0 : c64_gfx_host_gl_get_int(C64_GL_UNPACK_SKIP_IMAGES, 0);

	size_t eff_w = row_len > 0 ? (size_t)row_len : (size_t)w;
	size_t eff_h = img_h > 0 ? (size_t)img_h : (size_t)h;
	size_t row_bytes = eff_w * bpp;
	size_t a = (size_t)align;
	size_t stride = (row_bytes + a - 1u) & ~(a - 1u);
	size_t total_rows = (size_t)skip_rows + (size_t)h;
	size_t total = 0;
	if (d > 1 || skip_imgs > 0) {
		size_t img_bytes = stride * eff_h;
		total = img_bytes * ((size_t)skip_imgs + (size_t)(d - 1)) + stride * total_rows;
	} else {
		total = stride * total_rows;
	}
	if (skip_px > 0)
		total += (size_t)skip_px * bpp;
	return total;
}

static uint64_t thunk_gl_buffer_data(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	intptr_t size = (intptr_t)f->ctx->x[1];
	uint64_t data_g = f->ctx->x[2];
	uint32_t usage = (uint32_t)f->ctx->x[3];
	void *owned = nullptr;
	const void *data = (data_g && size > 0) ? c64_gfx_read_buf(f, data_g, (size_t)size, &owned) : nullptr;
	if (data_g && size > 0 && !data)
		return 0;
	void (*fn)(uint32_t, intptr_t, const void *, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, size, data, usage);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_buffer_sub_data(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	intptr_t offset = (intptr_t)f->ctx->x[1];
	intptr_t size = (intptr_t)f->ctx->x[2];
	uint64_t data_g = f->ctx->x[3];
	void *owned = nullptr;
	const void *data = (data_g && size > 0) ? c64_gfx_read_buf(f, data_g, (size_t)size, &owned) : nullptr;
	if (data_g && size > 0 && !data)
		return 0;
	void (*fn)(uint32_t, intptr_t, intptr_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, offset, size, data);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_tex_image_2d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	int32_t internal = (int32_t)f->ctx->x[2];
	int32_t w = (int32_t)f->ctx->x[3];
	int32_t h = (int32_t)f->ctx->x[4];
	int32_t border = (int32_t)f->ctx->x[5];
	uint32_t format = (uint32_t)f->ctx->x[6];
	uint32_t type = (uint32_t)f->ctx->x[7];
	uint64_t px_g = c64_thunk_read_arg(f, 8);
	void *owned = nullptr;
	const void *px = nullptr;
	if (px_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
			px = (const void *)(uintptr_t)px_g;
		} else {
			size_t bytes = gl_image_byte_size(w, h, 1, format, type, false);
			px = bytes ? c64_gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
			if (bytes && !px)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t,
				const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, internal, w, h, border, format, type, px);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_tex_sub_image_2d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	int32_t xoff = (int32_t)f->ctx->x[2];
	int32_t yoff = (int32_t)f->ctx->x[3];
	int32_t w = (int32_t)f->ctx->x[4];
	int32_t h = (int32_t)f->ctx->x[5];
	uint32_t format = (uint32_t)f->ctx->x[6];
	uint32_t type = (uint32_t)f->ctx->x[7];
	uint64_t px_g = c64_thunk_read_arg(f, 8);
	void *owned = nullptr;
	const void *px = nullptr;
	if (px_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
			px = (const void *)(uintptr_t)px_g;
		} else {
			size_t bytes = gl_image_byte_size(w, h, 1, format, type, false);
			px = bytes ? c64_gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
			if (bytes && !px)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t,
				const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, xoff, yoff, w, h, format, type, px);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_tex_image_3d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	int32_t internal = (int32_t)f->ctx->x[2];
	int32_t w = (int32_t)f->ctx->x[3];
	int32_t h = (int32_t)f->ctx->x[4];
	int32_t d = (int32_t)f->ctx->x[5];
	int32_t border = (int32_t)f->ctx->x[6];
	uint32_t format = (uint32_t)f->ctx->x[7];
	uint32_t type = (uint32_t)c64_thunk_read_arg(f, 8);
	uint64_t px_g = c64_thunk_read_arg(f, 9);
	void *owned = nullptr;
	const void *px = nullptr;
	if (px_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
			px = (const void *)(uintptr_t)px_g;
		} else {
			size_t bytes = gl_image_byte_size(w, h, d, format, type, false);
			px = bytes ? c64_gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
			if (bytes && !px)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t,
				const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, internal, w, h, d, border, format, type, px);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_tex_sub_image_3d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	int32_t xoff = (int32_t)f->ctx->x[2];
	int32_t yoff = (int32_t)f->ctx->x[3];
	int32_t zoff = (int32_t)f->ctx->x[4];
	int32_t w = (int32_t)f->ctx->x[5];
	int32_t h = (int32_t)f->ctx->x[6];
	int32_t d = (int32_t)f->ctx->x[7];
	uint32_t format = (uint32_t)c64_thunk_read_arg(f, 8);
	uint32_t type = (uint32_t)c64_thunk_read_arg(f, 9);
	uint64_t px_g = c64_thunk_read_arg(f, 10);
	void *owned = nullptr;
	const void *px = nullptr;
	if (px_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
			px = (const void *)(uintptr_t)px_g;
		} else {
			size_t bytes = gl_image_byte_size(w, h, d, format, type, false);
			px = bytes ? c64_gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
			if (bytes && !px)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t,
				uint32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, xoff, yoff, zoff, w, h, d, format, type, px);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_compressed_tex_2d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	uint32_t internal = (uint32_t)f->ctx->x[2];
	int32_t w = (int32_t)f->ctx->x[3];
	int32_t h = (int32_t)f->ctx->x[4];
	int32_t border = (int32_t)f->ctx->x[5];
	int32_t img_sz = (int32_t)f->ctx->x[6];
	uint64_t data_g = f->ctx->x[7];
	void *owned = nullptr;
	const void *data = nullptr;
	if (data_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
			data = (const void *)(uintptr_t)data_g;
		else if (img_sz > 0) {
			data = c64_gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
			if (!data)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, uint32_t, int32_t, int32_t, int32_t, int32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, internal, w, h, border, img_sz, data);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_compressed_tex_sub_2d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	int32_t xoff = (int32_t)f->ctx->x[2];
	int32_t yoff = (int32_t)f->ctx->x[3];
	int32_t w = (int32_t)f->ctx->x[4];
	int32_t h = (int32_t)f->ctx->x[5];
	uint32_t format = (uint32_t)f->ctx->x[6];
	int32_t img_sz = (int32_t)f->ctx->x[7];
	uint64_t data_g = c64_thunk_read_arg(f, 8);
	void *owned = nullptr;
	const void *data = nullptr;
	if (data_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
			data = (const void *)(uintptr_t)data_g;
		else if (img_sz > 0) {
			data = c64_gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
			if (!data)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, int32_t,
				const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, xoff, yoff, w, h, format, img_sz, data);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_compressed_tex_3d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	uint32_t internal = (uint32_t)f->ctx->x[2];
	int32_t w = (int32_t)f->ctx->x[3];
	int32_t h = (int32_t)f->ctx->x[4];
	int32_t d = (int32_t)f->ctx->x[5];
	int32_t border = (int32_t)f->ctx->x[6];
	int32_t img_sz = (int32_t)f->ctx->x[7];
	uint64_t data_g = c64_thunk_read_arg(f, 8);
	void *owned = nullptr;
	const void *data = nullptr;
	if (data_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
			data = (const void *)(uintptr_t)data_g;
		else if (img_sz > 0) {
			data = c64_gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
			if (!data)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
				const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, internal, w, h, d, border, img_sz, data);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_compressed_tex_sub_3d(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	int32_t xoff = (int32_t)f->ctx->x[2];
	int32_t yoff = (int32_t)f->ctx->x[3];
	int32_t zoff = (int32_t)f->ctx->x[4];
	int32_t w = (int32_t)f->ctx->x[5];
	int32_t h = (int32_t)f->ctx->x[6];
	int32_t d = (int32_t)f->ctx->x[7];
	uint32_t format = (uint32_t)c64_thunk_read_arg(f, 8);
	int32_t img_sz = (int32_t)c64_thunk_read_arg(f, 9);
	uint64_t data_g = c64_thunk_read_arg(f, 10);
	void *owned = nullptr;
	const void *data = nullptr;
	if (data_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
			data = (const void *)(uintptr_t)data_g;
		else if (img_sz > 0) {
			data = c64_gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
			if (!data)
				return 0;
		}
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t,
				int32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, level, xoff, yoff, zoff, w, h, d, format, img_sz, data);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_read_pixels(c64_native_frame *f, void *host_sym) {
	int32_t x = (int32_t)f->ctx->x[0];
	int32_t y = (int32_t)f->ctx->x[1];
	int32_t w = (int32_t)f->ctx->x[2];
	int32_t h = (int32_t)f->ctx->x[3];
	uint32_t format = (uint32_t)f->ctx->x[4];
	uint32_t type = (uint32_t)f->ctx->x[5];
	uint64_t dst_g = f->ctx->x[6];
	void *owned = nullptr;
	void *dst = nullptr;
	size_t bytes = 0;
	if (dst_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_PACK_BUFFER_BINDING, 0) != 0 || dst_g < 0x10000u) {
			dst = (void *)(uintptr_t)dst_g;
		} else {
			bytes = gl_image_byte_size(w, h, 1, format, type, true);
			dst = bytes ? c64_gfx_write_begin(f, dst_g, bytes, &owned) : nullptr;
			if (bytes && !dst)
				return 0;
		}
	}
	void (*fn)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(x, y, w, h, format, type, dst);
	c64_gfx_write_commit(f, dst_g, bytes, owned);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

static uint64_t thunk_gl_readn_pixels(c64_native_frame *f, void *host_sym) {
	int32_t x = (int32_t)f->ctx->x[0];
	int32_t y = (int32_t)f->ctx->x[1];
	int32_t w = (int32_t)f->ctx->x[2];
	int32_t h = (int32_t)f->ctx->x[3];
	uint32_t format = (uint32_t)f->ctx->x[4];
	uint32_t type = (uint32_t)f->ctx->x[5];
	int32_t buf_sz = (int32_t)f->ctx->x[6];
	uint64_t dst_g = f->ctx->x[7];
	void *owned = nullptr;
	void *dst = nullptr;
	size_t bytes = buf_sz > 0 ? (size_t)buf_sz : 0u;
	if (dst_g) {
		if (c64_gfx_host_gl_get_int(C64_GL_PIXEL_PACK_BUFFER_BINDING, 0) != 0 || dst_g < 0x10000u) {
			dst = (void *)(uintptr_t)dst_g;
			bytes = 0;
		} else if (bytes) {
			dst = c64_gfx_write_begin(f, dst_g, bytes, &owned);
			if (!dst)
				return 0;
		}
	}
	void (*fn)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, int32_t, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(x, y, w, h, format, type, buf_sz, dst);
	c64_gfx_write_commit(f, dst_g, bytes, owned);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

/* --- glMapBufferRange / glUnmapBuffer / glGetBufferPointerv Host VM Bridge --- */

typedef struct {
	bool in_use;
	c64_vm *vm;
	uint32_t buffer_id;
	uint32_t target;
	uint64_t guest_va;
	size_t mapped_size;
} gl_mapped_buf;

static gl_mapped_buf gl_mapped_bufs[C64_GL_MAP_MAX];

static uint32_t gl_target_to_binding(uint32_t target) {
	switch (target) {
	case C64_GL_ARRAY_BUFFER:
		return C64_GL_ARRAY_BUFFER_BINDING;
	case C64_GL_ELEMENT_ARRAY_BUFFER:
		return C64_GL_ELEMENT_ARRAY_BUFFER_BINDING;
	case C64_GL_PIXEL_PACK_BUFFER:
		return C64_GL_PIXEL_PACK_BUFFER_BINDING;
	case C64_GL_PIXEL_UNPACK_BUFFER:
		return C64_GL_PIXEL_UNPACK_BUFFER_BINDING;
	case C64_GL_UNIFORM_BUFFER:
		return C64_GL_UNIFORM_BUFFER_BINDING;
	case C64_GL_TRANSFORM_FEEDBACK_BUFFER:
		return C64_GL_TRANSFORM_FEEDBACK_BUFFER_BINDING;
	case C64_GL_SHADER_STORAGE_BUFFER:
		return C64_GL_SHADER_STORAGE_BUFFER_BINDING;
	case C64_GL_ATOMIC_COUNTER_BUFFER:
		return C64_GL_ATOMIC_COUNTER_BUFFER_BINDING;
	case C64_GL_DISPATCH_INDIRECT_BUFFER:
		return C64_GL_DISPATCH_INDIRECT_BUFFER_BINDING;
	case C64_GL_DRAW_INDIRECT_BUFFER:
		return C64_GL_DRAW_INDIRECT_BUFFER_BINDING;
	case C64_GL_TEXTURE_BUFFER:
		return C64_GL_TEXTURE_BUFFER_BINDING;
	case C64_GL_COPY_READ_BUFFER:
		return C64_GL_COPY_READ_BUFFER;
	case C64_GL_COPY_WRITE_BUFFER:
		return C64_GL_COPY_WRITE_BUFFER;
	default:
		return 0;
	}
}

static uint64_t thunk_gl_map_buffer_range(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	intptr_t offset = (intptr_t)f->ctx->x[1];
	intptr_t length = (intptr_t)f->ctx->x[2];
	uint32_t access = (uint32_t)f->ctx->x[3];
	if (length <= 0) {
		f->ctx->x[0] = 0;
		return 1;
	}
	void *(*fn)(uint32_t, intptr_t, intptr_t, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *hptr = fn(target, offset, length, access);
	if (!hptr) {
		f->ctx->x[0] = 0;
		return 1;
	}
	unsigned perm = C64_PERM_READ | ((access & C64_GL_MAP_WRITE_BIT) ? C64_PERM_WRITE : 0u);
	uint64_t gva = 0;
	size_t mapped_sz = 0;
	if (c64_thunk_vm_map_host(f->vm, hptr, (size_t)length, perm, &gva, &mapped_sz) != C64_OK) {
		/* Unmap on host if we could not expose to guest VM. */
		pthread_mutex_lock(&c64_gfx_lock);
		c64_gfx_api_init_locked();
		void *u = c64_gfx_gles_dlsym("glUnmapBuffer");
		pthread_mutex_unlock(&c64_gfx_lock);
		if (u) {
			uint8_t (*ufn)(uint32_t);
			memcpy(&ufn, &u, sizeof(ufn));
			(void)ufn(target);
		}
		f->ctx->x[0] = 0;
		return 1;
	}
	uint32_t binding_enum = gl_target_to_binding(target);
	uint32_t buf_id = binding_enum ? (uint32_t)c64_gfx_host_gl_get_int(binding_enum, 0) : 0u;
	pthread_mutex_lock(&c64_gfx_lock);
	for (unsigned i = 0; i < C64_GL_MAP_MAX; ++i) {
		if (!gl_mapped_bufs[i].in_use) {
			gl_mapped_bufs[i] = (gl_mapped_buf){
				.in_use = true,
				.vm = f->vm,
				.buffer_id = buf_id,
				.target = target,
				.guest_va = gva,
				.mapped_size = mapped_sz,
			};
			break;
		}
	}
	pthread_mutex_unlock(&c64_gfx_lock);
	f->ctx->x[0] = gva;
	return 1;
}

static uint64_t thunk_gl_unmap_buffer(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	uint32_t binding_enum = gl_target_to_binding(target);
	uint32_t buf_id = binding_enum ? (uint32_t)c64_gfx_host_gl_get_int(binding_enum, 0) : 0u;

	uint64_t gva = 0;
	size_t mapped_sz = 0;
	pthread_mutex_lock(&c64_gfx_lock);
	for (unsigned i = 0; i < C64_GL_MAP_MAX; ++i) {
		if (!gl_mapped_bufs[i].in_use || gl_mapped_bufs[i].vm != f->vm)
			continue;
		if ((buf_id && gl_mapped_bufs[i].buffer_id == buf_id) ||
			(!buf_id && gl_mapped_bufs[i].target == target)) {
			gva = gl_mapped_bufs[i].guest_va;
			mapped_sz = gl_mapped_bufs[i].mapped_size;
			gl_mapped_bufs[i].in_use = false;
			break;
		}
	}
	pthread_mutex_unlock(&c64_gfx_lock);

	if (gva && mapped_sz)
		(void)c64_thunk_vm_unmap_host(f->vm, gva, mapped_sz);
	uint8_t (*fn)(uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = fn(target);
	return 1;
}

static uint64_t thunk_gl_get_buffer_pointerv(c64_native_frame *f, void *host_sym) {
	(void)host_sym;
	uint32_t target = (uint32_t)f->ctx->x[0];
	uint32_t pname = (uint32_t)f->ctx->x[1];
	uint64_t out_g = f->ctx->x[2];
	if (pname != C64_GL_BUFFER_MAP_POINTER || !out_g)
		return 0;
	uint32_t binding_enum = gl_target_to_binding(target);
	uint32_t buf_id = binding_enum ? (uint32_t)c64_gfx_host_gl_get_int(binding_enum, 0) : 0u;
	uint64_t gva = 0;
	pthread_mutex_lock(&c64_gfx_lock);
	for (unsigned i = 0; i < C64_GL_MAP_MAX; ++i) {
		if (gl_mapped_bufs[i].in_use && gl_mapped_bufs[i].vm == f->vm &&
			((buf_id && gl_mapped_bufs[i].buffer_id == buf_id) ||
			(!buf_id && gl_mapped_bufs[i].target == target))) {
			gva = gl_mapped_bufs[i].guest_va;
			break;
		}
	}
	pthread_mutex_unlock(&c64_gfx_lock);
	(void)c64_vm_write(f->vm, out_g, &gva, sizeof(gva), nullptr);
	return 1;
}

/* --- Common High-VA-Safe GLES Array/String/InfoLog Marshallers --- */

static uint64_t thunk_gl_gen_objs(c64_native_frame *f, void *host_sym) {
	int32_t n = (int32_t)f->ctx->x[0];
	uint64_t dst_g = f->ctx->x[1];
	if (n <= 0 || !dst_g)
		return 1;
	if (n > 65536)
		return 0;
	size_t bytes = (size_t)n * sizeof(uint32_t);
	void *owned = nullptr;
	uint32_t *dst = c64_gfx_write_begin(f, dst_g, bytes, &owned);
	if (!dst)
		return 0;
	void (*fn)(int32_t, uint32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(n, dst);
	c64_gfx_write_commit(f, dst_g, bytes, owned);
	return 1;
}

static uint64_t thunk_gl_del_objs(c64_native_frame *f, void *host_sym) {
	int32_t n = (int32_t)f->ctx->x[0];
	uint64_t src_g = f->ctx->x[1];
	if (n <= 0 || !src_g)
		return 1;
	if (n > 65536)
		return 0;
	size_t bytes = (size_t)n * sizeof(uint32_t);
	void *owned = nullptr;
	const uint32_t *src = c64_gfx_read_buf(f, src_g, bytes, &owned);
	if (!src)
		return 0;
	void (*fn)(int32_t, const uint32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(n, src);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_u_i_u32p(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	int32_t n = (int32_t)f->ctx->x[1];
	uint64_t src_g = f->ctx->x[2];
	if (n <= 0 || !src_g) {
		void (*fn)(uint32_t, int32_t, const uint32_t *);
		memcpy(&fn, &host_sym, sizeof(fn));
		fn(a0, n, nullptr);
		return 1;
	}
	if (n > 65536)
		return 0;
	void *owned = nullptr;
	const uint32_t *src = c64_gfx_read_buf(f, src_g, (size_t)n * sizeof(uint32_t), &owned);
	if (!src)
		return 0;
	void (*fn)(uint32_t, int32_t, const uint32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(a0, n, src);
	free(owned);
	return 1;
}

static uint64_t thunk_gl_get_i32_16(c64_native_frame *f, void *host_sym) {
	uint32_t pname = (uint32_t)f->ctx->x[0];
	uint64_t dst_g = f->ctx->x[1];
	if (!dst_g)
		return 1;
	void *direct = c64_thunk_g2h(f, dst_g, 64, true);
	void (*fn)(uint32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	if (direct) {
		fn(pname, direct);
		return 1;
	}
	/* High-VA fallback: preserve untouched trailing words by pre-reading. */
	int32_t tmp[16] = {0};
	size_t readable = 64;
	while (readable > 4 && c64_vm_read(f->vm, dst_g, tmp, readable, nullptr) != C64_OK)
		readable /= 2;
	if (readable == 4 && c64_vm_read(f->vm, dst_g, tmp, 4, nullptr) != C64_OK)
		return 0;
	fn(pname, tmp);
	(void)c64_vm_write(f->vm, dst_g, tmp, readable, nullptr);
	return 1;
}

static uint64_t thunk_gl_get_obj_iv(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint32_t a1 = (uint32_t)f->ctx->x[1];
	uint64_t dst_g = f->ctx->x[2];
	if (!dst_g)
		return 1;
	int32_t tmp[4] = {0};
	void (*fn)(uint32_t, uint32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(a0, a1, tmp);
	(void)c64_vm_write(f->vm, dst_g, tmp, sizeof(int32_t), nullptr);
	return 1;
}

static uint64_t thunk_gl_info_log(c64_native_frame *f, void *host_sym) {
	uint32_t obj = (uint32_t)f->ctx->x[0];
	int32_t max_len = (int32_t)f->ctx->x[1];
	uint64_t len_g = f->ctx->x[2];
	uint64_t log_g = f->ctx->x[3];
	if (max_len < 0 || max_len > 1024 * 1024)
		return 0;
	void *owned = nullptr;
	char *buf = (log_g && max_len > 0) ? c64_gfx_write_begin(f, log_g, (size_t)max_len, &owned) : nullptr;
	if (log_g && max_len > 0 && !buf)
		return 0;
	int32_t out_len = 0;
	void (*fn)(uint32_t, int32_t, int32_t *, char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(obj, max_len, len_g ? &out_len : nullptr, buf);
	if (owned)
		c64_gfx_write_commit(f, log_g, (size_t)max_len, owned);
	if (len_g)
		(void)c64_vm_write(f->vm, len_g, &out_len, sizeof(out_len), nullptr);
	return 1;
}

static uint64_t thunk_gl_get_loc(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	char nbuf[512];
	const char *name = nullptr;
	if (!c64_gfx_read_cstr(f, f->ctx->x[1], nbuf, sizeof(nbuf), &name))
		return 0;
	int32_t (*fn)(uint32_t, const char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(int64_t)fn(prog, name);
	return 1;
}

static uint64_t thunk_gl_get_u32_by_name(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	char nbuf[512];
	const char *name = nullptr;
	if (!c64_gfx_read_cstr(f, f->ctx->x[1], nbuf, sizeof(nbuf), &name))
		return 0;
	uint32_t (*fn)(uint32_t, const char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = fn(prog, name);
	return 1;
}

static uint64_t thunk_gl_bind_attrib_loc(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	uint32_t idx = (uint32_t)f->ctx->x[1];
	char nbuf[512];
	const char *name = nullptr;
	if (!c64_gfx_read_cstr(f, f->ctx->x[2], nbuf, sizeof(nbuf), &name))
		return 0;
	void (*fn)(uint32_t, uint32_t, const char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, idx, name);
	return 1;
}

static uint64_t gl_uniform_vec_common(c64_native_frame *f, void *host_sym, size_t elem_count) {
	int32_t loc = (int32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint64_t val_g = f->ctx->x[2];
	if (count <= 0 || !val_g)
		return 1;
	if (count > 65536)
		return 0;
	size_t bytes = (size_t)count * elem_count * 4u;
	void *owned = nullptr;
	const void *val = c64_gfx_read_buf(f, val_g, bytes, &owned);
	if (!val)
		return 0;
	void (*fn)(int32_t, int32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(loc, count, val);
	free(owned);
	return 1;
}
static uint64_t thunk_gl_uvec1(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 1); }
static uint64_t thunk_gl_uvec2(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 2); }
static uint64_t thunk_gl_uvec3(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 3); }
static uint64_t thunk_gl_uvec4(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 4); }

static uint64_t gl_uniform_mat_common(c64_native_frame *f, void *host_sym, size_t elems) {
	int32_t loc = (int32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint8_t transpose = (uint8_t)f->ctx->x[2];
	uint64_t val_g = f->ctx->x[3];
	if (count <= 0 || !val_g)
		return 1;
	if (count > 65536)
		return 0;
	size_t bytes = (size_t)count * elems * sizeof(float);
	void *owned = nullptr;
	const float *val = c64_gfx_read_buf(f, val_g, bytes, &owned);
	if (!val)
		return 0;
	void (*fn)(int32_t, int32_t, uint8_t, const float *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(loc, count, transpose, val);
	free(owned);
	return 1;
}
static uint64_t thunk_gl_umat4(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 4); }
static uint64_t thunk_gl_umat6(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 6); }
static uint64_t thunk_gl_umat8(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 8); }
static uint64_t thunk_gl_umat9(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 9); }
static uint64_t thunk_gl_umat12(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 12); }
static uint64_t thunk_gl_umat16(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 16); }

static uint64_t thunk_gl_clear_buffer_v(c64_native_frame *f, void *host_sym) {
	uint32_t buf = (uint32_t)f->ctx->x[0];
	int32_t drawbuf = (int32_t)f->ctx->x[1];
	uint64_t val_g = f->ctx->x[2];
	uint32_t tmp[4] = {0};
	if (!val_g || c64_vm_read(f->vm, val_g, tmp, sizeof(tmp), nullptr) != C64_OK) {
		if (!val_g || c64_vm_read(f->vm, val_g, tmp, sizeof(uint32_t), nullptr) != C64_OK)
			return 0;
	}
	void (*fn)(uint32_t, int32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(buf, drawbuf, tmp);
	return 1;
}

static uint64_t thunk_gl_shader_source(c64_native_frame *f, void *host_sym) {
	uint32_t shader = (uint32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint64_t strings_g = f->ctx->x[2];
	uint64_t lengths_g = f->ctx->x[3];
	if (count < 0 || count > 1024)
		return 0;
	void *gptrs_owned = nullptr;
	void *lens_owned = nullptr;
	const uint64_t *gptrs =
		count ? c64_gfx_read_buf(f, strings_g, (size_t)count * sizeof(uint64_t), &gptrs_owned) : nullptr;
	if (count && !gptrs)
		return 0;
	const int32_t *lens =
		(count && lengths_g)
			? c64_gfx_read_buf(f, lengths_g, (size_t)count * sizeof(int32_t), &lens_owned)
			: nullptr;
	if (count && lengths_g && !lens) {
		free(gptrs_owned);
		return 0;
	}
	const char *hptrs[1024] = {0};
	void *str_owned[1024] = {0};
	for (int32_t i = 0; i < count; ++i) {
		if (!gptrs[i]) {
			hptrs[i] = nullptr;
			continue;
		}
		if (lens && lens[i] >= 0) {
			size_t slen = (size_t)lens[i];
			hptrs[i] = slen ? c64_gfx_read_buf(f, gptrs[i], slen, &str_owned[i]) : "";
			if (slen && !hptrs[i])
				goto fail;
		} else {
			const char *direct = c64_thunk_g2h(f, gptrs[i], 0, false);
			if (direct) {
				hptrs[i] = direct;
			} else {
				size_t cap = 4096, len = 0;
				char *buf = malloc(cap);
				if (!buf)
					goto fail;
				for (;;) {
					if (len + 1 >= cap) {
						if (cap >= 4u * 1024u * 1024u) {
							free(buf);
							goto fail;
						}
						cap *= 2u;
						char *nb = realloc(buf, cap);
						if (!nb) {
							free(buf);
							goto fail;
						}
						buf = nb;
					}
					uint8_t b = 0;
					if (c64_vm_read(f->vm, gptrs[i] + len, &b, 1, nullptr) != C64_OK) {
						free(buf);
						goto fail;
					}
					buf[len++] = (char)b;
					if (!b)
						break;
				}
				str_owned[i] = buf;
				hptrs[i] = buf;
			}
		}
	}
	void (*fn)(uint32_t, int32_t, const char *const *, const int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(shader, count, hptrs, lens);
	for (int32_t i = 0; i < count; ++i)
		free(str_owned[i]);
	free(gptrs_owned);
	free(lens_owned);
	return 1;
fail:
	for (int32_t i = 0; i < count; ++i)
		free(str_owned[i]);
	free(gptrs_owned);
	free(lens_owned);
	return 0;
}



/* --- libGLESv2.so / libGLESv2.so.2 / libGL.so.1 Descriptor Table (GLES 2.0–3.2) --- */

static const c64_host_sym_desc gl_syms[] = {
	/* Queries & State */
	{"glGetError", "u:", nullptr, false},
	{"glGetGraphicsResetStatus", "u:", nullptr, false},
	{"glGetString", "s:u", nullptr, false},
	{"glGetStringi", "s:uu", nullptr, false},
	{"glGetIntegerv", nullptr, thunk_gl_get_i32_16, false},
	{"glGetInteger64v", "v:uw", nullptr, false},
	{"glGetIntegeri_v", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetInteger64i_v", "v:uuw", nullptr, false},
	{"glGetFloatv", nullptr, thunk_gl_get_i32_16, false},
	{"glGetBooleanv", nullptr, thunk_gl_get_i32_16, false},
	{"glGetBooleani_v", "v:uuw", nullptr, false},
	{"glEnable", "v:u", nullptr, false},
	{"glDisable", "v:u", nullptr, false},
	{"glIsEnabled", "u:u", nullptr, false},
	{"glEnablei", "v:uu", nullptr, false},
	{"glDisablei", "v:uu", nullptr, false},
	{"glIsEnabledi", "u:uu", nullptr, false},
	{"glViewport", "v:iiii", nullptr, false},
	{"glScissor", "v:iiii", nullptr, false},
	{"glClear", "v:u", nullptr, false},
	{"glClearColor", "v:ffff", nullptr, false},
	{"glClearDepthf", "v:f", nullptr, false},
	{"glClearDepth", "v:d", nullptr, false},
	{"glClearStencil", "v:i", nullptr, false},
	{"glClearBufferiv", nullptr, thunk_gl_clear_buffer_v, false},
	{"glClearBufferuiv", nullptr, thunk_gl_clear_buffer_v, false},
	{"glClearBufferfv", nullptr, thunk_gl_clear_buffer_v, false},
	{"glClearBufferfi", "v:uifi", nullptr, false},
	{"glColorMask", "v:uuuu", nullptr, false},
	{"glColorMaski", "v:uuuuu", nullptr, false},
	{"glDepthMask", "v:u", nullptr, false},
	{"glDepthFunc", "v:u", nullptr, false},
	{"glDepthRangef", "v:ff", nullptr, false},
	{"glDepthRange", "v:dd", nullptr, false},
	{"glStencilFunc", "v:uiu", nullptr, false},
	{"glStencilFuncSeparate", "v:uuiu", nullptr, false},
	{"glStencilOp", "v:uuu", nullptr, false},
	{"glStencilOpSeparate", "v:uuuu", nullptr, false},
	{"glStencilMask", "v:u", nullptr, false},
	{"glStencilMaskSeparate", "v:uu", nullptr, false},
	{"glBlendFunc", "v:uu", nullptr, false},
	{"glBlendFuncSeparate", "v:uuuu", nullptr, false},
	{"glBlendFunci", "v:uuu", nullptr, false},
	{"glBlendFuncSeparatei", "v:uuuuu", nullptr, false},
	{"glBlendEquation", "v:u", nullptr, false},
	{"glBlendEquationSeparate", "v:uu", nullptr, false},
	{"glBlendEquationi", "v:uu", nullptr, false},
	{"glBlendEquationSeparatei", "v:uuu", nullptr, false},
	{"glBlendColor", "v:ffff", nullptr, false},
	{"glBlendBarrier", "v:", nullptr, false},
	{"glCullFace", "v:u", nullptr, false},
	{"glFrontFace", "v:u", nullptr, false},
	{"glLineWidth", "v:f", nullptr, false},
	{"glPolygonOffset", "v:ff", nullptr, false},
	{"glSampleCoverage", "v:fu", nullptr, false},
	{"glSampleMaski", "v:uu", nullptr, false},
	{"glMinSampleShading", "v:f", nullptr, false},
	{"glPrimitiveBoundingBox", "v:ffffffff", nullptr, false},
	{"glPixelStorei", "v:ui", nullptr, false},
	{"glHint", "v:uu", nullptr, false},
	{"glFlush", "v:", nullptr, false},
	{"glFinish", "v:", nullptr, false},
	{"glReadPixels", nullptr, thunk_gl_read_pixels, false},
	{"glReadnPixels", nullptr, thunk_gl_readn_pixels, false},
	{"glReadBuffer", "v:u", nullptr, false},
	/* Buffers & Vertex Arrays (GLES 2.0–3.2) */
	{"glGenBuffers", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteBuffers", nullptr, thunk_gl_del_objs, false},
	{"glIsBuffer", "u:u", nullptr, false},
	{"glBindBuffer", "v:uu", nullptr, false},
	{"glBindBufferBase", "v:uuu", nullptr, false},
	{"glBindBufferRange", "v:uuull", nullptr, false},
	{"glBufferData", nullptr, thunk_gl_buffer_data, false},
	{"glBufferSubData", nullptr, thunk_gl_buffer_sub_data, false},
	{"glCopyBufferSubData", "v:uulll", nullptr, false},
	{"glMapBufferRange", nullptr, thunk_gl_map_buffer_range, false},
	{"glUnmapBuffer", nullptr, thunk_gl_unmap_buffer, false},
	{"glFlushMappedBufferRange", "v:ull", nullptr, false},
	{"glGetBufferParameteriv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetBufferParameteri64v", "v:uuw", nullptr, false},
	{"glGetBufferPointerv", nullptr, thunk_gl_get_buffer_pointerv, false},
	{"glGenVertexArrays", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteVertexArrays", nullptr, thunk_gl_del_objs, false},
	{"glIsVertexArray", "u:u", nullptr, false},
	{"glBindVertexArray", "v:u", nullptr, false},
	{"glEnableVertexAttribArray", "v:u", nullptr, false},
	{"glDisableVertexAttribArray", "v:u", nullptr, false},
	{"glVertexAttribPointer", "v:uiuuio", nullptr, false},
	{"glVertexAttribIPointer", "v:uiuio", nullptr, false},
	{"glVertexAttribDivisor", "v:uu", nullptr, false},
	{"glVertexAttrib1f", "v:uf", nullptr, false},
	{"glVertexAttrib2f", "v:uff", nullptr, false},
	{"glVertexAttrib3f", "v:ufff", nullptr, false},
	{"glVertexAttrib4f", "v:uffff", nullptr, false},
	{"glVertexAttrib1fv", "v:up", nullptr, false},
	{"glVertexAttrib2fv", "v:up", nullptr, false},
	{"glVertexAttrib3fv", "v:up", nullptr, false},
	{"glVertexAttrib4fv", "v:up", nullptr, false},
	{"glVertexAttribI4i", "v:uiiii", nullptr, false},
	{"glVertexAttribI4ui", "v:uuuuu", nullptr, false},
	{"glVertexAttribI4iv", "v:up", nullptr, false},
	{"glVertexAttribI4uiv", "v:up", nullptr, false},
	{"glGetVertexAttribfv", "v:uuw", nullptr, false},
	{"glGetVertexAttribiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetVertexAttribIiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetVertexAttribIuiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glBindVertexBuffer", "v:uuli", nullptr, false},
	{"glVertexAttribFormat", "v:uiuuu", nullptr, false},
	{"glVertexAttribIFormat", "v:uiuu", nullptr, false},
	{"glVertexAttribBinding", "v:uu", nullptr, false},
	{"glVertexBindingDivisor", "v:uu", nullptr, false},
	/* Textures & Samplers (GLES 2.0–3.2) */
	{"glGenTextures", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteTextures", nullptr, thunk_gl_del_objs, false},
	{"glIsTexture", "u:u", nullptr, false},
	{"glBindTexture", "v:uu", nullptr, false},
	{"glActiveTexture", "v:u", nullptr, false},
	{"glTexImage2D", nullptr, thunk_gl_tex_image_2d, false},
	{"glTexSubImage2D", nullptr, thunk_gl_tex_sub_image_2d, false},
	{"glTexStorage2D", "v:uiuii", nullptr, false},
	{"glTexStorage2DMultisample", "v:uiuiiu", nullptr, false},
	{"glTexStorage3D", "v:uiuiii", nullptr, false},
	{"glTexImage3D", nullptr, thunk_gl_tex_image_3d, false},
	{"glTexSubImage3D", nullptr, thunk_gl_tex_sub_image_3d, false},
	{"glCompressedTexImage2D", nullptr, thunk_gl_compressed_tex_2d, false},
	{"glCompressedTexSubImage2D", nullptr, thunk_gl_compressed_tex_sub_2d, false},
	{"glCompressedTexImage3D", nullptr, thunk_gl_compressed_tex_3d, false},
	{"glCompressedTexSubImage3D", nullptr, thunk_gl_compressed_tex_sub_3d, false},
	{"glCopyTexImage2D", "v:uiuiiiii", nullptr, false},
	{"glCopyTexSubImage2D", "v:uiiiiiii", nullptr, false},
	{"glCopyTexSubImage3D", "v:uiiiiiiii", nullptr, false},
	{"glCopyImageSubData", "v:uuiiiiuuiiiiiii", nullptr, false},
	{"glTexBuffer", "v:uuu", nullptr, false},
	{"glTexBufferRange", "v:uuull", nullptr, false},
	{"glTexParameteri", "v:uui", nullptr, false},
	{"glTexParameterf", "v:uuf", nullptr, false},
	{"glTexParameteriv", "v:uup", nullptr, false},
	{"glTexParameterfv", "v:uup", nullptr, false},
	{"glTexParameterIiv", "v:uup", nullptr, false},
	{"glTexParameterIuiv", "v:uup", nullptr, false},
	{"glGetTexParameteriv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetTexParameterfv", "v:uuw", nullptr, false},
	{"glGetTexLevelParameteriv", "v:uiuw", nullptr, false},
	{"glGetTexLevelParameterfv", "v:uiuw", nullptr, false},
	{"glGenerateMipmap", "v:u", nullptr, false},
	{"glGenSamplers", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteSamplers", nullptr, thunk_gl_del_objs, false},
	{"glIsSampler", "u:u", nullptr, false},
	{"glBindSampler", "v:uu", nullptr, false},
	{"glSamplerParameteri", "v:uui", nullptr, false},
	{"glSamplerParameterf", "v:uuf", nullptr, false},
	{"glSamplerParameteriv", "v:uup", nullptr, false},
	{"glSamplerParameterfv", "v:uup", nullptr, false},
	{"glGetSamplerParameteriv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetSamplerParameterfv", "v:uuw", nullptr, false},
	{"glEGLImageTargetTexture2DOES", "v:ul", nullptr, false},
	{"glEGLImageTargetRenderbufferStorageOES", "v:ul", nullptr, false},
	/* Framebuffers & Renderbuffers (GLES 2.0–3.2) */
	{"glGenFramebuffers", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteFramebuffers", nullptr, thunk_gl_del_objs, false},
	{"glIsFramebuffer", "u:u", nullptr, false},
	{"glBindFramebuffer", "v:uu", nullptr, false},
	{"glFramebufferTexture2D", "v:uuuui", nullptr, false},
	{"glFramebufferTextureLayer", "v:uuuii", nullptr, false},
	{"glFramebufferTexture", "v:uuui", nullptr, false},
	{"glFramebufferRenderbuffer", "v:uuuu", nullptr, false},
	{"glFramebufferParameteri", "v:uui", nullptr, false},
	{"glGetFramebufferParameteriv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetFramebufferAttachmentParameteriv", "v:uuuw", nullptr, false},
	{"glCheckFramebufferStatus", "u:u", nullptr, false},
	{"glBlitFramebuffer", "v:iiiiiiiiuu", nullptr, false},
	{"glDrawBuffers", nullptr, thunk_gl_del_objs, false},
	{"glInvalidateFramebuffer", nullptr, thunk_gl_u_i_u32p, false},
	{"glInvalidateSubFramebuffer", "v:uipiiii", nullptr, false},
	{"glGenRenderbuffers", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteRenderbuffers", nullptr, thunk_gl_del_objs, false},
	{"glIsRenderbuffer", "u:u", nullptr, false},
	{"glBindRenderbuffer", "v:uu", nullptr, false},
	{"glRenderbufferStorage", "v:uuii", nullptr, false},
	{"glRenderbufferStorageMultisample", "v:uiuii", nullptr, false},
	{"glGetRenderbufferParameteriv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetInternalformativ", "v:uuuiw", nullptr, false},
	{"glGetMultisamplefv", "v:uuw", nullptr, false},
	/* Shaders, Programs, Pipelines & Compute (GLES 2.0–3.2) */
	{"glCreateShader", "u:u", nullptr, false},
	{"glDeleteShader", "v:u", nullptr, false},
	{"glIsShader", "u:u", nullptr, false},
	{"glShaderSource", nullptr, thunk_gl_shader_source, false},
	{"glCompileShader", "v:u", nullptr, false},
	{"glReleaseShaderCompiler", "v:", nullptr, false},
	{"glGetShaderiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetShaderInfoLog", nullptr, thunk_gl_info_log, false},
	{"glGetShaderSource", nullptr, thunk_gl_info_log, false},
	{"glGetShaderPrecisionFormat", "v:uuww", nullptr, false},
	{"glCreateProgram", "u:", nullptr, false},
	{"glDeleteProgram", "v:u", nullptr, false},
	{"glIsProgram", "u:u", nullptr, false},
	{"glAttachShader", "v:uu", nullptr, false},
	{"glDetachShader", "v:uu", nullptr, false},
	{"glLinkProgram", "v:u", nullptr, false},
	{"glValidateProgram", "v:u", nullptr, false},
	{"glUseProgram", "v:u", nullptr, false},
	{"glGetProgramiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetProgramInfoLog", nullptr, thunk_gl_info_log, false},
	{"glGetAttachedShaders", "v:uiww", nullptr, false},
	{"glGetActiveAttrib", "v:uuiwwww", nullptr, false},
	{"glGetActiveUniform", "v:uuiwwww", nullptr, false},
	{"glGetUniformLocation", nullptr, thunk_gl_get_loc, false},
	{"glGetAttribLocation", nullptr, thunk_gl_get_loc, false},
	{"glBindAttribLocation", nullptr, thunk_gl_bind_attrib_loc, false},
	{"glGetUniformBlockIndex", nullptr, thunk_gl_get_u32_by_name, false},
	{"glUniformBlockBinding", "v:uuu", nullptr, false},
	{"glGetUniformIndices", "v:uipw", nullptr, false},
	{"glGetActiveUniformsiv", "v:uipuw", nullptr, false},
	{"glGetActiveUniformBlockiv", "v:uuuw", nullptr, false},
	{"glGetActiveUniformBlockName", "v:uuiww", nullptr, false},
	{"glGetUniformfv", "v:uiw", nullptr, false},
	{"glGetUniformiv", "v:uiw", nullptr, false},
	{"glGetUniformuiv", "v:uiw", nullptr, false},
	{"glGetProgramBinary", "v:uiwww", nullptr, false},
	{"glProgramBinary", "v:uupi", nullptr, false},
	{"glProgramParameteri", "v:uui", nullptr, false},
	{"glUseProgramStages", "v:uuu", nullptr, false},
	{"glActiveShaderProgram", "v:uu", nullptr, false},
	{"glBindProgramPipeline", "v:u", nullptr, false},
	{"glDeleteProgramPipelines", nullptr, thunk_gl_del_objs, false},
	{"glGenProgramPipelines", nullptr, thunk_gl_gen_objs, false},
	{"glIsProgramPipeline", "u:u", nullptr, false},
	{"glGetProgramPipelineiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glValidateProgramPipeline", "v:u", nullptr, false},
	{"glGetProgramPipelineInfoLog", nullptr, thunk_gl_info_log, false},
	{"glDispatchCompute", "v:uuu", nullptr, false},
	{"glDispatchComputeIndirect", "v:l", nullptr, false},
	{"glMemoryBarrier", "v:u", nullptr, false},
	{"glMemoryBarrierByRegion", "v:u", nullptr, false},
	{"glBindImageTexture", "v:uuiuiuu", nullptr, false},
	{"glGetProgramInterfaceiv", "v:uuuw", nullptr, false},
	{"glGetProgramResourceIndex", "u:uup", nullptr, false},
	{"glGetProgramResourceName", "v:uuuiww", nullptr, false},
	{"glGetProgramResourceiv", "v:uuuipiw", nullptr, false},
	{"glGetProgramResourceLocation", "i:uup", nullptr, false},
	/* Uniforms (Scalar, Vector, Unsigned, Non-Square Matrices) */
	{"glUniform1i", "v:ii", nullptr, false},
	{"glUniform2i", "v:iii", nullptr, false},
	{"glUniform3i", "v:iiii", nullptr, false},
	{"glUniform4i", "v:iiiii", nullptr, false},
	{"glUniform1ui", "v:iu", nullptr, false},
	{"glUniform2ui", "v:iuu", nullptr, false},
	{"glUniform3ui", "v:iuuu", nullptr, false},
	{"glUniform4ui", "v:iuuuu", nullptr, false},
	{"glUniform1f", "v:if", nullptr, false},
	{"glUniform2f", "v:iff", nullptr, false},
	{"glUniform3f", "v:ifff", nullptr, false},
	{"glUniform4f", "v:iffff", nullptr, false},
	{"glUniform1iv", nullptr, thunk_gl_uvec1, false},
	{"glUniform2iv", nullptr, thunk_gl_uvec2, false},
	{"glUniform3iv", nullptr, thunk_gl_uvec3, false},
	{"glUniform4iv", nullptr, thunk_gl_uvec4, false},
	{"glUniform1uiv", nullptr, thunk_gl_uvec1, false},
	{"glUniform2uiv", nullptr, thunk_gl_uvec2, false},
	{"glUniform3uiv", nullptr, thunk_gl_uvec3, false},
	{"glUniform4uiv", nullptr, thunk_gl_uvec4, false},
	{"glUniform1fv", nullptr, thunk_gl_uvec1, false},
	{"glUniform2fv", nullptr, thunk_gl_uvec2, false},
	{"glUniform3fv", nullptr, thunk_gl_uvec3, false},
	{"glUniform4fv", nullptr, thunk_gl_uvec4, false},
	{"glUniformMatrix2fv", nullptr, thunk_gl_umat4, false},
	{"glUniformMatrix3fv", nullptr, thunk_gl_umat9, false},
	{"glUniformMatrix4fv", nullptr, thunk_gl_umat16, false},
	{"glUniformMatrix2x3fv", nullptr, thunk_gl_umat6, false},
	{"glUniformMatrix3x2fv", nullptr, thunk_gl_umat6, false},
	{"glUniformMatrix2x4fv", nullptr, thunk_gl_umat8, false},
	{"glUniformMatrix4x2fv", nullptr, thunk_gl_umat8, false},
	{"glUniformMatrix3x4fv", nullptr, thunk_gl_umat12, false},
	{"glUniformMatrix4x3fv", nullptr, thunk_gl_umat12, false},
	/* Drawing, Queries, Transform Feedback, Sync & Debug */
	{"glDrawArrays", "v:uii", nullptr, false},
	{"glDrawArraysInstanced", "v:uiii", nullptr, false},
	{"glDrawArraysIndirect", "v:uo", nullptr, false},
	{"glDrawElements", "v:uiuo", nullptr, false},
	{"glDrawElementsInstanced", "v:uiuoi", nullptr, false},
	{"glDrawRangeElements", "v:uuuiuo", nullptr, false},
	{"glDrawElementsIndirect", "v:uuo", nullptr, false},
	{"glDrawElementsBaseVertex", "v:uiuoi", nullptr, false},
	{"glDrawRangeElementsBaseVertex", "v:uuuiuoi", nullptr, false},
	{"glDrawElementsInstancedBaseVertex", "v:uiuoii", nullptr, false},
	{"glGenQueries", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteQueries", nullptr, thunk_gl_del_objs, false},
	{"glIsQuery", "u:u", nullptr, false},
	{"glBeginQuery", "v:uu", nullptr, false},
	{"glEndQuery", "v:u", nullptr, false},
	{"glGetQueryiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGetQueryObjectuiv", nullptr, thunk_gl_get_obj_iv, false},
	{"glGenTransformFeedbacks", nullptr, thunk_gl_gen_objs, false},
	{"glDeleteTransformFeedbacks", nullptr, thunk_gl_del_objs, false},
	{"glBindTransformFeedback", "v:uu", nullptr, false},
	{"glIsTransformFeedback", "u:u", nullptr, false},
	{"glBeginTransformFeedback", "v:u", nullptr, false},
	{"glEndTransformFeedback", "v:", nullptr, false},
	{"glPauseTransformFeedback", "v:", nullptr, false},
	{"glResumeTransformFeedback", "v:", nullptr, false},
	{"glGetTransformFeedbackVarying", "v:uuiwwww", nullptr, false},
	{"glFenceSync", "l:uu", nullptr, false},
	{"glIsSync", "u:l", nullptr, false},
	{"glDeleteSync", "v:l", nullptr, false},
	{"glClientWaitSync", "u:lul", nullptr, false},
	{"glWaitSync", "v:lul", nullptr, false},
	{"glGetSynciv", "v:luiww", nullptr, false},
	{"glDebugMessageCallback", "v:cp", nullptr, false},
	{"glDebugMessageCallbackKHR", "v:cp", nullptr, false},
	{"glDebugMessageControl", "v:uuuipu", nullptr, false},
	{"glDebugMessageInsert", "v:uuuuip", nullptr, false},
	{"glPushDebugGroup", "v:uuip", nullptr, false},
	{"glPopDebugGroup", "v:", nullptr, false},
	{"glObjectLabel", "v:uuip", nullptr, false},
	{"glGetObjectLabel", "v:uuiww", nullptr, false},
	{"glXGetProcAddress", nullptr, c64_thunk_egl_get_proc_addr, false},
	{"glXGetProcAddressARB", nullptr, c64_thunk_egl_get_proc_addr, false},
};


const c64_host_sym_desc *c64_graphics_gl_syms(size_t *count) {
	if (count)
		*count = sizeof(gl_syms) / sizeof(*gl_syms);
	return gl_syms;
}

const c64_host_sym_desc *c64_graphics_find_gl_sym(const char *name) {
	for (size_t i = 0; i < sizeof(gl_syms) / sizeof(*gl_syms); ++i)
		if (!strcmp(gl_syms[i].name, name))
			return &gl_syms[i];
	return nullptr;
}
