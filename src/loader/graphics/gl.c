#define _GNU_SOURCE
#include "loader/graphics/internal.h"

/* --- Thread-Local GL Pixel-Store & PBO Shadow Cache --- */

typedef struct {
	bool valid;
	int32_t unpack_pbo;
	int32_t pack_pbo;
	int32_t unpack_align;
	int32_t unpack_row_len;
	int32_t unpack_skip_px;
	int32_t unpack_skip_rows;
	int32_t unpack_img_h;
	int32_t unpack_skip_imgs;
	int32_t pack_align;
	int32_t pack_row_len;
	int32_t pack_skip_px;
	int32_t pack_skip_rows;
} gl_pixel_shadow;

static thread_local gl_pixel_shadow gl_shadow;

typedef struct {
	bool active;
	bool is_int;
	int32_t vao;
	int32_t size;
	uint32_t type;
	uint8_t norm;
	int32_t stride;
	uint64_t guest_ptr;
	void *host_fn;
} gl_client_va_entry;

static thread_local gl_client_va_entry gl_client_va[32];
static thread_local uint32_t gl_client_va_mask;

void c64_gl_shadow_invalidate(void) {
	gl_shadow.valid = false;
	gl_client_va_mask = 0;
}

static void gl_shadow_ensure(void) {
	if (gl_shadow.valid)
		return;
	gl_shadow.unpack_pbo = c64_gfx_host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0);
	gl_shadow.pack_pbo = c64_gfx_host_gl_get_int(C64_GL_PIXEL_PACK_BUFFER_BINDING, 0);
	gl_shadow.unpack_align = c64_gfx_host_gl_get_int(C64_GL_UNPACK_ALIGNMENT, 4);
	gl_shadow.unpack_row_len = c64_gfx_host_gl_get_int(C64_GL_UNPACK_ROW_LENGTH, 0);
	gl_shadow.unpack_skip_px = c64_gfx_host_gl_get_int(C64_GL_UNPACK_SKIP_PIXELS, 0);
	gl_shadow.unpack_skip_rows = c64_gfx_host_gl_get_int(C64_GL_UNPACK_SKIP_ROWS, 0);
	gl_shadow.unpack_img_h = c64_gfx_host_gl_get_int(C64_GL_UNPACK_IMAGE_HEIGHT, 0);
	gl_shadow.unpack_skip_imgs = c64_gfx_host_gl_get_int(C64_GL_UNPACK_SKIP_IMAGES, 0);
	gl_shadow.pack_align = c64_gfx_host_gl_get_int(C64_GL_PACK_ALIGNMENT, 4);
	gl_shadow.pack_row_len = c64_gfx_host_gl_get_int(C64_GL_PACK_ROW_LENGTH, 0);
	gl_shadow.pack_skip_px = c64_gfx_host_gl_get_int(C64_GL_PACK_SKIP_PIXELS, 0);
	gl_shadow.pack_skip_rows = c64_gfx_host_gl_get_int(C64_GL_PACK_SKIP_ROWS, 0);
	gl_shadow.valid = true;
}

