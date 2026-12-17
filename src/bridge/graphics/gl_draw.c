#define _GNU_SOURCE
#include "bridge/graphics/internal.h"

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

void c64_gl_client_va_invalidate(void) {
	gl_client_va_mask = 0;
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

uint64_t c64_thunk_gl_map_buffer(c64_native_frame *f, void *host_sym) {
	uint32_t target = (uint32_t)f->ctx->x[0];
	uint32_t access = (uint32_t)f->ctx->x[1];
	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	void *gbp = c64_gfx_gles_dlsym("glGetBufferParameteriv");
	pthread_mutex_unlock(&c64_gfx_lock);
	int32_t length = 0;
	if (gbp) {
		void (*gbp_fn)(uint32_t, uint32_t, int32_t *);
		memcpy(&gbp_fn, &gbp, sizeof(gbp_fn));
		gbp_fn(target, C64_GL_BUFFER_SIZE, &length);
	}
	if (length <= 0) {
		f->ctx->x[0] = 0;
		return 1;
	}
	void *(*fn)(uint32_t, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *hptr = fn(target, access);
	if (!hptr) {
		f->ctx->x[0] = 0;
		return 1;
	}
	unsigned perm = C64_PERM_READ | (access != C64_GL_READ_ONLY ? C64_PERM_WRITE : 0u);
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

uint64_t c64_thunk_gl_map_buffer_range(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_unmap_buffer(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_get_buffer_pointerv(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_vertex_attrib_pointer(c64_native_frame *f, void *host_sym) {
	return gl_vertex_attrib_ptr_common(f, host_sym, false);
}

uint64_t c64_thunk_gl_vertex_attrib_ipointer(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_arrays(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_arrays_instanced(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_elements(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_elements_instanced(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_range_elements(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_elements_base_vertex(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_range_elements_bv(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_gl_draw_elements_inst_bv(c64_native_frame *f, void *host_sym) {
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

