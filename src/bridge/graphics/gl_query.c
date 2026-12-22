#define _GNU_SOURCE
#include "bridge/graphics/internal.h"

/* --- High-VA-Safe GLES Array/Query/Uniform/Shader Marshallers --- */

uint64_t c64_thunk_gl_gen_objs(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_del_objs(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_del_buffers(c64_native_frame *f, void *host_sym) {
	uint64_t ok = c64_thunk_gl_del_objs(f, host_sym);
	c64_gl_shadow_invalidate();
	return ok;
}

uint64_t c64_thunk_gl_u_i_u32p(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_invalidate_sub_fb(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t n = (int32_t)f->ctx->x[1];
	uint64_t src_g = f->ctx->x[2];
	int32_t x = (int32_t)f->ctx->x[3];
	int32_t y = (int32_t)f->ctx->x[4];
	int32_t w = (int32_t)f->ctx->x[5];
	int32_t h = (int32_t)f->ctx->x[6];
	void (*fn)(uint32_t, int32_t, const uint32_t *, int32_t, int32_t, int32_t, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	if (n <= 0 || !src_g) {
		fn(target, n, nullptr, x, y, w, h);
		return 1;
	}
	if (n > 65536)
		return 0;
	void *owned = nullptr;
	const uint32_t *src = c64_gfx_read_buf(f, src_g, (size_t)n * sizeof(uint32_t), &owned);
	if (!src)
		return 0;
	fn(target, n, src, x, y, w, h);
	free(owned);
	return 1;
}

static size_t gl_varlen_query_count(uint32_t pname) {
	if (pname == 0x86A3u /* GL_COMPRESSED_TEXTURE_FORMATS */) {
		int32_t n = c64_gfx_host_gl_get_int(0x86A2u /* GL_NUM_COMPRESSED_TEXTURE_FORMATS */, 0);
		return n > 0 && n <= 4096 ? (size_t)n : 0u;
	}
	if (pname == 0x8DF8u /* GL_SHADER_BINARY_FORMATS */) {
		int32_t n = c64_gfx_host_gl_get_int(0x8DF9u /* GL_NUM_SHADER_BINARY_FORMATS */, 0);
		return n > 0 && n <= 4096 ? (size_t)n : 0u;
	}
	if (pname == 0x87FFu /* GL_PROGRAM_BINARY_FORMATS */) {
		int32_t n = c64_gfx_host_gl_get_int(0x87FEu /* GL_NUM_PROGRAM_BINARY_FORMATS */, 0);
		return n > 0 && n <= 4096 ? (size_t)n : 0u;
	}
	return 0u;
}

uint64_t c64_thunk_gl_get_i32_16(c64_native_frame *f, void *host_sym) {
	uint32_t pname = (uint32_t)f->ctx->x[0];
	uint64_t dst_g = f->ctx->x[1];
	if (!dst_g)
		return 1;
	void (*fn)(uint32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	size_t var_n = gl_varlen_query_count(pname);
	if (var_n > 16u) {
		size_t bytes = var_n * sizeof(int32_t);
		void *owned = nullptr;
		int32_t *buf = c64_gfx_write_begin(f, dst_g, bytes, &owned);
		if (!buf)
			return 0;
		fn(pname, buf);
		c64_gfx_write_commit(f, dst_g, bytes, owned);
		return 1;
	}
	void *direct = c64_thunk_g2h(f, dst_g, 64, true);
	if (direct) {
		fn(pname, direct);
		return 1;
	}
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

uint64_t c64_thunk_gl_get_u8_16(c64_native_frame *f, void *host_sym) {
	uint32_t pname = (uint32_t)f->ctx->x[0];
	uint64_t dst_g = f->ctx->x[1];
	if (!dst_g)
		return 1;
	void (*fn)(uint32_t, uint8_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	size_t var_n = gl_varlen_query_count(pname);
	if (var_n > 16u) {
		void *owned = nullptr;
		uint8_t *buf = c64_gfx_write_begin(f, dst_g, var_n, &owned);
		if (!buf)
			return 0;
		fn(pname, buf);
		c64_gfx_write_commit(f, dst_g, var_n, owned);
		return 1;
	}
	void *direct = c64_thunk_g2h(f, dst_g, 16, true);
	if (direct) {
		fn(pname, direct);
		return 1;
	}
	uint8_t tmp[16] = {0};
	size_t readable = 16;
	while (readable > 1 && c64_vm_read(f->vm, dst_g, tmp, readable, nullptr) != C64_OK)
		readable /= 2;
	if (readable == 1 && c64_vm_read(f->vm, dst_g, tmp, 1, nullptr) != C64_OK)
		return 0;
	fn(pname, tmp);
	(void)c64_vm_write(f->vm, dst_g, tmp, readable, nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_obj_iv(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint32_t a1 = (uint32_t)f->ctx->x[1];
	uint64_t dst_g = f->ctx->x[2];
	if (!dst_g)
		return 1;
	int32_t tmp[4] = {0};
	void (*fn)(uint32_t, uint32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(a0, a1, tmp);
	size_t count = (a1 == 0x8626u /* GL_CURRENT_VERTEX_ATTRIB */ ||
					a1 == 0x1004u /* GL_TEXTURE_BORDER_COLOR */)
						? 4u
					: (a1 == 0x8267u /* GL_COMPUTE_WORK_GROUP_SIZE */) ? 3u
																		: 1u;
	(void)c64_vm_write(f->vm, dst_g, tmp, count * sizeof(int32_t), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_2u_i32(c64_native_frame *f, void *host_sym) {
	uint32_t pname = (uint32_t)f->ctx->x[0];
	uint32_t idx = (uint32_t)f->ctx->x[1];
	uint64_t dst_g = f->ctx->x[2];
	if (!dst_g)
		return 1;
	int32_t tmp[4] = {0};
	void (*fn)(uint32_t, uint32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(pname, idx, tmp);
	size_t count = pname == 0x0C23u /* GL_COLOR_WRITEMASK */ ? 4u : 1u;
	(void)c64_vm_write(f->vm, dst_g, tmp, count * sizeof(int32_t), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_i64_4(c64_native_frame *f, void *host_sym) {
	uint32_t pname = (uint32_t)f->ctx->x[0];
	uint64_t dst_g = f->ctx->x[1];
	if (!dst_g)
		return 1;
	void (*fn)(uint32_t, int64_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	size_t var_n = gl_varlen_query_count(pname);
	if (var_n > 4u) {
		size_t bytes = var_n * sizeof(int64_t);
		void *owned = nullptr;
		int64_t *buf = c64_gfx_write_begin(f, dst_g, bytes, &owned);
		if (!buf)
			return 0;
		fn(pname, buf);
		c64_gfx_write_commit(f, dst_g, bytes, owned);
		return 1;
	}
	void *direct = c64_thunk_g2h(f, dst_g, 32, true);
	if (direct) {
		fn(pname, direct);
		return 1;
	}
	int64_t tmp[4] = {0};
	size_t readable = 32;
	while (readable > 8 && c64_vm_read(f->vm, dst_g, tmp, readable, nullptr) != C64_OK)
		readable /= 2;
	if (readable == 8 && c64_vm_read(f->vm, dst_g, tmp, 8, nullptr) != C64_OK)
		return 0;
	fn(pname, tmp);
	(void)c64_vm_write(f->vm, dst_g, tmp, readable, nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_2u_i64(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint32_t a1 = (uint32_t)f->ctx->x[1];
	uint64_t dst_g = f->ctx->x[2];
	if (!dst_g)
		return 1;
	int64_t tmp[4] = {0};
	void (*fn)(uint32_t, uint32_t, int64_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(a0, a1, tmp);
	size_t count = a0 == 0x0C23u /* GL_COLOR_WRITEMASK */ ? 4u : 1u;
	(void)c64_vm_write(f->vm, dst_g, tmp, count * sizeof(int64_t), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_2u_u8(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint32_t a1 = (uint32_t)f->ctx->x[1];
	uint64_t dst_g = f->ctx->x[2];
	if (!dst_g)
		return 1;
	uint8_t tmp[4] = {0};
	void (*fn)(uint32_t, uint32_t, uint8_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(a0, a1, tmp);
	size_t count = a0 == 0x0C23u /* GL_COLOR_WRITEMASK */ ? 4u : 1u;
	(void)c64_vm_write(f->vm, dst_g, tmp, count, nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_2u_v4(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint32_t a1 = (uint32_t)f->ctx->x[1];
	uint64_t dst_g = f->ctx->x[2];
	if (!dst_g)
		return 1;
	void *direct = c64_thunk_g2h(f, dst_g, 64, true);
	void (*fn)(uint32_t, uint32_t, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	if (direct) {
		fn(a0, a1, direct);
		return 1;
	}
	uint32_t tmp[16] = {0};
	size_t readable = 64;
	while (readable > 4 && c64_vm_read(f->vm, dst_g, tmp, readable, nullptr) != C64_OK)
		readable /= 2;
	if (readable == 4 && c64_vm_read(f->vm, dst_g, tmp, 4, nullptr) != C64_OK)
		return 0;
	fn(a0, a1, tmp);
	(void)c64_vm_write(f->vm, dst_g, tmp, readable, nullptr);
	return 1;
}

uint64_t c64_thunk_gl_set_2u_v4(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint32_t a1 = (uint32_t)f->ctx->x[1];
	uint64_t src_g = f->ctx->x[2];
	if (!src_g)
		return 1;
	uint32_t tmp[4] = {0};
	size_t readable = 16;
	while (readable > 4 && c64_vm_read(f->vm, src_g, tmp, readable, nullptr) != C64_OK)
		readable /= 2;
	if (readable == 4 && c64_vm_read(f->vm, src_g, tmp, 4, nullptr) != C64_OK)
		return 0;
	void (*fn)(uint32_t, uint32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(a0, a1, tmp);
	return 1;
}

uint64_t c64_thunk_gl_set_1u_v4(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint64_t src_g = f->ctx->x[1];
	if (!src_g)
		return 1;
	uint32_t tmp[4] = {0};
	size_t readable = 16;
	while (readable > 4 && c64_vm_read(f->vm, src_g, tmp, readable, nullptr) != C64_OK)
		readable /= 2;
	if (readable == 4 && c64_vm_read(f->vm, src_g, tmp, 4, nullptr) != C64_OK)
		return 0;
	void (*fn)(uint32_t, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(a0, tmp);
	return 1;
}

uint64_t c64_thunk_gl_get_3u_i32(c64_native_frame *f, void *host_sym) {
	uint32_t a0 = (uint32_t)f->ctx->x[0];
	uint32_t a1 = (uint32_t)f->ctx->x[1];
	uint32_t a2 = (uint32_t)f->ctx->x[2];
	uint64_t dst_g = f->ctx->x[3];
	if (!dst_g)
		return 1;
	void *direct = c64_thunk_g2h(f, dst_g, 16, true);
	void (*fn)(uint32_t, uint32_t, uint32_t, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	if (direct) {
		fn(a0, a1, a2, direct);
		return 1;
	}
	uint32_t tmp[4] = {0};
	size_t readable = 16;
	while (readable > 4 && c64_vm_read(f->vm, dst_g, tmp, readable, nullptr) != C64_OK)
		readable /= 2;
	if (readable == 4 && c64_vm_read(f->vm, dst_g, tmp, 4, nullptr) != C64_OK)
		return 0;
	fn(a0, a1, a2, tmp);
	(void)c64_vm_write(f->vm, dst_g, tmp, readable, nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_internalformativ(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	uint32_t internal = (uint32_t)f->ctx->x[1];
	uint32_t pname = (uint32_t)f->ctx->x[2];
	int32_t buf_sz = (int32_t)f->ctx->x[3];
	uint64_t dst_g = f->ctx->x[4];
	if (buf_sz <= 0 || !dst_g)
		return 1;
	if (buf_sz > 4096)
		return 0;
	if (internal == 0x93A1u || internal == 0x80E1u)
		internal = 0x8058u;
	size_t bytes = (size_t)buf_sz * sizeof(int32_t);
	void *owned = nullptr;
	int32_t *dst = c64_gfx_write_begin(f, dst_g, bytes, &owned);
	if (!dst)
		return 0;
	void (*fn)(uint32_t, uint32_t, uint32_t, int32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, internal, pname, buf_sz, dst);
	c64_gfx_write_commit(f, dst_g, bytes, owned);
	return 1;
}

uint64_t c64_thunk_gl_renderbuffer_storage_ms(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	int32_t samples = (int32_t)f->ctx->x[1];
	uint32_t internal = (uint32_t)f->ctx->x[2];
	int32_t w = (int32_t)f->ctx->x[3];
	int32_t h = (int32_t)f->ctx->x[4];
	/* PowerVR GLES 3.2 advertises GL_EXT_texture_format_BGRA8888 but rejects
		GL_BGRA8_EXT (0x93A1) / GL_BGRA_EXT (0x80E1) in multisample renderbuffer
		allocation with GL_INVALID_ENUM (0x0500). Normalize to GL_RGBA8 (0x8058). */
	if (internal == 0x93A1u || internal == 0x80E1u)
		internal = 0x8058u;
	void (*fn)(uint32_t, int32_t, uint32_t, int32_t, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(target, samples, internal, w, h);
	return 1;
}

uint64_t c64_thunk_gl_get_shader_precision(c64_native_frame *f, void *host_sym) {
	uint32_t stype = (uint32_t)f->ctx->x[0];
	uint32_t ptype = (uint32_t)f->ctx->x[1];
	uint64_t range_g = f->ctx->x[2];
	uint64_t prec_g = f->ctx->x[3];
	int32_t range[2] = {0, 0};
	int32_t prec = 0;
	void (*fn)(uint32_t, uint32_t, int32_t *, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(stype, ptype, range, &prec);
	if (range_g)
		(void)c64_vm_write(f->vm, range_g, range, sizeof(range), nullptr);
	if (prec_g)
		(void)c64_vm_write(f->vm, prec_g, &prec, sizeof(prec), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_active_var(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	uint32_t idx = (uint32_t)f->ctx->x[1];
	int32_t buf_sz = (int32_t)f->ctx->x[2];
	uint64_t len_g = f->ctx->x[3];
	uint64_t sz_g = f->ctx->x[4];
	uint64_t type_g = f->ctx->x[5];
	uint64_t name_g = f->ctx->x[6];
	if (buf_sz < 0 || buf_sz > 65536)
		return 0;
	void *owned = nullptr;
	char *nbuf = (name_g && buf_sz > 0) ? c64_gfx_write_begin(f, name_g, (size_t)buf_sz, &owned)
										: nullptr;
	if (name_g && buf_sz > 0 && !nbuf)
		return 0;
	int32_t out_len = 0, out_sz = 0;
	uint32_t out_type = 0;
	void (*fn)(uint32_t, uint32_t, int32_t, int32_t *, int32_t *, uint32_t *, char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, idx, buf_sz, len_g ? &out_len : nullptr, sz_g ? &out_sz : nullptr,
		type_g ? &out_type : nullptr, nbuf);
	if (owned)
		c64_gfx_write_commit(f, name_g, (size_t)buf_sz, owned);
	if (len_g)
		(void)c64_vm_write(f->vm, len_g, &out_len, sizeof(out_len), nullptr);
	if (sz_g)
		(void)c64_vm_write(f->vm, sz_g, &out_sz, sizeof(out_sz), nullptr);
	if (type_g)
		(void)c64_vm_write(f->vm, type_g, &out_type, sizeof(out_type), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_active_ubo_name(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	uint32_t idx = (uint32_t)f->ctx->x[1];
	int32_t buf_sz = (int32_t)f->ctx->x[2];
	uint64_t len_g = f->ctx->x[3];
	uint64_t name_g = f->ctx->x[4];
	if (buf_sz < 0 || buf_sz > 65536)
		return 0;
	void *owned = nullptr;
	char *nbuf = (name_g && buf_sz > 0) ? c64_gfx_write_begin(f, name_g, (size_t)buf_sz, &owned)
										: nullptr;
	if (name_g && buf_sz > 0 && !nbuf)
		return 0;
	int32_t out_len = 0;
	void (*fn)(uint32_t, uint32_t, int32_t, int32_t *, char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, idx, buf_sz, len_g ? &out_len : nullptr, nbuf);
	if (owned)
		c64_gfx_write_commit(f, name_g, (size_t)buf_sz, owned);
	if (len_g)
		(void)c64_vm_write(f->vm, len_g, &out_len, sizeof(out_len), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_synciv(c64_native_frame *f, void *host_sym) {
	void *sync = (void *)(uintptr_t)f->ctx->x[0];
	uint32_t pname = (uint32_t)f->ctx->x[1];
	int32_t count = (int32_t)f->ctx->x[2];
	uint64_t len_g = f->ctx->x[3];
	uint64_t vals_g = f->ctx->x[4];
	if (count < 0 || count > 256)
		return 0;
	void *owned = nullptr;
	int32_t *vals =
		(vals_g && count > 0)
			? c64_gfx_write_begin(f, vals_g, (size_t)count * sizeof(int32_t), &owned)
			: nullptr;
	if (vals_g && count > 0 && !vals)
		return 0;
	int32_t out_len = 0;
	void (*fn)(void *, uint32_t, int32_t, int32_t *, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(sync, pname, count, len_g ? &out_len : nullptr, vals);
	if (owned)
		c64_gfx_write_commit(f, vals_g, (size_t)count * sizeof(int32_t), owned);
	if (len_g)
		(void)c64_vm_write(f->vm, len_g, &out_len, sizeof(out_len), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_get_active_uniformsiv(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint64_t idxs_g = f->ctx->x[2];
	uint32_t pname = (uint32_t)f->ctx->x[3];
	uint64_t dst_g = f->ctx->x[4];
	if (count <= 0 || !idxs_g || !dst_g)
		return 1;
	if (count > 4096)
		return 0;
	size_t bytes = (size_t)count * sizeof(uint32_t);
	void *in_owned = nullptr, *out_owned = nullptr;
	const uint32_t *idxs = c64_gfx_read_buf(f, idxs_g, bytes, &in_owned);
	int32_t *dst = idxs ? c64_gfx_write_begin(f, dst_g, bytes, &out_owned) : nullptr;
	if (!idxs || !dst) {
		free(in_owned);
		free(out_owned);
		return 0;
	}
	void (*fn)(uint32_t, int32_t, const uint32_t *, uint32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, count, idxs, pname, dst);
	c64_gfx_write_commit(f, dst_g, bytes, out_owned);
	free(in_owned);
	return 1;
}

uint64_t c64_thunk_gl_get_prog_bin(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	int32_t buf_sz = (int32_t)f->ctx->x[1];
	uint64_t len_g = f->ctx->x[2];
	uint64_t fmt_g = f->ctx->x[3];
	uint64_t bin_g = f->ctx->x[4];
	if (buf_sz < 0 || (uint32_t)buf_sz > C64_GFX_BOUNCE_MAX)
		return 0;
	void *owned = nullptr;
	void *bin = (bin_g && buf_sz > 0) ? c64_gfx_write_begin(f, bin_g, (size_t)buf_sz, &owned)
										: nullptr;
	if (bin_g && buf_sz > 0 && !bin)
		return 0;
	int32_t out_len = 0;
	uint32_t out_fmt = 0;
	void (*fn)(uint32_t, int32_t, int32_t *, uint32_t *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, buf_sz, len_g ? &out_len : nullptr, fmt_g ? &out_fmt : nullptr, bin);
	if (owned)
		c64_gfx_write_commit(f, bin_g, (size_t)buf_sz, owned);
	if (len_g)
		(void)c64_vm_write(f->vm, len_g, &out_len, sizeof(out_len), nullptr);
	if (fmt_g)
		(void)c64_vm_write(f->vm, fmt_g, &out_fmt, sizeof(out_fmt), nullptr);
	return 1;
}

uint64_t c64_thunk_gl_prog_bin(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	uint32_t fmt = (uint32_t)f->ctx->x[1];
	uint64_t bin_g = f->ctx->x[2];
	int32_t len = (int32_t)f->ctx->x[3];
	if (len < 0 || (uint32_t)len > C64_GFX_BOUNCE_MAX)
		return 0;
	void *owned = nullptr;
	const void *bin = (bin_g && len > 0) ? c64_gfx_read_buf(f, bin_g, (size_t)len, &owned) : nullptr;
	if (bin_g && len > 0 && !bin)
		return 0;
	void (*fn)(uint32_t, uint32_t, const void *, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, fmt, bin, len);
	free(owned);
	return 1;
}

uint64_t c64_thunk_gl_shader_binary(c64_native_frame *f, void *host_sym) {
	int32_t count = (int32_t)f->ctx->x[0];
	uint64_t shaders_g = f->ctx->x[1];
	uint32_t fmt = (uint32_t)f->ctx->x[2];
	uint64_t bin_g = f->ctx->x[3];
	int32_t len = (int32_t)f->ctx->x[4];
	if (count < 0 || count > 4096 || len < 0 || (uint32_t)len > C64_GFX_BOUNCE_MAX)
		return 0;
	void *s_owned = nullptr, *b_owned = nullptr;
	const uint32_t *shaders =
		(shaders_g && count > 0)
			? c64_gfx_read_buf(f, shaders_g, (size_t)count * sizeof(uint32_t), &s_owned)
			: nullptr;
	if (shaders_g && count > 0 && !shaders)
		return 0;
	const void *bin = (bin_g && len > 0) ? c64_gfx_read_buf(f, bin_g, (size_t)len, &b_owned) : nullptr;
	if (bin_g && len > 0 && !bin) {
		free(s_owned);
		return 0;
	}
	void (*fn)(int32_t, const uint32_t *, uint32_t, const void *, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(count, shaders, fmt, bin, len);
	free(b_owned);
	free(s_owned);
	return 1;
}

uint64_t c64_thunk_gl_info_log(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_get_loc(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_get_u32_by_name(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_bind_attrib_loc(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_bind_frag_data_loc_indexed(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	uint32_t color = (uint32_t)f->ctx->x[1];
	uint32_t idx = (uint32_t)f->ctx->x[2];
	char nbuf[512];
	const char *name = nullptr;
	if (!c64_gfx_read_cstr(f, f->ctx->x[3], nbuf, sizeof(nbuf), &name))
		return 0;
	void (*fn)(uint32_t, uint32_t, uint32_t, const char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, color, idx, name);
	return 1;
}

uint64_t c64_thunk_gl_get_prog_res_loc_index(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	uint32_t iface = (uint32_t)f->ctx->x[1];
	char nbuf[512];
	const char *name = nullptr;
	if (!c64_gfx_read_cstr(f, f->ctx->x[2], nbuf, sizeof(nbuf), &name))
		return 0;
	int32_t (*fn)(uint32_t, uint32_t, const char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(int64_t)fn(prog, iface, name);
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
uint64_t c64_thunk_gl_uvec1(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 1); }
uint64_t c64_thunk_gl_uvec2(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 2); }
uint64_t c64_thunk_gl_uvec3(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 3); }
uint64_t c64_thunk_gl_uvec4(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 4); }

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
uint64_t c64_thunk_gl_umat4(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 4); }
uint64_t c64_thunk_gl_umat6(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 6); }
uint64_t c64_thunk_gl_umat8(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 8); }
uint64_t c64_thunk_gl_umat9(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 9); }
uint64_t c64_thunk_gl_umat12(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 12); }
uint64_t c64_thunk_gl_umat16(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 16); }

uint64_t c64_thunk_gl_clear_buffer_v(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_shader_source(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_tf_varyings(c64_native_frame *f, void *host_sym) {
	uint32_t prog = (uint32_t)f->ctx->x[0];
	int32_t count = (int32_t)f->ctx->x[1];
	uint64_t arr_g = f->ctx->x[2];
	uint32_t mode = (uint32_t)f->ctx->x[3];
	if (count < 0 || count > 256)
		return 0;
	const char *ptrs[256] = {nullptr};
	char pool[8192];
	size_t pos = 0;
	for (int32_t i = 0; i < count; ++i) {
		uint64_t sp = 0;
		if (!arr_g ||
			c64_vm_read(f->vm, arr_g + (uint64_t)i * sizeof(uint64_t), &sp, sizeof(sp), nullptr) !=
				C64_OK)
			return 0;
		if (!sp) {
			ptrs[i] = nullptr;
			continue;
		}
		ptrs[i] = pool + pos;
		for (;;) {
			if (pos >= sizeof(pool))
				return 0;
			uint8_t b = 0;
			if (c64_vm_read(f->vm, sp++, &b, 1, nullptr) != C64_OK)
				return 0;
			pool[pos++] = (char)b;
			if (!b)
				break;
		}
	}
	void (*fn)(uint32_t, int32_t, const char *const *, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(prog, count, count > 0 ? ptrs : nullptr, mode);
	return 1;
}

uint64_t c64_thunk_gl_debug_message_control(c64_native_frame *f, void *host_sym) {
	uint32_t src = (uint32_t)f->ctx->x[0];
	uint32_t type = (uint32_t)f->ctx->x[1];
	uint32_t sev = (uint32_t)f->ctx->x[2];
	int32_t count = (int32_t)f->ctx->x[3];
	uint64_t ids_g = f->ctx->x[4];
	uint8_t enabled = (uint8_t)f->ctx->x[5];
	if (count < 0 || count > 65536)
		return 0;
	void *owned = nullptr;
	const uint32_t *ids =
		(ids_g && count > 0)
			? c64_gfx_read_buf(f, ids_g, (size_t)count * sizeof(uint32_t), &owned)
			: nullptr;
	if (ids_g && count > 0 && !ids)
		return 0;
	void (*fn)(uint32_t, uint32_t, uint32_t, int32_t, const uint32_t *, uint8_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(src, type, sev, count, ids, enabled);
	free(owned);
	return 1;
}

uint64_t c64_thunk_gl_get_debug_message_log(c64_native_frame *f, void *host_sym) {
	uint32_t count = (uint32_t)f->ctx->x[0];
	int32_t buf_sz = (int32_t)f->ctx->x[1];
	uint64_t src_g = f->ctx->x[2];
	uint64_t typ_g = f->ctx->x[3];
	uint64_t id_g = f->ctx->x[4];
	uint64_t sev_g = f->ctx->x[5];
	uint64_t len_g = f->ctx->x[6];
	uint64_t log_g = f->ctx->x[7];
	if (count > 65536u || buf_sz < 0 || (uint32_t)buf_sz > C64_GFX_BOUNCE_MAX)
		return 0;
	size_t arr_bytes = (size_t)count * sizeof(uint32_t);
	void *o_src = nullptr, *o_typ = nullptr, *o_id = nullptr, *o_sev = nullptr, *o_len = nullptr,
		*o_log = nullptr;
	uint32_t *src = (src_g && arr_bytes) ? c64_gfx_write_begin(f, src_g, arr_bytes, &o_src) : nullptr;
	uint32_t *typ = (typ_g && arr_bytes) ? c64_gfx_write_begin(f, typ_g, arr_bytes, &o_typ) : nullptr;
	uint32_t *ids = (id_g && arr_bytes) ? c64_gfx_write_begin(f, id_g, arr_bytes, &o_id) : nullptr;
	uint32_t *sev = (sev_g && arr_bytes) ? c64_gfx_write_begin(f, sev_g, arr_bytes, &o_sev) : nullptr;
	int32_t *len = (len_g && arr_bytes) ? c64_gfx_write_begin(f, len_g, arr_bytes, &o_len) : nullptr;
	char *log = (log_g && buf_sz > 0) ? c64_gfx_write_begin(f, log_g, (size_t)buf_sz, &o_log) : nullptr;
	if ((src_g && arr_bytes && !src) || (typ_g && arr_bytes && !typ) ||
		(id_g && arr_bytes && !ids) || (sev_g && arr_bytes && !sev) ||
		(len_g && arr_bytes && !len) || (log_g && buf_sz > 0 && !log)) {
		free(o_src);
		free(o_typ);
		free(o_id);
		free(o_sev);
		free(o_len);
		free(o_log);
		return 0;
	}
	uint32_t (*fn)(uint32_t, int32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *, int32_t *,
				char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ret = fn(count, buf_sz, src, typ, ids, sev, len, log);
	size_t commit_arr = (size_t)(ret < count ? ret : count) * sizeof(uint32_t);
	c64_gfx_write_commit(f, src_g, commit_arr, o_src);
	c64_gfx_write_commit(f, typ_g, commit_arr, o_typ);
	c64_gfx_write_commit(f, id_g, commit_arr, o_id);
	c64_gfx_write_commit(f, sev_g, commit_arr, o_sev);
	c64_gfx_write_commit(f, len_g, commit_arr, o_len);
	c64_gfx_write_commit(f, log_g, ret > 0 ? (size_t)buf_sz : 0u, o_log);
	f->ctx->x[0] = ret;
	return 1;
}