static uint64_t thunk_gl_pixel_storei(c64_native_frame *f, void *host_sym) {
	uint32_t pname = (uint32_t)f->ctx->x[0];
	int32_t param = (int32_t)f->ctx->x[1];
	void (*fn)(uint32_t, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(pname, param);
	if (gl_shadow.valid) {
		switch (pname) {
		case C64_GL_UNPACK_ALIGNMENT:
			if (param == 1 || param == 2 || param == 4 || param == 8)
				gl_shadow.unpack_align = param;
			break;
		case C64_GL_UNPACK_ROW_LENGTH:
			if (param >= 0)
				gl_shadow.unpack_row_len = param;
			break;
		case C64_GL_UNPACK_SKIP_PIXELS:
			if (param >= 0)
				gl_shadow.unpack_skip_px = param;
			break;
		case C64_GL_UNPACK_SKIP_ROWS:
			if (param >= 0)
				gl_shadow.unpack_skip_rows = param;
			break;
		case C64_GL_UNPACK_IMAGE_HEIGHT:
			if (param >= 0)
				gl_shadow.unpack_img_h = param;
			break;
		case C64_GL_UNPACK_SKIP_IMAGES:
			if (param >= 0)
				gl_shadow.unpack_skip_imgs = param;
			break;
		case C64_GL_PACK_ALIGNMENT:
			if (param == 1 || param == 2 || param == 4 || param == 8)
				gl_shadow.pack_align = param;
			break;
		case C64_GL_PACK_ROW_LENGTH:
			if (param >= 0)
				gl_shadow.pack_row_len = param;
			break;
		case C64_GL_PACK_SKIP_PIXELS:
			if (param >= 0)
				gl_shadow.pack_skip_px = param;
			break;
		case C64_GL_PACK_SKIP_ROWS:
			if (param >= 0)
				gl_shadow.pack_skip_rows = param;
			break;
		default:
			break;
		}
	}
	return 1;
}

static uint64_t thunk_gl_bind_buffer(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	uint32_t buffer = (uint32_t)f->ctx->x[1];
	void (*fn)(uint32_t, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, buffer);
	if (gl_shadow.valid) {
		if (target == C64_GL_PIXEL_UNPACK_BUFFER)
			gl_shadow.unpack_pbo = (int32_t)buffer;
		else if (target == C64_GL_PIXEL_PACK_BUFFER)
			gl_shadow.pack_pbo = (int32_t)buffer;
	}
	return 1;
}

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
	gl_shadow_ensure();
	size_t bpp = gl_bytes_per_pixel(format, type);
	int32_t align = pack ? gl_shadow.pack_align : gl_shadow.unpack_align;
	if (align != 1 && align != 2 && align != 4 && align != 8)
		align = 4;
	int32_t row_len = pack ? gl_shadow.pack_row_len : gl_shadow.unpack_row_len;
	int32_t skip_px = pack ? gl_shadow.pack_skip_px : gl_shadow.unpack_skip_px;
	int32_t skip_rows = pack ? gl_shadow.pack_skip_rows : gl_shadow.unpack_skip_rows;
	int32_t img_h = pack ? 0 : gl_shadow.unpack_img_h;
	int32_t skip_imgs = pack ? 0 : gl_shadow.unpack_skip_imgs;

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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || px_g < 0x10000u) {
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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || px_g < 0x10000u) {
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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || px_g < 0x10000u) {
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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || px_g < 0x10000u) {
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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || data_g < 0x10000u)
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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || data_g < 0x10000u)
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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || data_g < 0x10000u)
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
		gl_shadow_ensure();
		if (gl_shadow.unpack_pbo != 0 || data_g < 0x10000u)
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
		gl_shadow_ensure();
		if (gl_shadow.pack_pbo != 0 || dst_g < 0x10000u) {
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
		gl_shadow_ensure();
		if (gl_shadow.pack_pbo != 0 || dst_g < 0x10000u) {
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

/* --- High-VA-Safe Client-Side Vertex & Index Array Marshallers --- */

static size_t gl_type_size(uint32_t type) {
	switch (type) {
	case C64_GL_BYTE:
	case C64_GL_UNSIGNED_BYTE:
		return 1;
	case C64_GL_SHORT:
	case C64_GL_UNSIGNED_SHORT:
	case C64_GL_HALF_FLOAT:
	case C64_GL_HALF_FLOAT_OES:
		return 2;
	case C64_GL_UNSIGNED_INT_2_10_10_10_REV:
	case C64_GL_INT:
	case C64_GL_UNSIGNED_INT:
	case C64_GL_FLOAT:
	default:
		return 4;
	}
}

static uint64_t gl_vertex_attrib_ptr_common(c64_native_frame *f, void *host_sym, bool is_int) {
	uint32_t idx = (uint32_t)f->ctx->x[0];
	int32_t size = (int32_t)f->ctx->x[1];
	uint32_t type = (uint32_t)f->ctx->x[2];
	uint8_t norm = is_int ? 0u : (uint8_t)f->ctx->x[3];
	int32_t stride = (int32_t)(is_int ? f->ctx->x[3] : f->ctx->x[4]);
	uint64_t ptr_g = is_int ? f->ctx->x[4] : f->ctx->x[5];

	const void *hptr = (const void *)(uintptr_t)ptr_g;
	bool defer_client = false;
	if (ptr_g >= 0x10000u) {
		int32_t vbo = c64_gfx_host_gl_get_int(C64_GL_ARRAY_BUFFER_BINDING, 0);
		if (vbo == 0) {
			const void *direct = c64_thunk_g2h(f, ptr_g, 0, false);
			if (direct) {
				hptr = direct;
			} else if (idx < 32u) {
				int32_t vao = c64_gfx_host_gl_get_int(C64_GL_VERTEX_ARRAY_BINDING, 0);
				gl_client_va[idx] = (gl_client_va_entry){
					.active = true,
					.is_int = is_int,
					.vao = vao,
					.size = size,
					.type = type,
					.norm = norm,
					.stride = stride,
					.guest_ptr = ptr_g,
					.host_fn = host_sym,
				};
				gl_client_va_mask |= (1u << idx);
				defer_client = true;
			}
		}
	}
	if (!defer_client) {
		if (idx < 32u && (gl_client_va_mask & (1u << idx))) {
			gl_client_va[idx].active = false;
			gl_client_va_mask &= ~(1u << idx);
		}
		if (is_int) {
			void (*fn)(uint32_t, int32_t, uint32_t, int32_t, const void *);
			memcpy(&fn, &host_sym, sizeof(fn));
			fn(idx, size, type, stride, hptr);
		} else {
			void (*fn)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *);
			memcpy(&fn, &host_sym, sizeof(fn));
			fn(idx, size, type, norm, stride, hptr);
		}
	}
	return 1;
}

static uint64_t thunk_gl_vertex_attrib_pointer(c64_native_frame *f, void *host_sym) {
	return gl_vertex_attrib_ptr_common(f, host_sym, false);
}

static uint64_t thunk_gl_vertex_attrib_ipointer(c64_native_frame *f, void *host_sym) {
	return gl_vertex_attrib_ptr_common(f, host_sym, true);
}

static void gl_stage_client_va(c64_native_frame *f, uint64_t max_verts, void *owned[32]) {
	if (!gl_client_va_mask || !max_verts)
		return;
	int32_t cur_vao = c64_gfx_host_gl_get_int(C64_GL_VERTEX_ARRAY_BINDING, 0);
	for (uint32_t idx = 0; idx < 32u; ++idx) {
		if (!(gl_client_va_mask & (1u << idx)))
			continue;
		const gl_client_va_entry *va = &gl_client_va[idx];
		if (!va->active || va->vao != cur_vao || !va->host_fn)
			continue;
		size_t elem_sz = gl_type_size(va->type);
		size_t comps = (va->size > 0 && va->size <= 4) ? (size_t)va->size : 4u;
		size_t attr_bytes = (va->type == C64_GL_UNSIGNED_INT_2_10_10_10_REV) ? 4u : comps * elem_sz;
		size_t step = va->stride > 0 ? (size_t)va->stride : attr_bytes;
		size_t total = (max_verts > 1u ? (size_t)(max_verts - 1u) * step : 0u) + attr_bytes;
		if (!total || total > C64_GFX_BOUNCE_MAX)
			continue;
		const void *buf = c64_gfx_read_buf(f, va->guest_ptr, total, &owned[idx]);
		if (!buf)
			continue;
		if (va->is_int) {
			void (*fn)(uint32_t, int32_t, uint32_t, int32_t, const void *);
			memcpy(&fn, &va->host_fn, sizeof(fn));
			fn(idx, va->size, va->type, va->stride, buf);
		} else {
			void (*fn)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *);
			memcpy(&fn, &va->host_fn, sizeof(fn));
			fn(idx, va->size, va->type, va->norm, va->stride, buf);
		}
	}
}

