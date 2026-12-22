#ifndef C64_LOADER_GRAPHICS_INTERNAL_H
#define C64_LOADER_GRAPHICS_INTERNAL_H
#include "bridge/thunk/host_thunk.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* --- Host GL/EGL Constants (Zero External Header Dependencies) --- */

enum {
	C64_EGL_ALPHA_SIZE = 0x3021,
	C64_EGL_NATIVE_VISUAL_ID = 0x302E,
	C64_EGL_SAMPLES = 0x3031,
	C64_EGL_SURFACE_TYPE = 0x3033,
	C64_EGL_RENDERABLE_TYPE = 0x3040,
	C64_EGL_PBUFFER_BIT = 0x0001,
	C64_EGL_WINDOW_BIT = 0x0004,
	C64_EGL_OPENGL_ES2_BIT = 0x0004,
	C64_EGL_OPENGL_BIT = 0x0008,
	C64_EGL_OPENGL_ES3_BIT = 0x0040,
	C64_EGL_OPENGL_ES_API = 0x30A0,
	C64_EGL_OPENGL_API = 0x30A2,
	C64_EGL_NONE = 0x3038,
	C64_EGL_VENDOR = 0x3053,
	C64_EGL_EXTENSIONS = 0x3055,
	C64_EGL_HEIGHT = 0x3056,
	C64_EGL_WIDTH = 0x3057,
	C64_EGL_DRAW = 0x3059,
	C64_EGL_READ = 0x305A,
	C64_EGL_BUFFER_AGE_KHR = 0x313D,
	C64_EGL_BAD_ATTRIBUTE = 0x3004,
	C64_EGL_BAD_MATCH = 0x3009,
	C64_EGL_PLATFORM_X11_EXT = 0x31D5,
	C64_EGL_PLATFORM_WAYLAND_KHR = 0x31D8,
	C64_EGL_PLATFORM_SURFACELESS_MESA = 0x31DD,
	C64_EGL_PLATFORM_ANGLE_ANGLE = 0x3202,

	C64_GL_EXTENSIONS = 0x1F03,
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
	C64_GL_VERTEX_ARRAY_BINDING = 0x85B5,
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
	C64_GL_BUFFER_SIZE = 0x8764,
	C64_GL_READ_ONLY = 0x88B8,
	C64_GL_BUFFER_MAP_POINTER = 0x88BD,
	C64_GL_READ_FRAMEBUFFER = 0x8CA8,
	C64_GL_READ_FRAMEBUFFER_BINDING = 0x8CAA,

	C64_GFX_BOUNCE_MAX = 64u * 1024u * 1024u,
	C64_EGL_DPY_MAX = 32,
	C64_EGL_SURF_MAX = 64,
	C64_GL_MAP_MAX = 64,
};

/* --- Host X11 / MIT-SHM / EGL / GLES Dynamic API (Zero Link Dependencies) --- */

typedef struct {
	int width, height;
	int xoffset;
	int format;
	char *data;
	int byte_order;
	int bitmap_unit;
	int bitmap_bit_order;
	int bitmap_pad;
	int depth;
	int bytes_per_line;
	int bits_per_pixel;
	unsigned long red_mask, green_mask, blue_mask;
	void *obdata;
	struct {
		void *create_image;
		int (*destroy_image)(void *);
	} f;
} c64_host_ximage;

typedef struct {
	void *visual;
	unsigned long visualid;
	int screen;
	int depth;
	int c_class;
	unsigned long red_mask, green_mask, blue_mask;
	int colormap_size;
	int bits_per_rgb;
} c64_host_xvisual_info;

typedef struct {
	int x, y;
	int width, height;
	int border_width;
	int depth;
	void *visual;
	unsigned char pad[224];
} c64_host_xwin_attrs;

typedef struct {
	unsigned long shmseg;
	int shmid;
	char *shmaddr;
	int read_only;
} c64_host_xshm_info;

