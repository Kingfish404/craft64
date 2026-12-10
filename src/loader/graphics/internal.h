#ifndef C64_LOADER_GRAPHICS_INTERNAL_H
#define C64_LOADER_GRAPHICS_INTERNAL_H
#include "loader/host_thunk.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* --- Host GL/EGL Constants (Zero External Header Dependencies) --- */

enum {
	C64_EGL_NONE = 0x3038,
	C64_EGL_WIDTH = 0x3057,
	C64_EGL_HEIGHT = 0x3056,
	C64_EGL_BAD_MATCH = 0x3009,
	C64_EGL_PLATFORM_X11_EXT = 0x31D5,
	C64_EGL_PLATFORM_SURFACELESS_MESA = 0x31DD,

	C64_GL_RGBA = 0x1908,
	C64_GL_RGB = 0x1907,
	C64_GL_BGRA = 0x80E1,
	C64_GL_RED = 0x1903,
	C64_GL_RED_INTEGER = 0x8D94,
	C64_GL_RG = 0x8227,
	C64_GL_RG_INTEGER = 0x8228,
	C64_GL_RGB_INTEGER = 0x8D98,
	C64_GL_RGBA_INTEGER = 0x8D99,
	C64_GL_ALPHA = 0x1906,
	C64_GL_LUMINANCE = 0x1909,
	C64_GL_LUMINANCE_ALPHA = 0x190A,
	C64_GL_DEPTH_COMPONENT = 0x1902,
	C64_GL_DEPTH_STENCIL = 0x84F9,

	C64_GL_BYTE = 0x1400,
	C64_GL_UNSIGNED_BYTE = 0x1401,
	C64_GL_SHORT = 0x1402,
	C64_GL_UNSIGNED_SHORT = 0x1403,
	C64_GL_INT = 0x1404,
	C64_GL_UNSIGNED_INT = 0x1405,
	C64_GL_FLOAT = 0x1406,
	C64_GL_HALF_FLOAT = 0x140B,
	C64_GL_HALF_FLOAT_OES = 0x8D61,
	C64_GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033,
	C64_GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034,
	C64_GL_UNSIGNED_SHORT_5_6_5 = 0x8363,
	C64_GL_UNSIGNED_INT_2_10_10_10_REV = 0x8368,
	C64_GL_UNSIGNED_INT_24_8 = 0x84FA,
	C64_GL_UNSIGNED_INT_10F_11F_11F_REV = 0x8C3B,
	C64_GL_UNSIGNED_INT_5_9_9_9_REV = 0x8C3E,
	C64_GL_FLOAT_32_UNSIGNED_INT_24_8_REV = 0x8DAD,

	C64_GL_UNPACK_ROW_LENGTH = 0x0CF2,
	C64_GL_UNPACK_SKIP_ROWS = 0x0CF3,
	C64_GL_UNPACK_SKIP_PIXELS = 0x0CF4,
	C64_GL_UNPACK_ALIGNMENT = 0x0CF5,
	C64_GL_UNPACK_SKIP_IMAGES = 0x806D,
	C64_GL_UNPACK_IMAGE_HEIGHT = 0x806E,
	C64_GL_PACK_ROW_LENGTH = 0x0D02,
	C64_GL_PACK_SKIP_ROWS = 0x0D03,
	C64_GL_PACK_SKIP_PIXELS = 0x0D04,
	C64_GL_PACK_ALIGNMENT = 0x0D05,

	C64_GL_ARRAY_BUFFER = 0x8892,
	C64_GL_ELEMENT_ARRAY_BUFFER = 0x8893,
	C64_GL_ARRAY_BUFFER_BINDING = 0x8894,
	C64_GL_ELEMENT_ARRAY_BUFFER_BINDING = 0x8895,
	C64_GL_PIXEL_PACK_BUFFER = 0x88EB,
	C64_GL_PIXEL_UNPACK_BUFFER = 0x88EC,
	C64_GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED,
	C64_GL_PIXEL_UNPACK_BUFFER_BINDING = 0x88EF,
	C64_GL_UNIFORM_BUFFER = 0x8A11,
	C64_GL_UNIFORM_BUFFER_BINDING = 0x8A28,
	C64_GL_TRANSFORM_FEEDBACK_BUFFER = 0x8C8E,
	C64_GL_TRANSFORM_FEEDBACK_BUFFER_BINDING = 0x8C8F,
	C64_GL_COPY_READ_BUFFER = 0x8F36,
	C64_GL_COPY_WRITE_BUFFER = 0x8F37,
	C64_GL_SHADER_STORAGE_BUFFER = 0x90D2,
	C64_GL_SHADER_STORAGE_BUFFER_BINDING = 0x90D3,
	C64_GL_ATOMIC_COUNTER_BUFFER = 0x92C0,
	C64_GL_ATOMIC_COUNTER_BUFFER_BINDING = 0x92C1,
	C64_GL_DISPATCH_INDIRECT_BUFFER = 0x90EE,
	C64_GL_DISPATCH_INDIRECT_BUFFER_BINDING = 0x90EF,
	C64_GL_DRAW_INDIRECT_BUFFER = 0x8F3F,
	C64_GL_DRAW_INDIRECT_BUFFER_BINDING = 0x8F43,
	C64_GL_TEXTURE_BUFFER = 0x8C2A,
	C64_GL_TEXTURE_BUFFER_BINDING = 0x8C2A,

	C64_GL_MAP_READ_BIT = 0x0001,
	C64_GL_MAP_WRITE_BIT = 0x0002,
	C64_GL_BUFFER_MAP_POINTER = 0x88BD,

	C64_GFX_BOUNCE_MAX = 64u * 1024u * 1024u,
	C64_EGL_DPY_MAX = 32,
	C64_EGL_SURF_MAX = 64,
	C64_GL_MAP_MAX = 64,
};

/* --- Bounce-Buffer Utilities (Zero-Copy Direct-VA + High-VA Fallback) --- */


const void *c64_gfx_read_buf(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned);
void *c64_gfx_write_begin(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned);
void c64_gfx_write_commit(c64_native_frame *f, uint64_t gaddr, size_t len, void *owned);
bool c64_gfx_read_cstr(c64_native_frame *f, uint64_t gaddr, char *buf, size_t cap,
						const char **out);
int32_t c64_gfx_host_gl_get_int(uint32_t pname, int32_t fallback);
void c64_gfx_api_init_locked(void);
void *c64_gfx_gles_dlsym(const char *name);
extern pthread_mutex_t c64_gfx_lock;
extern void *(*c64_host_gl_get_string)(uint32_t);
extern void *(*c64_host_gl_get_stringi)(uint32_t, uint32_t);
extern void (*c64_host_gl_get_integerv)(uint32_t, int32_t *);
extern void (*c64_host_gl_read_pixels)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t,
										void *);

uint64_t c64_thunk_egl_get_proc_addr(c64_native_frame *f, void *host_sym);
const c64_host_sym_desc *c64_graphics_find_gl_sym(const char *name);
const c64_host_sym_desc *c64_graphics_find_egl_sym(const char *name);
const c64_host_sym_desc *c64_graphics_find_vk_sym(const char *name);
const c64_host_sym_desc *c64_graphics_gl_syms(size_t *count);
const c64_host_sym_desc *c64_graphics_vk_syms(size_t *count);
#endif