static void gl_free_client_va(void *owned[32]) {
	if (!gl_client_va_mask)
		return;
	for (uint32_t idx = 0; idx < 32u; ++idx)
		free(owned[idx]);
}

static const void *gl_stage_indices(c64_native_frame *f, int32_t count, uint32_t type,
									uint64_t idx_g, void **owned_out, uint64_t *max_vert_out) {
	*owned_out = nullptr;
	if (max_vert_out)
		*max_vert_out = 0;
	if (!idx_g || idx_g < 0x10000u)
		return (const void *)(uintptr_t)idx_g;
	if (c64_gfx_host_gl_get_int(C64_GL_ELEMENT_ARRAY_BUFFER_BINDING, 0) != 0)
		return (const void *)(uintptr_t)idx_g;
	if (count <= 0)
		return nullptr;
	size_t isz = (type == C64_GL_UNSIGNED_BYTE) ? 1u : (type == C64_GL_UNSIGNED_SHORT ? 2u : 4u);
	size_t bytes = (size_t)count * isz;
	const void *buf = c64_gfx_read_buf(f, idx_g, bytes, owned_out);
	if (buf && max_vert_out && gl_client_va_mask) {
		uint64_t mx = 0;
		if (isz == 1u) {
			const uint8_t *p = buf;
			for (int32_t i = 0; i < count; ++i)
				if (p[i] > mx)
					mx = p[i];
		} else if (isz == 2u) {
			const uint16_t *p = buf;
			for (int32_t i = 0; i < count; ++i)
				if (p[i] > mx)
					mx = p[i];
		} else {
			const uint32_t *p = buf;
			for (int32_t i = 0; i < count; ++i)
				if (p[i] > mx)
					mx = p[i];
		}
		*max_vert_out = mx + 1u;
	}
	return buf;
}

static uint64_t thunk_gl_draw_arrays(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	int32_t first = (int32_t)f->ctx->x[1];
	int32_t count = (int32_t)f->ctx->x[2];
	void *owned[32] = {0};
	if (gl_client_va_mask && count > 0 && first >= 0)
		gl_stage_client_va(f, (uint64_t)first + (uint64_t)count, owned);
	void (*fn)(uint32_t, int32_t, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, first, count);
	gl_free_client_va(owned);
	return 1;
}

static uint64_t thunk_gl_draw_arrays_instanced(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	int32_t first = (int32_t)f->ctx->x[1];
	int32_t count = (int32_t)f->ctx->x[2];
	int32_t inst = (int32_t)f->ctx->x[3];
	void *owned[32] = {0};
	if (gl_client_va_mask && count > 0 && first >= 0) {
		uint64_t nv = (uint64_t)first + (uint64_t)count;
		if (inst > 0 && (uint64_t)inst > nv)
			nv = (uint64_t)inst;
		gl_stage_client_va(f, nv, owned);
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, first, count, inst);
	gl_free_client_va(owned);
	return 1;
}