typedef struct {
	bool probed;
	void *x11_handle;
	void *(*x_open_display)(const char *);
	int (*x_close_display)(void *);
	int (*x_default_screen)(void *);
	void *(*x_default_visual)(void *, int);
	unsigned long (*x_visual_id_from_visual)(void *);
	int (*x_match_visual_info)(void *, int, int, int, c64_host_xvisual_info *);
	c64_host_xvisual_info *(*x_get_visual_info)(void *, long, c64_host_xvisual_info *, int *);
	int (*x_free)(void *);
	int (*x_default_depth)(void *, int);
	int (*x_get_geometry)(void *, unsigned long, unsigned long *, int *, int *, unsigned int *,
							unsigned int *, unsigned int *, unsigned int *);
	int (*x_get_window_attributes)(void *, unsigned long, c64_host_xwin_attrs *);
	void *(*x_create_gc)(void *, unsigned long, unsigned long, void *);
	int (*x_free_gc)(void *, void *);
	c64_host_ximage *(*x_create_image)(void *, void *, unsigned int, int, int, char *, unsigned int,
										unsigned int, int, int);
	int (*x_put_image)(void *, unsigned long, void *, c64_host_ximage *, int, int, int, int,
						unsigned int, unsigned int);
	int (*x_flush)(void *);
	int (*x_sync)(void *, int);
	int (*x_select_input)(void *, unsigned long, long);
	int (*x_pending)(void *);
	int (*x_next_event)(void *, void *);
	unsigned long (*x_default_root_window)(void *);
	unsigned long (*x_create_simple_window)(void *, unsigned long, int, int, unsigned int,
											unsigned int, unsigned int, unsigned long, unsigned long);
	int (*x_store_name)(void *, unsigned long, const char *);
	int (*x_map_window)(void *, unsigned long);
	int (*x_destroy_window)(void *, unsigned long);
	int (*(*x_set_error_handler)(int (*)(void *, void *)))(void *, void *);

	void *xext_handle;
	int (*xshm_event_base)(void *);
	int (*xshm_query_ext)(void *);
	c64_host_ximage *(*xshm_create_image)(void *, void *, unsigned int, int, char *,
											c64_host_xshm_info *, unsigned int, unsigned int);
	int (*xshm_attach)(void *, c64_host_xshm_info *);
	int (*xshm_detach)(void *, c64_host_xshm_info *);
	int (*xshm_put_image)(void *, unsigned long, void *, c64_host_ximage *, int, int, int, int,
							unsigned int, unsigned int, int);

	void *egl_handle;
	int32_t (*egl_get_error)(void);
	void *(*egl_get_platform_display)(uint32_t, void *, const intptr_t *);
	uint32_t (*egl_initialize)(void *, int32_t *, int32_t *);
	uint32_t (*egl_get_configs)(void *, void **, int32_t, int32_t *);
	uint32_t (*egl_get_config_attrib)(void *, void *, int32_t, int32_t *);
	const char *(*egl_query_string)(void *, int32_t);
	void *(*egl_create_pbuffer)(void *, void *, const int32_t *);
	uint32_t (*egl_destroy_surface)(void *, void *);
	uint32_t (*egl_make_current)(void *, void *, void *, void *);
	void *(*egl_get_current_context)(void);
	void *(*egl_get_current_surface)(int32_t);
	uint32_t (*egl_swap_buffers)(void *, void *);

	void *gles_handle;
	uint32_t (*gl_get_error)(void);
	const char *(*gl_get_string)(uint32_t);
	void (*gl_get_integerv)(uint32_t, int32_t *);
	void (*gl_bind_buffer)(uint32_t, uint32_t);
	void (*gl_bind_framebuffer)(uint32_t, uint32_t);
	void (*gl_pixel_storei)(uint32_t, int32_t);
	void (*gl_finish)(void);
	void (*gl_read_pixels)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void *);
} c64_gfx_host_api;

/* --- Shared Bounce-Buffer, EGL Display & Surface Helpers --- */

const void *c64_gfx_read_buf(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned);
void *c64_gfx_write_begin(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned);
void c64_gfx_write_commit(c64_native_frame *f, uint64_t gaddr, size_t len, void *owned);
bool c64_gfx_read_cstr(c64_native_frame *f, uint64_t gaddr, char *buf, size_t cap,
						const char **out);
int32_t c64_gfx_host_gl_get_int(uint32_t pname, int32_t fallback);
void c64_gfx_api_init_locked(void);
void *c64_gfx_egl_dlsym(const char *name);
void *c64_gfx_gles_dlsym(const char *name);
bool c64_gfx_trace_enabled(void);
bool c64_gfx_trace_all(void);

typedef struct {
	uint64_t swaps, wait_ns, read_ns, flip_ns, put_ns, damage_px, total_px;
} c64_gfx_present_stats;
bool c64_gfx_present_stats_get(void *guest_surf, c64_gfx_present_stats *out);

