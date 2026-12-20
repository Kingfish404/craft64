#define _GNU_SOURCE
#include "bridge/graphics/internal.h"

/* --- Thread-Local GL Pixel-Store & PBO Shadow Cache --- */

typedef struct {
	bool valid;
	void *ctx;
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

void c64_gl_shadow_invalidate(void) {
	gl_shadow.valid = false;
	gl_shadow.ctx = nullptr;
	c64_gl_client_va_invalidate();
}

static void gl_shadow_ensure(void);

bool c64_gl_shadow_pack_state(void *cur_ctx, int32_t *pack_pbo, int32_t *align, int32_t *row_len,
							int32_t *skip_rows, int32_t *skip_px) {
	if (!cur_ctx)
		return false;
	gl_shadow_ensure();
	if (!gl_shadow.valid || gl_shadow.ctx != cur_ctx)
		return false;
	*pack_pbo = gl_shadow.pack_pbo;
	*align = gl_shadow.pack_align;
	*row_len = gl_shadow.pack_row_len;
	*skip_rows = gl_shadow.pack_skip_rows;
	*skip_px = gl_shadow.pack_skip_px;
	return true;
}

static void gl_shadow_ensure(void) {
	void *cur = c64_gfx_api.egl_get_current_context ? c64_gfx_api.egl_get_current_context() : nullptr;
	if (gl_shadow.valid && gl_shadow.ctx == cur)
		return;
	if (gl_shadow.ctx && gl_shadow.ctx != cur)
		c64_gl_client_va_invalidate();
	gl_shadow.ctx = cur;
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

uint64_t c64_thunk_gl_pixel_storei(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_bind_buffer(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_buffer_data(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_buffer_sub_data(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_tex_image_2d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_tex_sub_image_2d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_tex_image_3d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_tex_sub_image_3d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_compressed_tex_2d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_compressed_tex_sub_2d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_compressed_tex_3d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_compressed_tex_sub_3d(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_read_pixels(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_readn_pixels(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_clear_tex_image(c64_native_frame *f, void *host_sym) {
	uint32_t texture = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	uint32_t format = (uint32_t)f->ctx->x[2];
	uint32_t type = (uint32_t)f->ctx->x[3];
	uint64_t data_g = f->ctx->x[4];
	void *owned = nullptr;
	const void *data = nullptr;
	if (data_g) {
		size_t bpp = gl_bytes_per_pixel(format, type);
		data = c64_gfx_read_buf(f, data_g, bpp, &owned);
		if (!data)
			return 0;
	}
	void (*fn)(uint32_t, int32_t, uint32_t, uint32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(texture, level, format, type, data);
	free(owned);
	return 1;
}

uint64_t c64_thunk_gl_clear_tex_sub_image(c64_native_frame *f, void *host_sym) {
	uint32_t texture = (uint32_t)f->ctx->x[0];
	int32_t level = (int32_t)f->ctx->x[1];
	int32_t xoff = (int32_t)f->ctx->x[2];
	int32_t yoff = (int32_t)f->ctx->x[3];
	int32_t zoff = (int32_t)f->ctx->x[4];
	int32_t w = (int32_t)f->ctx->x[5];
	int32_t h = (int32_t)f->ctx->x[6];
	int32_t d = (int32_t)f->ctx->x[7];
	uint32_t format = (uint32_t)c64_thunk_read_arg(f, 8);
	uint32_t type = (uint32_t)c64_thunk_read_arg(f, 9);
	uint64_t data_g = c64_thunk_read_arg(f, 10);
	void *owned = nullptr;
	const void *data = nullptr;
	if (data_g) {
		size_t bpp = gl_bytes_per_pixel(format, type);
		data = c64_gfx_read_buf(f, data_g, bpp, &owned);
		if (!data)
			return 0;
	}
	void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t,
			uint32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(texture, level, xoff, yoff, zoff, w, h, d, format, type, data);
	free(owned);
	return 1;
}