static uint64_t thunk_gl_draw_elements(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint32_t type = (uint32_t)f->ctx->x[2];
	uint64_t idx_g = f->ctx->x[3];
	void *idx_owned = nullptr;
	uint64_t max_v = 0;
	const void *idx_p = gl_stage_indices(f, count, type, idx_g, &idx_owned, &max_v);
	void *va_owned[32] = {0};
	if (gl_client_va_mask) {
		uint64_t nv = max_v ? max_v : (count > 0 ? (uint64_t)count : 0u);
		if (nv)
			gl_stage_client_va(f, nv, va_owned);
	}
	void (*fn)(uint32_t, int32_t, uint32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, count, type, idx_p);
	gl_free_client_va(va_owned);
	free(idx_owned);
	return 1;
}

static uint64_t thunk_gl_draw_elements_instanced(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint32_t type = (uint32_t)f->ctx->x[2];
	uint64_t idx_g = f->ctx->x[3];
	int32_t inst = (int32_t)f->ctx->x[4];
	void *idx_owned = nullptr;
	uint64_t max_v = 0;
	const void *idx_p = gl_stage_indices(f, count, type, idx_g, &idx_owned, &max_v);
	void *va_owned[32] = {0};
	if (gl_client_va_mask) {
		uint64_t nv = max_v ? max_v : (count > 0 ? (uint64_t)count : 0u);
		if (inst > 0 && (uint64_t)inst > nv)
			nv = (uint64_t)inst;
		if (nv)
			gl_stage_client_va(f, nv, va_owned);
	}
	void (*fn)(uint32_t, int32_t, uint32_t, const void *, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, count, type, idx_p, inst);
	gl_free_client_va(va_owned);
	free(idx_owned);
	return 1;
}

static uint64_t thunk_gl_draw_range_elements(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	uint32_t start = (uint32_t)f->ctx->x[1];
	uint32_t end = (uint32_t)f->ctx->x[2];
	int32_t count = (int32_t)f->ctx->x[3];
	uint32_t type = (uint32_t)f->ctx->x[4];
	uint64_t idx_g = f->ctx->x[5];
	void *idx_owned = nullptr;
	uint64_t max_v = (uint64_t)end + 1u;
	const void *idx_p = gl_stage_indices(f, count, type, idx_g, &idx_owned, nullptr);
	void *va_owned[32] = {0};
	if (gl_client_va_mask && max_v)
		gl_stage_client_va(f, max_v, va_owned);
	void (*fn)(uint32_t, uint32_t, uint32_t, int32_t, uint32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, start, end, count, type, idx_p);
	gl_free_client_va(va_owned);
	free(idx_owned);
	return 1;
}

static uint64_t thunk_gl_draw_elements_base_vertex(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint32_t type = (uint32_t)f->ctx->x[2];
	uint64_t idx_g = f->ctx->x[3];
	int32_t basev = (int32_t)f->ctx->x[4];
	void *idx_owned = nullptr;
	uint64_t max_v = 0;
	const void *idx_p = gl_stage_indices(f, count, type, idx_g, &idx_owned, &max_v);
	void *va_owned[32] = {0};
	if (gl_client_va_mask && max_v && basev >= 0)
		gl_stage_client_va(f, max_v + (uint64_t)basev, va_owned);
	void (*fn)(uint32_t, int32_t, uint32_t, const void *, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, count, type, idx_p, basev);
	gl_free_client_va(va_owned);
	free(idx_owned);
	return 1;
}

static uint64_t thunk_gl_draw_range_elements_bv(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	uint32_t start = (uint32_t)f->ctx->x[1];
	uint32_t end = (uint32_t)f->ctx->x[2];
	int32_t count = (int32_t)f->ctx->x[3];
	uint32_t type = (uint32_t)f->ctx->x[4];
	uint64_t idx_g = f->ctx->x[5];
	int32_t basev = (int32_t)f->ctx->x[6];
	void *idx_owned = nullptr;
	const void *idx_p = gl_stage_indices(f, count, type, idx_g, &idx_owned, nullptr);
	void *va_owned[32] = {0};
	if (gl_client_va_mask && basev >= 0)
		gl_stage_client_va(f, (uint64_t)end + 1u + (uint64_t)basev, va_owned);
	void (*fn)(uint32_t, uint32_t, uint32_t, int32_t, uint32_t, const void *, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, start, end, count, type, idx_p, basev);
	gl_free_client_va(va_owned);
	free(idx_owned);
	return 1;
}