void *c64_gfx_find_host_x11_locked(void *egl_dpy);
uint64_t c64_gfx_find_guest_xlib_locked(void *egl_dpy);
bool c64_gfx_is_surfaceless_dpy_locked(void *egl_dpy);
void *c64_gfx_argb_config_locked(void *dpy, void *cfg, unsigned long visual);

/* --- Surface Bridge & Fast XShm/BGRA Presentation (present.c) --- */

uint64_t c64_thunk_egl_create_window_surface(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_create_platform_window_surface(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_create_platform_window_surface_ext(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_make_current(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_swap_buffers(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_swap_buffers_damage(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_set_damage_region(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_destroy_surface(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_get_current_surface(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_egl_query_surface(c64_native_frame *f, void *host_sym);

/* --- GL Shadow State & Query Marshallers (gl.c / gl_query.c) --- */

void c64_gl_shadow_invalidate(void);
bool c64_gl_shadow_pack_state(void *cur_ctx, int32_t *pack_pbo, int32_t *align, int32_t *row_len,
							int32_t *skip_rows, int32_t *skip_px);
uint64_t c64_thunk_gl_gen_objs(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_del_objs(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_del_buffers(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_u_i_u32p(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_invalidate_sub_fb(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_i32_16(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_u8_16(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_obj_iv(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_2u_i32(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_i64_4(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_2u_i64(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_2u_u8(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_2u_v4(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_set_2u_v4(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_set_1u_v4(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_3u_i32(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_internalformativ(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_renderbuffer_storage_ms(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_shader_precision(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_active_var(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_active_ubo_name(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_synciv(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_active_uniformsiv(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_prog_bin(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_prog_bin(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_info_log(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_loc(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_u32_by_name(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_bind_attrib_loc(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_bind_frag_data_loc_indexed(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_prog_res_loc_index(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_uvec1(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_uvec2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_uvec3(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_uvec4(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_umat4(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_umat6(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_umat8(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_umat9(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_umat12(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_umat16(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_clear_buffer_v(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_shader_source(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_shader_binary(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_tf_varyings(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_debug_message_control(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_debug_message_log(c64_native_frame *f, void *host_sym);

extern pthread_mutex_t c64_gfx_lock;
extern c64_gfx_host_api c64_gfx_api;

bool c64_gfx_read_egl_int_attribs(c64_native_frame *f, uint64_t gaddr, int32_t *buf, size_t max_n,
								const int32_t **out);
bool c64_gfx_read_egl_ptr_attribs(c64_native_frame *f, uint64_t gaddr, intptr_t *buf, size_t max_n,
								const intptr_t **out);

uint64_t c64_thunk_egl_get_proc_addr(c64_native_frame *f, void *host_sym);
const c64_host_sym_desc *c64_graphics_find_gl_sym(const char *name);
const c64_host_sym_desc *c64_graphics_find_egl_sym(const char *name);
const c64_host_sym_desc *c64_graphics_find_vk_sym(const char *name);
void c64_gl_client_va_invalidate(void);
uint64_t c64_thunk_gl_pixel_storei(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_bind_buffer(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_buffer_data(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_buffer_sub_data(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_tex_image_2d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_tex_sub_image_2d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_tex_image_3d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_tex_sub_image_3d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_compressed_tex_2d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_compressed_tex_sub_2d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_compressed_tex_3d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_compressed_tex_sub_3d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_read_pixels(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_readn_pixels(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_clear_tex_image(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_clear_tex_sub_image(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_map_buffer(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_map_buffer_range(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_unmap_buffer(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_get_buffer_pointerv(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_vertex_attrib_pointer(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_vertex_attrib_ipointer(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_arrays(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_arrays_instanced(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_elements(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_elements_instanced(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_range_elements(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_elements_base_vertex(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_range_elements_bv(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_gl_draw_elements_inst_bv(c64_native_frame *f, void *host_sym);
const c64_host_sym_desc *c64_graphics_egl_syms(size_t *count);
const c64_host_sym_desc *c64_graphics_gl_syms(size_t *count);
const c64_host_sym_desc *c64_graphics_glx_obs_syms(size_t *count);
const c64_host_sym_desc *c64_graphics_vk_syms(size_t *count);
const c64_host_sym_desc *c64_graphics_gbm_syms(size_t *count);
const c64_host_lib_desc *c64_vaapi_lib_descs(size_t *count);
const c64_host_lib_desc *c64_v4l2_lib_descs(size_t *count);
void c64_vaapi_vm_cleanup(c64_vm *vm);
void c64_v4l2_vm_cleanup(c64_vm *vm);
#endif