static uint64_t thunk_gl_draw_elements_inst_bv(c64_native_frame *f, void *host_sym) {
	uint32_t mode = (uint32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint32_t type = (uint32_t)f->ctx->x[2];
	uint64_t idx_g = f->ctx->x[3];
	int32_t inst = (int32_t)f->ctx->x[4];
	int32_t basev = (int32_t)f->ctx->x[5];
	void *idx_owned = nullptr;
	uint64_t max_v = 0;
	const void *idx_p = gl_stage_indices(f, count, type, idx_g, &idx_owned, &max_v);
	void *va_owned[32] = {0};
	if (gl_client_va_mask && max_v && basev >= 0)
		gl_stage_client_va(f, max_v + (uint64_t)basev, va_owned);
	void (*fn)(uint32_t, int32_t, uint32_t, const void *, int32_t, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(mode, count, type, idx_p, inst, basev);
	gl_free_client_va(va_owned);
	free(idx_owned);
	return 1;
}

/* --- libGLESv2.so.2 Descriptor Table (GLES 2.0–3.2) --- */

static const c64_host_sym_desc gl_syms[] = {
	/* Queries & State */
	{"glGetError", "u:", nullptr, false},
	{"glGetGraphicsResetStatus", "u:", nullptr, false},
	{"glGetString", "s:u", nullptr, false},
	{"glGetStringi", "s:uu", nullptr, false},
	{"glGetIntegerv", nullptr, c64_thunk_gl_get_i32_16, false},
	{"glGetInteger64v", nullptr, c64_thunk_gl_get_i64_4, false},
	{"glGetIntegeri_v", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetInteger64i_v", nullptr, c64_thunk_gl_get_2u_i64, false},
	{"glGetFloatv", nullptr, c64_thunk_gl_get_i32_16, false},
	{"glGetBooleanv", nullptr, c64_thunk_gl_get_i32_16, false},
	{"glGetBooleani_v", nullptr, c64_thunk_gl_get_2u_u8, false},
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
	{"glClearBufferiv", nullptr, c64_thunk_gl_clear_buffer_v, false},
	{"glClearBufferuiv", nullptr, c64_thunk_gl_clear_buffer_v, false},
	{"glClearBufferfv", nullptr, c64_thunk_gl_clear_buffer_v, false},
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
	{"glPixelStorei", nullptr, thunk_gl_pixel_storei, false},
	{"glHint", "v:uu", nullptr, false},
	{"glFlush", "v:", nullptr, false},
	{"glFinish", "v:", nullptr, false},
	{"glReadPixels", nullptr, thunk_gl_read_pixels, false},
	{"glReadnPixels", nullptr, thunk_gl_readn_pixels, false},
	{"glReadBuffer", "v:u", nullptr, false},
	/* Buffers & Vertex Arrays (GLES 2.0–3.2) */
	{"glGenBuffers", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteBuffers", nullptr, c64_thunk_gl_del_buffers, false},
	{"glIsBuffer", "u:u", nullptr, false},
	{"glBindBuffer", nullptr, thunk_gl_bind_buffer, false},
	{"glBindBufferBase", "v:uuu", nullptr, false},
	{"glBindBufferRange", "v:uuull", nullptr, false},
	{"glBufferData", nullptr, thunk_gl_buffer_data, false},
	{"glBufferStorageEXT", nullptr, thunk_gl_buffer_data, false},
	{"glBufferSubData", nullptr, thunk_gl_buffer_sub_data, false},
	{"glCopyBufferSubData", "v:uulll", nullptr, false},
	{"glMapBufferRange", nullptr, thunk_gl_map_buffer_range, false},
	{"glUnmapBuffer", nullptr, thunk_gl_unmap_buffer, false},
	{"glFlushMappedBufferRange", "v:ull", nullptr, false},
	{"glGetBufferParameteriv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetBufferParameteri64v", nullptr, c64_thunk_gl_get_2u_i64, false},
	{"glGetBufferPointerv", nullptr, thunk_gl_get_buffer_pointerv, false},
	{"glGenVertexArrays", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteVertexArrays", nullptr, c64_thunk_gl_del_objs, false},
	{"glIsVertexArray", "u:u", nullptr, false},
	{"glBindVertexArray", "v:u", nullptr, false},
	{"glEnableVertexAttribArray", "v:u", nullptr, false},
	{"glDisableVertexAttribArray", "v:u", nullptr, false},
	{"glVertexAttribPointer", nullptr, thunk_gl_vertex_attrib_pointer, false},
	{"glVertexAttribIPointer", nullptr, thunk_gl_vertex_attrib_ipointer, false},
	{"glVertexAttribDivisor", "v:uu", nullptr, false},
	{"glVertexAttrib1f", "v:uf", nullptr, false},
	{"glVertexAttrib2f", "v:uff", nullptr, false},
	{"glVertexAttrib3f", "v:ufff", nullptr, false},
	{"glVertexAttrib4f", "v:uffff", nullptr, false},
	{"glVertexAttrib1fv", nullptr, c64_thunk_gl_set_1u_v4, false},
	{"glVertexAttrib2fv", nullptr, c64_thunk_gl_set_1u_v4, false},
	{"glVertexAttrib3fv", nullptr, c64_thunk_gl_set_1u_v4, false},
	{"glVertexAttrib4fv", nullptr, c64_thunk_gl_set_1u_v4, false},
	{"glVertexAttribI4i", "v:uiiii", nullptr, false},
	{"glVertexAttribI4ui", "v:uuuuu", nullptr, false},
	{"glVertexAttribI4iv", nullptr, c64_thunk_gl_set_1u_v4, false},
	{"glVertexAttribI4uiv", nullptr, c64_thunk_gl_set_1u_v4, false},
	{"glGetVertexAttribfv", nullptr, c64_thunk_gl_get_2u_v4, false},
	{"glGetVertexAttribiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetVertexAttribIiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetVertexAttribIuiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glBindVertexBuffer", "v:uuli", nullptr, false},
	{"glVertexAttribFormat", "v:uiuuu", nullptr, false},
	{"glVertexAttribIFormat", "v:uiuu", nullptr, false},
	{"glVertexAttribBinding", "v:uu", nullptr, false},
	{"glVertexBindingDivisor", "v:uu", nullptr, false},
	/* Textures & Samplers (GLES 2.0–3.2) */
	{"glGenTextures", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteTextures", nullptr, c64_thunk_gl_del_objs, false},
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
	{"glTexParameteriv", nullptr, c64_thunk_gl_set_2u_v4, false},
	{"glTexParameterfv", nullptr, c64_thunk_gl_set_2u_v4, false},
	{"glTexParameterIiv", nullptr, c64_thunk_gl_set_2u_v4, false},
	{"glTexParameterIuiv", nullptr, c64_thunk_gl_set_2u_v4, false},
	{"glGetTexParameteriv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetTexParameterfv", nullptr, c64_thunk_gl_get_2u_v4, false},
	{"glGetTexLevelParameteriv", nullptr, c64_thunk_gl_get_3u_i32, false},
	{"glGetTexLevelParameterfv", nullptr, c64_thunk_gl_get_3u_i32, false},
	{"glGenerateMipmap", "v:u", nullptr, false},
	{"glGenSamplers", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteSamplers", nullptr, c64_thunk_gl_del_objs, false},
	{"glIsSampler", "u:u", nullptr, false},
	{"glBindSampler", "v:uu", nullptr, false},
	{"glSamplerParameteri", "v:uui", nullptr, false},
	{"glSamplerParameterf", "v:uuf", nullptr, false},
	{"glSamplerParameteriv", nullptr, c64_thunk_gl_set_2u_v4, false},
	{"glSamplerParameterfv", nullptr, c64_thunk_gl_set_2u_v4, false},
	{"glGetSamplerParameteriv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetSamplerParameterfv", nullptr, c64_thunk_gl_get_2u_v4, false},
	{"glEGLImageTargetTexture2DOES", "v:ul", nullptr, false},
	{"glEGLImageTargetRenderbufferStorageOES", "v:ul", nullptr, false},
	/* Framebuffers & Renderbuffers (GLES 2.0–3.2) */
	{"glGenFramebuffers", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteFramebuffers", nullptr, c64_thunk_gl_del_objs, false},
	{"glIsFramebuffer", "u:u", nullptr, false},
	{"glBindFramebuffer", "v:uu", nullptr, false},
	{"glFramebufferTexture2D", "v:uuuui", nullptr, false},
	{"glFramebufferTexture2DMultisampleEXT", "v:uuuuii", nullptr, false},
	{"glFramebufferTexture3DOES", "v:uuuuii", nullptr, false},
	{"glFramebufferTextureLayer", "v:uuuii", nullptr, false},
	{"glFramebufferTexture", "v:uuui", nullptr, false},
	{"glFramebufferRenderbuffer", "v:uuuu", nullptr, false},
	{"glFramebufferParameteri", "v:uui", nullptr, false},
	{"glGetFramebufferParameteriv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetFramebufferAttachmentParameteriv", nullptr, c64_thunk_gl_get_3u_i32, false},
	{"glCheckFramebufferStatus", "u:u", nullptr, false},
	{"glBlitFramebuffer", "v:iiiiiiiiuu", nullptr, false},
	{"glDrawBuffers", nullptr, c64_thunk_gl_del_objs, false},
	{"glInvalidateFramebuffer", nullptr, c64_thunk_gl_u_i_u32p, false},
	{"glDiscardFramebufferEXT", nullptr, c64_thunk_gl_u_i_u32p, false},
	{"glInvalidateSubFramebuffer", nullptr, c64_thunk_gl_invalidate_sub_fb, false},
	{"glGenRenderbuffers", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteRenderbuffers", nullptr, c64_thunk_gl_del_objs, false},
	{"glIsRenderbuffer", "u:u", nullptr, false},
	{"glBindRenderbuffer", "v:uu", nullptr, false},
	{"glRenderbufferStorage", "v:uuii", nullptr, false},
	{"glRenderbufferStorageMultisample", "v:uiuii", nullptr, false},
	{"glGetRenderbufferParameteriv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetInternalformativ", nullptr, c64_thunk_gl_get_internalformativ, false},
	{"glGetMultisamplefv", nullptr, c64_thunk_gl_get_2u_v4, false},
	/* Shaders, Programs, Pipelines & Compute (GLES 2.0–3.2) */
	{"glCreateShader", "u:u", nullptr, false},
	{"glDeleteShader", "v:u", nullptr, false},
	{"glIsShader", "u:u", nullptr, false},
	{"glShaderSource", nullptr, c64_thunk_gl_shader_source, false},
	{"glCompileShader", "v:u", nullptr, false},
	{"glReleaseShaderCompiler", "v:", nullptr, false},
	{"glGetShaderiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetShaderInfoLog", nullptr, c64_thunk_gl_info_log, false},
	{"glGetShaderSource", nullptr, c64_thunk_gl_info_log, false},
	{"glGetShaderPrecisionFormat", nullptr, c64_thunk_gl_get_shader_precision, false},
	{"glCreateProgram", "u:", nullptr, false},
	{"glDeleteProgram", "v:u", nullptr, false},
	{"glIsProgram", "u:u", nullptr, false},
	{"glAttachShader", "v:uu", nullptr, false},
	{"glDetachShader", "v:uu", nullptr, false},
	{"glLinkProgram", "v:u", nullptr, false},
	{"glValidateProgram", "v:u", nullptr, false},
	{"glUseProgram", "v:u", nullptr, false},
	{"glGetProgramiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetProgramInfoLog", nullptr, c64_thunk_gl_info_log, false},
	{"glGetAttachedShaders", "v:uiww", nullptr, false},
	{"glGetActiveAttrib", nullptr, c64_thunk_gl_get_active_var, false},
	{"glGetActiveUniform", nullptr, c64_thunk_gl_get_active_var, false},
	{"glGetUniformLocation", nullptr, c64_thunk_gl_get_loc, false},
	{"glGetAttribLocation", nullptr, c64_thunk_gl_get_loc, false},
	{"glBindAttribLocation", nullptr, c64_thunk_gl_bind_attrib_loc, false},
	{"glBindFragDataLocationEXT", nullptr, c64_thunk_gl_bind_attrib_loc, false},
	{"glBindFragDataLocationIndexedEXT", nullptr, c64_thunk_gl_bind_frag_data_loc_indexed, false},
	{"glGetFragDataIndexEXT", nullptr, c64_thunk_gl_get_loc, false},
	{"glGetProgramResourceLocationIndexEXT", nullptr, c64_thunk_gl_get_prog_res_loc_index, false},
	{"glClipControlEXT", "v:uu", nullptr, false},
	{"glGetUniformBlockIndex", nullptr, c64_thunk_gl_get_u32_by_name, false},
	{"glUniformBlockBinding", "v:uuu", nullptr, false},
	{"glGetUniformIndices", "v:uipw", nullptr, false},
	{"glGetActiveUniformsiv", nullptr, c64_thunk_gl_get_active_uniformsiv, false},
	{"glGetActiveUniformBlockiv", nullptr, c64_thunk_gl_get_3u_i32, false},
	{"glGetActiveUniformBlockName", nullptr, c64_thunk_gl_get_active_ubo_name, false},
	{"glGetUniformfv", nullptr, c64_thunk_gl_get_2u_v4, false},
	{"glGetUniformiv", nullptr, c64_thunk_gl_get_2u_v4, false},
	{"glGetUniformuiv", nullptr, c64_thunk_gl_get_2u_v4, false},
	{"glGetProgramBinary", nullptr, c64_thunk_gl_get_prog_bin, false},
	{"glProgramBinary", nullptr, c64_thunk_gl_prog_bin, false},
	{"glProgramParameteri", "v:uui", nullptr, false},
	{"glUseProgramStages", "v:uuu", nullptr, false},
	{"glActiveShaderProgram", "v:uu", nullptr, false},
	{"glBindProgramPipeline", "v:u", nullptr, false},
	{"glDeleteProgramPipelines", nullptr, c64_thunk_gl_del_objs, false},
	{"glGenProgramPipelines", nullptr, c64_thunk_gl_gen_objs, false},
	{"glIsProgramPipeline", "u:u", nullptr, false},
	{"glGetProgramPipelineiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glValidateProgramPipeline", "v:u", nullptr, false},
	{"glGetProgramPipelineInfoLog", nullptr, c64_thunk_gl_info_log, false},
	{"glDispatchCompute", "v:uuu", nullptr, false},
	{"glDispatchComputeIndirect", "v:l", nullptr, false},
	{"glMemoryBarrier", "v:u", nullptr, false},
	{"glMemoryBarrierByRegion", "v:u", nullptr, false},
	{"glBindImageTexture", "v:uuiuiuu", nullptr, false},
	{"glGetProgramInterfaceiv", nullptr, c64_thunk_gl_get_3u_i32, false},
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
	{"glUniform1iv", nullptr, c64_thunk_gl_uvec1, false},
	{"glUniform2iv", nullptr, c64_thunk_gl_uvec2, false},
	{"glUniform3iv", nullptr, c64_thunk_gl_uvec3, false},
	{"glUniform4iv", nullptr, c64_thunk_gl_uvec4, false},
	{"glUniform1uiv", nullptr, c64_thunk_gl_uvec1, false},
	{"glUniform2uiv", nullptr, c64_thunk_gl_uvec2, false},
	{"glUniform3uiv", nullptr, c64_thunk_gl_uvec3, false},
	{"glUniform4uiv", nullptr, c64_thunk_gl_uvec4, false},
	{"glUniform1fv", nullptr, c64_thunk_gl_uvec1, false},
	{"glUniform2fv", nullptr, c64_thunk_gl_uvec2, false},
	{"glUniform3fv", nullptr, c64_thunk_gl_uvec3, false},
	{"glUniform4fv", nullptr, c64_thunk_gl_uvec4, false},
	{"glUniformMatrix2fv", nullptr, c64_thunk_gl_umat4, false},
	{"glUniformMatrix3fv", nullptr, c64_thunk_gl_umat9, false},
	{"glUniformMatrix4fv", nullptr, c64_thunk_gl_umat16, false},
	{"glUniformMatrix2x3fv", nullptr, c64_thunk_gl_umat6, false},
	{"glUniformMatrix3x2fv", nullptr, c64_thunk_gl_umat6, false},
	{"glUniformMatrix2x4fv", nullptr, c64_thunk_gl_umat8, false},
	{"glUniformMatrix4x2fv", nullptr, c64_thunk_gl_umat8, false},
	{"glUniformMatrix3x4fv", nullptr, c64_thunk_gl_umat12, false},
	{"glUniformMatrix4x3fv", nullptr, c64_thunk_gl_umat12, false},
	/* Drawing, Queries, Transform Feedback, Sync & Debug */
	{"glDrawArrays", nullptr, thunk_gl_draw_arrays, false},
	{"glDrawArraysInstanced", nullptr, thunk_gl_draw_arrays_instanced, false},
	{"glDrawArraysIndirect", "v:uo", nullptr, false},
	{"glDrawElements", nullptr, thunk_gl_draw_elements, false},
	{"glDrawElementsInstanced", nullptr, thunk_gl_draw_elements_instanced, false},
	{"glDrawRangeElements", nullptr, thunk_gl_draw_range_elements, false},
	{"glDrawElementsIndirect", "v:uuo", nullptr, false},
	{"glDrawElementsBaseVertex", nullptr, thunk_gl_draw_elements_base_vertex, false},
	{"glDrawRangeElementsBaseVertex", nullptr, thunk_gl_draw_range_elements_bv, false},
	{"glDrawElementsInstancedBaseVertex", nullptr, thunk_gl_draw_elements_inst_bv, false},
	{"glGenQueries", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteQueries", nullptr, c64_thunk_gl_del_objs, false},
	{"glIsQuery", "u:u", nullptr, false},
	{"glBeginQuery", "v:uu", nullptr, false},
	{"glEndQuery", "v:u", nullptr, false},
	{"glGetQueryiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGetQueryObjectuiv", nullptr, c64_thunk_gl_get_obj_iv, false},
	{"glGenTransformFeedbacks", nullptr, c64_thunk_gl_gen_objs, false},
	{"glDeleteTransformFeedbacks", nullptr, c64_thunk_gl_del_objs, false},
	{"glBindTransformFeedback", "v:uu", nullptr, false},
	{"glIsTransformFeedback", "u:u", nullptr, false},
	{"glBeginTransformFeedback", "v:u", nullptr, false},
	{"glEndTransformFeedback", "v:", nullptr, false},
	{"glPauseTransformFeedback", "v:", nullptr, false},
	{"glResumeTransformFeedback", "v:", nullptr, false},
	{"glGetTransformFeedbackVarying", nullptr, c64_thunk_gl_get_active_var, false},
	{"glFenceSync", "l:uu", nullptr, false},
	{"glIsSync", "u:l", nullptr, false},
	{"glDeleteSync", "v:l", nullptr, false},
	{"glClientWaitSync", "u:lul", nullptr, false},
	{"glWaitSync", "v:lul", nullptr, false},
	{"glGetSynciv", nullptr, c64_thunk_gl_get_synciv, false},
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
	/* Resolve ABI-identical EXT/OES/KHR extension aliases of core GLES 3.2
		entry points (used by guest ANGLE's GLES-over-EGL loader). */
	size_t len = strlen(name);
	if (len > 5u && (!strcmp(name + len - 3u, "EXT") || !strcmp(name + len - 3u, "OES") ||
					!strcmp(name + len - 3u, "KHR"))) {
		size_t base_len = len - 3u;
		for (size_t i = 0; i < sizeof(gl_syms) / sizeof(*gl_syms); ++i)
			if (strlen(gl_syms[i].name) == base_len && !memcmp(gl_syms[i].name, name, base_len))
				return &gl_syms[i];
	}
	return nullptr;
}
