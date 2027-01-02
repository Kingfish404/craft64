#define _GNU_SOURCE
#include "bridge/graphics/internal.h"
#include "core/base/monotonic.h"
#if defined(__riscv) && __riscv_xlen == 64
#include "core/abi/isa.h"
#include "core/host/linux/host.h"
#endif
#include <inttypes.h>
#include <stdio.h>
#include <sys/ipc.h>
#include <sys/shm.h>

typedef struct {
	bool in_use;
	void *guest_surf; /* Surface handle returned to guest (original win surf or pbuf). */
	void *egl_dpy;
	void *egl_cfg;
	void *host_x11;
	void *owned_x11;
	unsigned long xid;
	bool owned_xid;
	bool pbuffer_bridge;
	bool pbuffer_valid;
	bool has_damage;
	unsigned int dmg_x, dmg_y, dmg_w, dmg_h;
	bool presenting, events, repaint, destroyed, check_size;
	unsigned int pending, slot, swaps, expose_seq;
	int completion;
	void *pbuffer;
	unsigned int width, height;
	unsigned int win_depth;
	void *win_visual;
	void *gc;
	bool shm_tried;
	bool shm_attached;
	bool prev_slot_full;
	c64_host_xshm_info shm_info;
	c64_host_ximage *shm_ximg;
	unsigned int shm_w, shm_h;
	uint8_t *read_buf;
	uint8_t *ximg_buf;
	size_t buf_cap;
	c64_gfx_present_stats present_stats;
	unsigned int traced_swaps;
} egl_surf_entry;

static egl_surf_entry egl_surfs[C64_EGL_SURF_MAX];
static pthread_cond_t present_done = PTHREAD_COND_INITIALIZER;
static int gfx_bgra_read_state; /* 0=unknown, 1=supported, -1=unsupported */

static bool xshm_disabled(void) {
	const char *v = getenv("CRAFT64_XSHM");
	return v && (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false"));
}

static bool probe_bgra_read_locked(void) {
	if (gfx_bgra_read_state != 0)
		return gfx_bgra_read_state > 0;
	if (!c64_gfx_api.gl_get_string)
		return false;
	const char *exts = c64_gfx_api.gl_get_string(C64_GL_EXTENSIONS);
	if (!exts)
		return false;
	gfx_bgra_read_state = strstr(exts, "GL_EXT_read_format_bgra") ? 1 : -1;
	return gfx_bgra_read_state > 0;
}

static egl_surf_entry *find_surf_locked(void *guest_surf) {
	if (!guest_surf)
		return nullptr;
	for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i)
		if (egl_surfs[i].in_use && egl_surfs[i].guest_surf == guest_surf)
			return &egl_surfs[i];
	return nullptr;
}

/* The bridge owns its event queue. Never consume events from EGL's Display
	or change the event mask on a connection shared with a toolkit. */
static void bridge_open(egl_surf_entry *s) {
	if (!c64_gfx_api.x_open_display || !c64_gfx_api.x_close_display ||
		!c64_gfx_api.x_select_input || !c64_gfx_api.x_pending || !c64_gfx_api.x_next_event ||
		!c64_gfx_api.x_sync || !c64_gfx_api.xshm_event_base)
		return;
	void *display = c64_gfx_api.x_open_display(getenv("DISPLAY"));
	if (!display)
		return;
	s->events = true;
	s->check_size = true;
	s->host_x11 = display;
	s->win_visual = nullptr;
	c64_gfx_api.x_select_input(display, s->xid, (1L << 17) | (1L << 15)); /* Structure, Exposure */
	s->repaint = true;
}

/* XShm completion events arrive in submission order on this private connection.
	A server round trip also retires all older puts, including during resize. */
static void bridge_poll(egl_surf_entry *s) {
	while (c64_gfx_api.x_pending(s->host_x11)) {
		union {
			long pad[24];
			int type;
		} event;
		c64_gfx_api.x_next_event(s->host_x11, &event);
		if (event.type == 22) /* ConfigureNotify */
			s->check_size = true;
		else if (event.type == 17) /* DestroyNotify */
			s->destroyed = true;
		else if (event.type == 12 || event.type == 19) { /* Expose, MapNotify */
			s->repaint = true;
			++s->expose_seq;
		}
		else if (event.type == s->completion && s->pending)
			--s->pending;
	}
}

static egl_surf_entry *idle_surf_locked(void *surf) {
	egl_surf_entry *s;
	while ((s = find_surf_locked(surf)) && s->presenting)
		pthread_cond_wait(&present_done, &c64_gfx_lock);
	return s;
}

static void surf_destroy_shm_locked(egl_surf_entry *s) {
	if (s->shm_attached && s->host_x11 && c64_gfx_api.xshm_detach) {
		c64_gfx_api.xshm_detach(s->host_x11, &s->shm_info);
		if (c64_gfx_api.x_sync)
			c64_gfx_api.x_sync(s->host_x11, 0);
	}
	s->shm_attached = false;
	s->prev_slot_full = false;
	if (s->events && s->pending)
		bridge_poll(s);
	s->pending = s->slot = 0;
	if (s->shm_ximg) {
		s->shm_ximg->data = nullptr;
		if (s->shm_ximg->f.destroy_image)
			s->shm_ximg->f.destroy_image(s->shm_ximg);
		s->shm_ximg = nullptr;
	}
	if (s->shm_info.shmaddr && s->shm_info.shmaddr != (char *)-1)
		shmdt(s->shm_info.shmaddr);
	if (s->shm_info.shmid >= 0 && s->shm_tried)
		shmctl(s->shm_info.shmid, IPC_RMID, nullptr);
	s->shm_info = (c64_host_xshm_info){.shmid = -1};
	s->shm_w = 0;
	s->shm_h = 0;
	s->shm_tried = false;
}

static void surf_free_buffers_locked(egl_surf_entry *s) {
	surf_destroy_shm_locked(s);
	free(s->read_buf);
	free(s->ximg_buf);
	s->read_buf = nullptr;
	s->ximg_buf = nullptr;
	s->buf_cap = 0;
}

static int gfx_xerr_seen;

static int gfx_xerr_trap(void *dpy, void *ev) {
	(void)dpy;
	(void)ev;
	gfx_xerr_seen = 1;
	return 0;
}

static bool safe_xget_geometry_locked(void *host_x11, unsigned long xid, unsigned long *root,
										int *gx, int *gy, unsigned int *gw, unsigned int *gh,
										unsigned int *bw, unsigned int *depth) {
	if (!host_x11 || !xid || !c64_gfx_api.x_get_geometry)
		return false;
	int (*prev)(void *, void *) = nullptr;
	if (c64_gfx_api.x_set_error_handler) {
		gfx_xerr_seen = 0;
		prev = c64_gfx_api.x_set_error_handler(gfx_xerr_trap);
	}
	int ok = c64_gfx_api.x_get_geometry(host_x11, xid, root, gx, gy, gw, gh, bw, depth);
	if (c64_gfx_api.x_set_error_handler)
		(void)c64_gfx_api.x_set_error_handler(prev);
	return ok != 0 && !gfx_xerr_seen;
}

static bool safe_xget_window_attrs_locked(void *host_x11, unsigned long xid,
											c64_host_xwin_attrs *wa) {
	if (!host_x11 || !xid || !c64_gfx_api.x_get_window_attributes)
		return false;
	int (*prev)(void *, void *) = nullptr;
	if (c64_gfx_api.x_set_error_handler) {
		gfx_xerr_seen = 0;
		prev = c64_gfx_api.x_set_error_handler(gfx_xerr_trap);
	}
	int ok = c64_gfx_api.x_get_window_attributes(host_x11, xid, wa);
	if (c64_gfx_api.x_set_error_handler)
		(void)c64_gfx_api.x_set_error_handler(prev);
	return ok != 0 && !gfx_xerr_seen;
}

static bool query_x11_geom_locked(void *host_x11, unsigned long xid, unsigned int *w,
									unsigned int *h, unsigned int *depth_out) {
	*w = 256;
	*h = 256;
	if (depth_out)
		*depth_out = 0;
	unsigned long root = 0;
	int gx = 0, gy = 0;
	unsigned int gw = 0, gh = 0, bw = 0, depth = 0;
	if (!safe_xget_geometry_locked(host_x11, xid, &root, &gx, &gy, &gw, &gh, &bw, &depth))
		return false;
	*w = gw ? gw : 1u;
	*h = gh ? gh : 1u;
	if (depth_out)
		*depth_out = depth;
	return true;
}

static void surf_cache_visual_locked(egl_surf_entry *s) {
	if (!s->host_x11 || !s->xid)
		return;
	c64_host_xwin_attrs wa = {0};
	if (safe_xget_window_attrs_locked(s->host_x11, s->xid, &wa) && wa.visual && wa.depth > 0) {
		s->win_visual = wa.visual;
		s->win_depth = (unsigned int)wa.depth;
		return;
	}
	int scr = c64_gfx_api.x_default_screen ? c64_gfx_api.x_default_screen(s->host_x11) : 0;
	unsigned int dw = 0, dh = 0, d = 0;
	(void)query_x11_geom_locked(s->host_x11, s->xid, &dw, &dh, &d);
	if (!d)
		d = c64_gfx_api.x_default_depth ? (unsigned int)c64_gfx_api.x_default_depth(s->host_x11, scr)
										: 24u;
	s->win_depth = d;
	c64_host_xvisual_info vi = {0};
	if (d == 32u && c64_gfx_api.x_match_visual_info &&
		c64_gfx_api.x_match_visual_info(s->host_x11, scr, 32, 4 /* TrueColor */, &vi)) {
		s->win_visual = vi.visual;
	} else if (c64_gfx_api.x_default_visual) {
		s->win_visual = c64_gfx_api.x_default_visual(s->host_x11, scr);
	}
}

static bool surf_ensure_read_buf_locked(egl_surf_entry *s, unsigned int w, unsigned int h,
										bool need_ximg_buf) {
	if (!w || !h || w > 16384u || h > 16384u)
		return false;
	size_t need = (size_t)w * (size_t)h * 4u;
	if (need > s->buf_cap || !s->read_buf) {
		uint8_t *r = malloc(need);
		if (!r)
			return false;
		free(s->read_buf);
		s->read_buf = r;
		if (s->ximg_buf) {
			free(s->ximg_buf);
			s->ximg_buf = nullptr;
		}
		s->buf_cap = need;
	}
	if (need_ximg_buf && !s->ximg_buf) {
		s->ximg_buf = malloc(s->buf_cap);
		if (!s->ximg_buf)
			return false;
	}
	return true;
}

static bool surf_ensure_shm_locked(egl_surf_entry *s, unsigned int w, unsigned int h) {
	if (!w || !h || w > 16384u || h > 16384u || xshm_disabled() || !s->host_x11 || !s->win_visual || !s->win_depth)
		return false;
	if (!c64_gfx_api.xshm_query_ext || !c64_gfx_api.xshm_create_image ||
		!c64_gfx_api.xshm_detach || !c64_gfx_api.x_sync || !c64_gfx_api.xshm_attach || !c64_gfx_api.xshm_put_image)
		return false;
	if (s->shm_attached && s->shm_w == w && s->shm_h == h && s->shm_ximg)
		return true;
	if (s->shm_tried && !s->shm_attached && s->shm_w == w && s->shm_h == h)
		return false;
	surf_destroy_shm_locked(s);
	s->shm_tried = true;
	s->shm_w = w;
	s->shm_h = h;
	s->shm_info.shmid = -1;
	if (!c64_gfx_api.xshm_query_ext(s->host_x11))
		return false;
	c64_host_ximage *ximg = c64_gfx_api.xshm_create_image(
		s->host_x11, s->win_visual, s->win_depth, 2 /* ZPixmap */, nullptr, &s->shm_info, w, h);
	if (!ximg || ximg->bits_per_pixel != 32 || ximg->bytes_per_line < (int)(w * 4u) ||
		ximg->height != (int)h) {
		if (ximg && ximg->f.destroy_image)
			ximg->f.destroy_image(ximg);
		return false;
	}
	size_t shm_bytes = (size_t)ximg->bytes_per_line * (size_t)ximg->height;
	if (s->events)
		s->completion = c64_gfx_api.xshm_event_base(s->host_x11);
	if (s->completion > 0)
		shm_bytes *= 2;
	int shmid = shmget(IPC_PRIVATE, shm_bytes, IPC_CREAT | 0600);
	if (shmid < 0) {
		ximg->f.destroy_image(ximg);
		return false;
	}
	void *addr = shmat(shmid, nullptr, 0);
	if (addr == (void *)-1) {
		shmctl(shmid, IPC_RMID, nullptr);
		ximg->f.destroy_image(ximg);
		return false;
	}
	s->shm_info.shmid = shmid;
	s->shm_info.shmaddr = (char *)addr;
	s->shm_info.read_only = 0;
	ximg->data = (char *)addr;
	if (!c64_gfx_api.xshm_attach(s->host_x11, &s->shm_info)) {
		ximg->data = nullptr;
		ximg->f.destroy_image(ximg);
		shmdt(addr);
		shmctl(shmid, IPC_RMID, nullptr);
		s->shm_info = (c64_host_xshm_info){.shmid = -1};
		return false;
	}
	if (c64_gfx_api.x_sync)
		c64_gfx_api.x_sync(s->host_x11, 0);
	/* Mark segment for automatic kernel cleanup once both client and X server detach. */
	shmctl(shmid, IPC_RMID, nullptr);
	s->shm_info.shmid = -1;
	s->shm_ximg = ximg;
	s->shm_attached = true;
	return true;
}

static bool promote_surf_to_pbuffer_locked(egl_surf_entry *s, unsigned w, unsigned h) {
	c64_gfx_api_init_locked();
	if (!s || !c64_gfx_api.egl_create_pbuffer || !s->egl_dpy || !s->egl_cfg)
		return false;
	if (!w || !h)
		(void)query_x11_geom_locked(s->host_x11, s->xid, &w, &h, nullptr);
	int32_t pb_attr[] = {C64_EGL_WIDTH, (int32_t)w, C64_EGL_HEIGHT, (int32_t)h, C64_EGL_NONE};
	void *pb = c64_gfx_api.egl_create_pbuffer(s->egl_dpy, s->egl_cfg, pb_attr);
	if (!pb)
		return false;
	if (!s->pbuffer_bridge) {
		bridge_open(s);
		surf_cache_visual_locked(s);
	}
	if (s->pbuffer && s->pbuffer != s->guest_surf && c64_gfx_api.egl_destroy_surface)
		c64_gfx_api.egl_destroy_surface(s->egl_dpy, s->pbuffer);
	s->repaint = true;
	s->pbuffer_valid = false;
	s->prev_slot_full = false;
	s->has_damage = false;
	s->pbuffer = pb;
	s->width = w;
	s->height = h;
	s->pbuffer_bridge = true;
	return true;
}

static void parse_host_window_size(unsigned int *w_out, unsigned int *h_out) {
	unsigned int w = 640u, h = 480u;
	const char *env = getenv("CRAFT64_WINDOW_SIZE");
	if (env && *env) {
		unsigned int pw = 0, ph = 0;
		if (sscanf(env, "%ux%u", &pw, &ph) == 2 && pw >= 16u && pw <= 4096u && ph >= 16u &&
			ph <= 4096u) {
			w = pw;
			h = ph;
		}
	}
	*w_out = w;
	*h_out = h;
}

static unsigned long create_host_x11_window_locked(void *host_x11, unsigned int w, unsigned int h) {
	if (!host_x11 || !c64_gfx_api.x_default_root_window || !c64_gfx_api.x_create_simple_window ||
		!c64_gfx_api.x_map_window)
		return 0;
	unsigned long root = c64_gfx_api.x_default_root_window(host_x11);
	if (!root)
		return 0;
	unsigned long xid =
		c64_gfx_api.x_create_simple_window(host_x11, root, 0, 0, w, h, 0, 0, 0);
	if (!xid)
		return 0;
	if (c64_gfx_api.x_store_name) {
		const char *title = getenv("CRAFT64_WINDOW_TITLE");
		c64_gfx_api.x_store_name(host_x11, xid, (title && *title) ? title : "CRaft64");
	}
	c64_gfx_api.x_map_window(host_x11, xid);
	if (c64_gfx_api.x_sync)
		c64_gfx_api.x_sync(host_x11, 0);
	else if (c64_gfx_api.x_flush)
		c64_gfx_api.x_flush(host_x11);
	return xid;
}

static uint64_t egl_create_win_surf_common(c64_native_frame *f, void *host_sym, bool is_platform,
											bool ptr_attr) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *cfg = (void *)(uintptr_t)f->ctx->x[1];
	uint64_t win_arg = f->ctx->x[2];
	uint64_t attr_g = f->ctx->x[3];

	unsigned long xid = (unsigned long)win_arg;
	if (is_platform && win_arg) {
		uint64_t tmp = 0;
		if (c64_vm_read(f->vm, win_arg, &tmp, sizeof(tmp), nullptr) == C64_OK)
			xid = (unsigned long)tmp;
	}
	intptr_t pbuf[128];
	int32_t ibuf[128];
	const void *attrs = nullptr;
	if (ptr_attr) {
		const intptr_t *pa = nullptr;
		if (!c64_gfx_read_egl_ptr_attribs(f, attr_g, pbuf, 128, &pa))
			return 0;
		attrs = pa;
	} else {
		const int32_t *ia = nullptr;
		if (!c64_gfx_read_egl_int_attribs(f, attr_g, ibuf, 128, &ia))
			return 0;
		attrs = ia;
	}

	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	bool dpy_surfaceless = c64_gfx_is_surfaceless_dpy_locked(edpy);
	void *host_x11_pre = c64_gfx_find_host_x11_locked(edpy);
	bool owned_xid = false;
	unsigned int auto_w = 0, auto_h = 0;
	if (xid == 0 || xid > 0x1fffffffUL) {
		/* Non-X11 native window handle (e.g. Android ANativeWindow* or NULL):
			provision a real host X11 window when DISPLAY is available, or fall back
			to an offscreen Pbuffer sized by CRAFT64_WINDOW_SIZE. */
		parse_host_window_size(&auto_w, &auto_h);
		xid = 0;
		if (host_x11_pre) {
			xid = create_host_x11_window_locked(host_x11_pre, auto_w, auto_h);
			owned_xid = xid != 0;
		}
	}
	uint64_t guest_xlib = c64_gfx_find_guest_xlib_locked(edpy);
	if (!dpy_surfaceless && !owned_xid && xid && guest_xlib && f->vm) {
		uint64_t sync_pc = c64_thunk_guest_x11_sync_pc(f->vm);
		if (sync_pc) {
			pthread_mutex_unlock(&c64_gfx_lock);
			(void)c64_thunk_invoke_guest(f->vm->id, sync_pc, guest_xlib, 0, 0, 0, 0, 0, 0, 0);
			pthread_mutex_lock(&c64_gfx_lock);
			host_x11_pre = c64_gfx_find_host_x11_locked(edpy);
		}
	}
	unsigned int pre_depth = 0;
	void *window_cfg = cfg;
	if (!dpy_surfaceless && host_x11_pre && xid) {
		c64_host_xwin_attrs wa = {0};
		if (safe_xget_window_attrs_locked(host_x11_pre, xid, &wa) && wa.depth > 0) {
			pre_depth = (unsigned int)wa.depth;
			if (pre_depth == 32u && wa.visual && c64_gfx_api.x_visual_id_from_visual)
				window_cfg = c64_gfx_argb_config_locked(edpy, cfg,
					c64_gfx_api.x_visual_id_from_visual(wa.visual));
		}
	}
	bool use_pbuffer = dpy_surfaceless || !window_cfg || !xid;
	pthread_mutex_unlock(&c64_gfx_lock);

	void *surf = nullptr;
	if (!use_pbuffer) {
		if (is_platform) {
			void *(*fn)(void *, void *, void *, const void *);
			memcpy(&fn, &host_sym, sizeof(fn));
			unsigned long xid_local = xid;
			surf = fn(edpy, window_cfg, &xid_local, attrs);
		} else {
			void *(*fn)(void *, void *, unsigned long, const void *);
			memcpy(&fn, &host_sym, sizeof(fn));
			surf = fn(edpy, window_cfg, xid, attrs);
		}
	}

	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	void *host_x11 = c64_gfx_find_host_x11_locked(edpy);
	if (!surf && ((host_x11 && xid) || (auto_w && auto_h)) && c64_gfx_api.egl_create_pbuffer) {
		unsigned int w = auto_w ? auto_w : 256u;
		unsigned int h = auto_h ? auto_h : 256u;
		if (host_x11 && xid)
			(void)query_x11_geom_locked(host_x11, xid, &w, &h, nullptr);
		int32_t pb_attr[] = {C64_EGL_WIDTH, (int32_t)w, C64_EGL_HEIGHT, (int32_t)h, C64_EGL_NONE};
		surf = c64_gfx_api.egl_create_pbuffer(edpy, cfg, pb_attr);
		if (surf) {
			use_pbuffer = true;
			for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i) {
				if (!egl_surfs[i].in_use) {
					egl_surfs[i] = (egl_surf_entry){
						.in_use = true,
						.guest_surf = surf,
						.egl_dpy = edpy,
						.egl_cfg = cfg,
						.host_x11 = host_x11,
						.owned_x11 = owned_xid ? host_x11_pre : nullptr,
						.xid = xid,
						.owned_xid = owned_xid,
						.pbuffer_bridge = true,
						.pbuffer = surf,
						.width = w,
						.height = h,
						.shm_info = {.shmid = -1},
					};
					if (host_x11 && xid) {
						bridge_open(&egl_surfs[i]);
						surf_cache_visual_locked(&egl_surfs[i]);
					}
					break;
				}
			}
		}
	} else if (surf && xid) {
		for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i) {
			if (!egl_surfs[i].in_use) {
				egl_surfs[i] = (egl_surf_entry){
					.in_use = true,
					.guest_surf = surf,
					.egl_dpy = edpy,
					.egl_cfg = cfg,
					.host_x11 = host_x11,
					.owned_x11 = owned_xid ? host_x11_pre : nullptr,
					.xid = xid,
					.owned_xid = owned_xid,
					.shm_info = {.shmid = -1},
				};
				surf_cache_visual_locked(&egl_surfs[i]);
				break;
			}
		}
	}
	if (!surf && owned_xid && host_x11_pre && c64_gfx_api.x_destroy_window) {
		c64_gfx_api.x_destroy_window(host_x11_pre, xid);
		if (c64_gfx_api.x_flush)
			c64_gfx_api.x_flush(host_x11_pre);
	}
	if (c64_gfx_trace_enabled())
		fprintf(stderr,
				"[c64-gfx] createWinSurf dpy=%p xid=0x%lx owned=%d depth=%u pb=%d -> surf=%p\n",
				edpy, xid, (int)owned_xid, pre_depth, (int)use_pbuffer, surf);
	pthread_mutex_unlock(&c64_gfx_lock);
	f->ctx->x[0] = (uint64_t)(uintptr_t)surf;
	return 1;
}

uint64_t c64_thunk_egl_create_window_surface(c64_native_frame *f, void *host_sym) {
	return egl_create_win_surf_common(f, host_sym, false, false);
}
uint64_t c64_thunk_egl_create_platform_window_surface(c64_native_frame *f, void *host_sym) {
	return egl_create_win_surf_common(f, host_sym, true, true);
}
uint64_t c64_thunk_egl_create_platform_window_surface_ext(c64_native_frame *f, void *host_sym) {
	return egl_create_win_surf_common(f, host_sym, true, false);
}

uint64_t c64_thunk_egl_make_current(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *draw = (void *)(uintptr_t)f->ctx->x[1];
	void *read = (void *)(uintptr_t)f->ctx->x[2];
	void *ctx = (void *)(uintptr_t)f->ctx->x[3];

	void *real_draw = draw;
	void *real_read = read;
	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *sd = find_surf_locked(draw);
	egl_surf_entry *sr = find_surf_locked(read);
	if (sd && sd->pbuffer_bridge && sd->pbuffer)
		real_draw = sd->pbuffer;
	if (sr && sr->pbuffer_bridge && sr->pbuffer)
		real_read = sr->pbuffer;
	pthread_mutex_unlock(&c64_gfx_lock);

	uint32_t (*fn)(void *, void *, void *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, real_draw, real_read, ctx);
	if (!ok && draw) {
		pthread_mutex_lock(&c64_gfx_lock);
		c64_gfx_api_init_locked();
		int32_t err = c64_gfx_api.egl_get_error ? c64_gfx_api.egl_get_error() : C64_EGL_BAD_MATCH;
		sd = find_surf_locked(draw);
		if (err == C64_EGL_BAD_MATCH && sd && !sd->pbuffer_bridge &&
			promote_surf_to_pbuffer_locked(sd, 0, 0)) {
			real_draw = sd->pbuffer;
			real_read = (read == draw) ? sd->pbuffer : real_read;
			pthread_mutex_unlock(&c64_gfx_lock);
			ok = fn(edpy, real_draw, real_read, ctx);
		} else {
			pthread_mutex_unlock(&c64_gfx_lock);
		}
	}
	if (ok) {
		if (ctx)
			c64_thunk_set_tls_gl_domain(C64_GL_DOMAIN_HOST_EGL);
		else if (c64_thunk_get_tls_gl_domain() == C64_GL_DOMAIN_HOST_EGL)
			c64_thunk_set_tls_gl_domain(C64_GL_DOMAIN_NONE);
	}
	c64_gl_shadow_invalidate();
	if (c64_gfx_trace_enabled()) {
		static thread_local unsigned bind_count[2];
		unsigned *count = &bind_count[draw != nullptr];
		if (!ok || (ctx && *count < 16)) {
			if (ok)
				++*count;
			fprintf(stderr,
					"[c64-gfx] eglMakeCurrent(dpy=%p, draw=%p->%p, ctx=%p) -> ok=%u\n",
					edpy, draw, real_draw, ctx, ok);
		}
	}
	f->ctx->x[0] = ok;
	return 1;
}

typedef struct {
	unsigned int x, y, w, h;
} present_rect;

/* EGL damage is bottom-left based. Take its bounding box to keep a single
	readback, falling back to a full frame for absent or invalid hints. */
static present_rect damage_bounds(const int32_t *rects, int32_t count, unsigned w, unsigned h) {
	present_rect full = {0, 0, w, h};
	if (!rects || count <= 0 || count > 256)
		return full;
	unsigned left = w, bottom = h, right = 0, top = 0;
	for (int32_t i = 0; i < count; ++i, rects += 4) {
		unsigned x = (unsigned)rects[0], y = (unsigned)rects[1];
		unsigned rw = (unsigned)rects[2], rh = (unsigned)rects[3];
		if (x >= w || y >= h || !rw || !rh || rw > w - x || rh > h - y)
			return full;
		if (x < left)
			left = x;
		if (y < bottom)
			bottom = y;
		if (x + rw > right)
			right = x + rw;
		if (y + rh > top)
			top = y + rh;
	}
	return (present_rect){left, bottom, right - left, top - bottom};
}

#if defined(__riscv) && __riscv_xlen == 64
static int present_rvv_state = -1;

static inline bool present_has_rvv(void) {
	int s = __atomic_load_n(&present_rvv_state, __ATOMIC_RELAXED);
	if (__builtin_expect(s < 0, 0)) {
		s = (c64_host_capabilities().probed_isa & C64_RVV) != 0 ? 1 : 0;
		__atomic_store_n(&present_rvv_state, s, __ATOMIC_RELAXED);
	}
	return s != 0;
}

static bool present_rvv_copy_cmp_m8(uint8_t *dst, const uint8_t *src, const uint8_t *prev,
									size_t n) {
	size_t vl;
	long diff = -1;
	__asm__ volatile(
		".option push\n"
		".option arch, +v\n"
		"1:\n"
		"vsetvli %0, %4, e8, m8, ta, ma\n"
		"vle8.v v0, (%2)\n"
		"vle8.v v8, (%3)\n"
		"vse8.v v0, (%1)\n"
		"vmsne.vv v16, v0, v8\n"
		"vfirst.m %5, v16\n"
		"add %1, %1, %0\n"
		"add %2, %2, %0\n"
		"add %3, %3, %0\n"
		"sub %4, %4, %0\n"
		"bgez %5, 2f\n"
		"bnez %4, 1b\n"
		"2:\n"
		".option pop\n"
		: "=&r"(vl), "+&r"(dst), "+&r"(src), "+&r"(prev), "+&r"(n), "=&r"(diff)
		:
		: "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11",
		"v12", "v13", "v14", "v15", "v16");
	if (diff < 0)
		return false;
	if (n)
		memcpy(dst, src, n);
	return true;
}
#endif

static void copy_flip_rect(const uint8_t *src_buf, uint8_t *dst_base, const uint8_t *prev_base,
							size_t dst_stride, unsigned int rx, unsigned int dst_y0,
							unsigned int rw, unsigned int rh, bool is_bgra,
							unsigned int *dirty_top_out, unsigned int *dirty_bot_out) {
	size_t rect_stride = (size_t)rw * 4u;
	size_t dst_xoff = (size_t)rx * 4u;
	unsigned int dtop = rh, dbot = 0;
#if defined(__riscv) && __riscv_xlen == 64
	bool use_rvv = is_bgra && rect_stride >= 64u && present_has_rvv();
#endif
	if (is_bgra) {
		if (prev_base) {
			for (unsigned int row = 0; row < rh; ++row) {
				const uint8_t *src = src_buf + (size_t)(rh - 1u - row) * rect_stride;
				size_t doff = (size_t)(dst_y0 + row) * dst_stride + dst_xoff;
				uint8_t *dst = dst_base + doff;
				const uint8_t *prev = prev_base + doff;
				bool changed;
#if defined(__riscv) && __riscv_xlen == 64
				if (use_rvv)
					changed = present_rvv_copy_cmp_m8(dst, src, prev, rect_stride);
				else
#endif
				{
					changed = memcmp(src, prev, rect_stride) != 0;
					memcpy(dst, src, rect_stride);
				}
				if (changed) {
					dtop = row;
					dbot = row;
					break;
				}
			}
			if (dtop < rh) {
				for (unsigned int row = rh; row-- > dtop + 1u;) {
					const uint8_t *src = src_buf + (size_t)(rh - 1u - row) * rect_stride;
					size_t doff = (size_t)(dst_y0 + row) * dst_stride + dst_xoff;
					uint8_t *dst = dst_base + doff;
					const uint8_t *prev = prev_base + doff;
					bool changed;
#if defined(__riscv) && __riscv_xlen == 64
					if (use_rvv)
						changed = present_rvv_copy_cmp_m8(dst, src, prev, rect_stride);
					else
#endif
					{
						changed = memcmp(src, prev, rect_stride) != 0;
						memcpy(dst, src, rect_stride);
					}
					if (changed) {
						dbot = row;
						break;
					}
				}
				/* Middle dirty band needs only a 2-stream write-only copy (no prev read). */
				for (unsigned int row = dtop + 1u; row < dbot; ++row) {
					const uint8_t *src = src_buf + (size_t)(rh - 1u - row) * rect_stride;
					size_t doff = (size_t)(dst_y0 + row) * dst_stride + dst_xoff;
					memcpy(dst_base + doff, src, rect_stride);
				}
			}
		} else {
			dtop = 0;
			dbot = rh ? rh - 1u : 0;
			for (unsigned int row = 0; row < rh; ++row) {
				const uint8_t *src = src_buf + (size_t)(rh - 1u - row) * rect_stride;
				size_t doff = (size_t)(dst_y0 + row) * dst_stride + dst_xoff;
				memcpy(dst_base + doff, src, rect_stride);
			}
		}
		if (dirty_top_out)
			*dirty_top_out = dtop;
		if (dirty_bot_out)
			*dirty_bot_out = dbot;
		return;
	}
	for (unsigned int row = 0; row < rh; ++row) {
		const uint32_t *src = (const uint32_t *)(const void *)(src_buf + (size_t)(rh - 1u - row) *
																rect_stride);
		size_t doff = (size_t)(dst_y0 + row) * dst_stride + dst_xoff;
		uint32_t *dst = (uint32_t *)(void *)(dst_base + doff);
		const uint32_t *prev =
			prev_base ? (const uint32_t *)(const void *)(prev_base + doff) : nullptr;
		bool changed = !prev;
		for (unsigned int col = 0; col < rw; ++col) {
			uint32_t px = src[col];
			uint32_t out_px =
				(px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
			dst[col] = out_px;
			if (prev && out_px != prev[col])
				changed = true;
		}
		if (changed) {
			if (dtop == rh)
				dtop = row;
			dbot = row;
		}
	}
	if (dirty_top_out)
		*dirty_top_out = dtop;
	if (dirty_bot_out)
		*dirty_bot_out = dbot;
}

static uint64_t egl_swap_common(c64_native_frame *f, void *host_sym, bool with_damage) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *surf = (void *)(uintptr_t)f->ctx->x[1];
	uint64_t rects_g = with_damage ? f->ctx->x[2] : 0;
	int32_t nrects = with_damage ? (int32_t)f->ctx->x[3] : 0;

	void *rects_owned = nullptr;
	const int32_t *rects = nullptr;
	if (with_damage && rects_g && nrects > 0 && nrects <= 256)
		rects = c64_gfx_read_buf(f, rects_g, (size_t)nrects * 4u * sizeof(int32_t), &rects_owned);

	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	egl_surf_entry *s = idle_surf_locked(surf);
	if (!s || !s->pbuffer_bridge) {
		bool tracked_native = s && s->egl_dpy == edpy;
		unsigned long xid = s && c64_gfx_trace_enabled() && s->swaps++ < 4 ? s->xid : 0;
		uint32_t (*fallback_swap)(void *, void *) = c64_gfx_api.egl_swap_buffers;
		int32_t (*get_err)(void) = c64_gfx_api.egl_get_error;
		pthread_mutex_unlock(&c64_gfx_lock);
		if (with_damage && host_sym != (void *)(uintptr_t)1) {
			uint32_t (*fn)(void *, void *, const int32_t *, int32_t);
			memcpy(&fn, &host_sym, sizeof(fn));
			uint32_t ok = fn(edpy, surf, rects, nrects);
			if (!ok && tracked_native && fallback_swap) {
				if (get_err)
					(void)get_err();
				ok = fallback_swap(edpy, surf);
			}
			f->ctx->x[0] = ok;
		} else if (host_sym == (void *)(uintptr_t)1) {
			f->ctx->x[0] = fallback_swap ? fallback_swap(edpy, surf) : 0;
		} else {
			uint32_t (*fn)(void *, void *);
			memcpy(&fn, &host_sym, sizeof(fn));
			f->ctx->x[0] = fn(edpy, surf);
		}
		if (xid)
			fprintf(stderr, "[c64-gfx] native swap xid=0x%lx pb=0 ok=%u\n", xid, (unsigned)f->ctx->x[0]);
		free(rects_owned);
		return 1;
	}

	unsigned int w = s->width, h = s->height;
	bool trace = c64_gfx_trace_enabled();
	uint64_t wait_ns = 0, read_ns = 0, flip_ns = 0, put_ns = 0;
	if (s->events)
		bridge_poll(s);
	bool check = !s->events || s->check_size || !s->swaps;
	unsigned int nw = w, nh = h;
	bool geom_ok = check && !s->destroyed &&
		query_x11_geom_locked(s->host_x11, s->xid, &nw, &nh, nullptr);
	bool resize = geom_ok && (nw != w || nh != h);
	if (!s->win_visual && !s->destroyed)
		surf_cache_visual_locked(s);
	if (geom_ok)
		s->check_size = resize;
	if (s->destroyed || (check && !geom_ok)) {
		pthread_mutex_unlock(&c64_gfx_lock);
		free(rects_owned);
		f->ctx->x[0] = 0;
		return 1;
	}
	present_rect area = {0, 0, w, h};
	if (s->events && !s->repaint && !resize) {
		if (with_damage && rects && nrects > 0)
			area = damage_bounds(rects, nrects, w, h);
		else if (!with_damage && s->has_damage && s->dmg_w && s->dmg_h &&
				s->dmg_x < w && s->dmg_y < h &&
				s->dmg_w <= w - s->dmg_x && s->dmg_h <= h - s->dmg_y)
			area = (present_rect){s->dmg_x, s->dmg_y, s->dmg_w, s->dmg_h};
	}
	bool full_frame = area.x == 0 && area.y == 0 && area.w == w && area.h == h;
	unsigned int pre_expose = s->expose_seq;
	s->has_damage = false;
	unsigned y = h - area.y - area.h;
	if (c64_gfx_api.gl_read_pixels && s->host_x11 && s->xid && s->win_visual) {
		if (!s->gc && c64_gfx_api.x_create_gc)
			s->gc = c64_gfx_api.x_create_gc(s->host_x11, s->xid, 0, nullptr);
		bool use_shm = s->gc && surf_ensure_shm_locked(s, w, h);
		if (s->gc && surf_ensure_read_buf_locked(s, w, h, !use_shm)) {
			/* Pin buffers across driver synchronization and the row copy. Other
				surfaces remain usable. Resize and destruction serialize on this entry. */
			s->presenting = true;
			pthread_mutex_unlock(&c64_gfx_lock);
			void *cur_ctx = c64_gfx_api.egl_get_current_context ? c64_gfx_api.egl_get_current_context()
																: nullptr;
			void *cur_draw = c64_gfx_api.egl_get_current_surface
								? c64_gfx_api.egl_get_current_surface(C64_EGL_DRAW)
								: nullptr;
			void *cur_read = c64_gfx_api.egl_get_current_surface
								? c64_gfx_api.egl_get_current_surface(C64_EGL_READ)
								: nullptr;
			bool rebind_pb = cur_ctx && s->pbuffer && cur_read != s->pbuffer &&
							c64_gfx_api.egl_make_current;
			if (rebind_pb)
				(void)c64_gfx_api.egl_make_current(edpy, s->pbuffer, s->pbuffer, cur_ctx);

			int32_t prev_pbo = 0, prev_fbo = 0, prev_align = 4, prev_row = 0, prev_skip_r = 0,
					prev_skip_p = 0;
			if (c64_gfx_api.gl_get_integerv)
				c64_gfx_api.gl_get_integerv(C64_GL_READ_FRAMEBUFFER_BINDING, &prev_fbo);
			if (!c64_gl_shadow_pack_state(cur_ctx, &prev_pbo, &prev_align, &prev_row, &prev_skip_r,
										&prev_skip_p) &&
				c64_gfx_api.gl_get_integerv) {
				c64_gfx_api.gl_get_integerv(C64_GL_PIXEL_PACK_BUFFER_BINDING, &prev_pbo);
				c64_gfx_api.gl_get_integerv(C64_GL_PACK_ALIGNMENT, &prev_align);
				c64_gfx_api.gl_get_integerv(C64_GL_PACK_ROW_LENGTH, &prev_row);
				c64_gfx_api.gl_get_integerv(C64_GL_PACK_SKIP_ROWS, &prev_skip_r);
				c64_gfx_api.gl_get_integerv(C64_GL_PACK_SKIP_PIXELS, &prev_skip_p);
			}
			if (prev_fbo && c64_gfx_api.gl_bind_framebuffer)
				c64_gfx_api.gl_bind_framebuffer(C64_GL_READ_FRAMEBUFFER, 0);
			if (prev_pbo && c64_gfx_api.gl_bind_buffer)
				c64_gfx_api.gl_bind_buffer(C64_GL_PIXEL_PACK_BUFFER, 0);
			if (c64_gfx_api.gl_pixel_storei) {
				if (prev_align != 4)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_ALIGNMENT, 4);
				if (prev_row)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_ROW_LENGTH, 0);
				if (prev_skip_r)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_ROWS, 0);
				if (prev_skip_p)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_PIXELS, 0);
			}

			pthread_mutex_lock(&c64_gfx_lock);
			bool bgra = probe_bgra_read_locked();
			pthread_mutex_unlock(&c64_gfx_lock);
			uint64_t t_read = trace ? c64_monotonic_ns() : 0;
			c64_gfx_api.gl_read_pixels((int32_t)area.x, (int32_t)area.y, (int32_t)area.w, (int32_t)area.h,
										bgra ? C64_GL_BGRA : C64_GL_RGBA, C64_GL_UNSIGNED_BYTE,
										s->read_buf);
			if (trace)
				read_ns = c64_monotonic_ns() - t_read;
			bool need_gl_err = (trace || !s->pbuffer_valid) && c64_gfx_api.gl_get_error;
			uint32_t gl_err = need_gl_err ? c64_gfx_api.gl_get_error() : 0u;

			if (c64_gfx_api.gl_pixel_storei) {
				if (prev_align != 4)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_ALIGNMENT, prev_align);
				if (prev_row)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_ROW_LENGTH, prev_row);
				if (prev_skip_r)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_ROWS, prev_skip_r);
				if (prev_skip_p)
					c64_gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_PIXELS, prev_skip_p);
			}
			if (prev_pbo && c64_gfx_api.gl_bind_buffer)
				c64_gfx_api.gl_bind_buffer(C64_GL_PIXEL_PACK_BUFFER, (uint32_t)prev_pbo);
			if (prev_fbo && c64_gfx_api.gl_bind_framebuffer)
				c64_gfx_api.gl_bind_framebuffer(C64_GL_READ_FRAMEBUFFER, (uint32_t)prev_fbo);
			if (rebind_pb)
				(void)c64_gfx_api.egl_make_current(edpy, cur_draw, cur_read, cur_ctx);

			/* Wait for an available XShm slot only after glReadPixels has
				finished, overlapping X server blit completion with GPU readback. */
			bool destroyed_mid = false;
			bool can_diff = false;
			if (use_shm && s->events) {
				uint64_t t_wait = trace ? c64_monotonic_ns() : 0;
				pthread_mutex_lock(&c64_gfx_lock);
				bridge_poll(s);
				destroyed_mid = s->destroyed;
				if (!destroyed_mid && (s->completion <= 0 || s->pending >= 2)) {
					c64_gfx_api.x_sync(s->host_x11, 0);
					bridge_poll(s);
					destroyed_mid = s->destroyed;
					s->pending = 0;
				}
				can_diff = !destroyed_mid && s->completion > 0 && full_frame && w >= 64u &&
						h >= 64u && s->prev_slot_full && !s->repaint && !resize &&
						s->expose_seq == pre_expose;
				pthread_mutex_unlock(&c64_gfx_lock);
				if (trace)
					wait_ns = c64_monotonic_ns() - t_wait;
			}

			size_t stride = use_shm ? (size_t)s->shm_ximg->bytes_per_line : (size_t)w * 4u;
			uint8_t *dst = use_shm ? (uint8_t *)s->shm_info.shmaddr + s->slot * stride * h
									: s->ximg_buf;
			const uint8_t *prev_buf =
				can_diff ? (const uint8_t *)s->shm_info.shmaddr + (s->slot ^ 1u) * stride * h
						: nullptr;
			unsigned int dirty_top = 0, dirty_bot = area.h ? area.h - 1u : 0u;
			uint64_t t_flip = trace ? c64_monotonic_ns() : 0;
			if (!destroyed_mid)
				copy_flip_rect(s->read_buf, dst, prev_buf, stride, area.x, y, area.w, area.h, bgra,
							&dirty_top, &dirty_bot);
			if (trace)
				flip_ns = c64_monotonic_ns() - t_flip;
			pthread_mutex_lock(&c64_gfx_lock);
			++s->swaps;
			bool presented = false;
			uint64_t t_put = trace ? c64_monotonic_ns() : 0;
			if (!destroyed_mid && !s->destroyed) {
				if (use_shm) {
					unsigned int put_x = area.x, put_y = y, put_w = area.w, put_h = area.h;
					if (can_diff && !s->repaint && s->expose_seq == pre_expose) {
						if (dirty_top < area.h && dirty_top <= dirty_bot) {
							put_y = y + dirty_top;
							put_h = dirty_bot - dirty_top + 1u;
						} else {
							put_w = 1u;
							put_h = 1u;
						}
					}
					s->shm_ximg->data = (char *)dst;
					bool async = s->completion > 0;
					if (c64_gfx_api.xshm_put_image(s->host_x11, s->xid, s->gc, s->shm_ximg,
								(int)put_x, (int)put_y, (int)put_x, (int)put_y, put_w, put_h,
								async)) {
						if (async) {
							s->slot ^= 1u;
							++s->pending;
						}
						presented = true;
					}
				} else if (c64_gfx_api.x_create_image && c64_gfx_api.x_put_image) {
					c64_host_ximage *ximg = c64_gfx_api.x_create_image(
						s->host_x11, s->win_visual, s->win_depth, 2 /* ZPixmap */, 0,
						(char *)dst, w, h, 32, (int)stride);
					if (ximg) {
						c64_gfx_api.x_put_image(s->host_x11, s->xid, s->gc, ximg, (int)area.x,
											(int)y, (int)area.x, (int)y, area.w, area.h);
						ximg->data = nullptr;
						if (ximg->f.destroy_image)
							ximg->f.destroy_image(ximg);
						presented = true;
					}
				}
				if (presented && c64_gfx_api.x_flush)
					c64_gfx_api.x_flush(s->host_x11);
			}
			if (!presented) {
				s->repaint = true;
				s->prev_slot_full = false;
			} else if (full_frame && s->expose_seq == pre_expose) {
				s->repaint = false;
				s->prev_slot_full = use_shm && s->completion > 0 && !resize;
			} else {
				s->prev_slot_full = false;
			}
			if (trace)
				put_ns = c64_monotonic_ns() - t_put;
			uint64_t total_px = (uint64_t)w * (uint64_t)h;
			uint64_t damage_px = (uint64_t)area.w * (uint64_t)area.h;
			++s->present_stats.swaps;
			s->present_stats.damage_px += damage_px;
			s->present_stats.total_px += total_px;
			if (trace) {
				s->present_stats.wait_ns += wait_ns;
				s->present_stats.read_ns += read_ns;
				s->present_stats.flip_ns += flip_ns;
				s->present_stats.put_ns += put_ns;
				++s->traced_swaps;
				if (s->swaps <= 12 || c64_gfx_trace_all()) {
					unsigned damage_pct =
						total_px ? (unsigned)((damage_px * 100u + total_px / 2u) / total_px) : 100u;
					fprintf(stderr,
							"[c64-gfx] swap #%u pb=1 xid=0x%lx %ux%u read=%ux%u"
							" damage_px=%" PRIu64 " damage_pct=%u shm=%d double=%d bgra=%d"
							" fbo=%d err=0x%x wait_ns=%" PRIu64 " read_ns=%" PRIu64
							" flip_ns=%" PRIu64 " put_ns=%" PRIu64 "\n",
							s->swaps, s->xid, w, h, area.w, area.h, damage_px, damage_pct,
							(int)use_shm, (int)(s->completion > 0), (int)bgra, prev_fbo, gl_err,
							wait_ns, read_ns, flip_ns, put_ns);
				}
			}
			s->presenting = false;
			if (presented && !gl_err)
				s->pbuffer_valid = true;
			pthread_cond_broadcast(&present_done);
		}
	}

	if (resize) {
		void *old_pb = s->pbuffer;
		if (promote_surf_to_pbuffer_locked(s, nw, nh) && c64_gfx_api.egl_make_current && old_pb) {
			void *cur_ctx =
				c64_gfx_api.egl_get_current_context ? c64_gfx_api.egl_get_current_context() : nullptr;
			if (cur_ctx)
				c64_gfx_api.egl_make_current(edpy, s->pbuffer, s->pbuffer, cur_ctx);
		}
	}
	pthread_mutex_unlock(&c64_gfx_lock);
	free(rects_owned);
	f->ctx->x[0] = 1;
	return 1;
}

uint64_t c64_thunk_egl_swap_buffers(c64_native_frame *f, void *host_sym) {
	return egl_swap_common(f, host_sym, false);
}
uint64_t c64_thunk_egl_swap_buffers_damage(c64_native_frame *f, void *host_sym) {
	return egl_swap_common(f, host_sym, true);
}

uint64_t c64_thunk_egl_set_damage_region(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *surf = (void *)(uintptr_t)f->ctx->x[1];
	uint64_t rects_g = f->ctx->x[2];
	int32_t nrects = (int32_t)f->ctx->x[3];

	void *owned = nullptr;
	const int32_t *rects = nullptr;
	if (rects_g && nrects > 0 && nrects <= 256)
		rects = c64_gfx_read_buf(f, rects_g, (size_t)nrects * 4u * sizeof(int32_t), &owned);

	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *s = find_surf_locked(surf);
	bool tracked = s && s->egl_dpy == edpy;
	bool is_pb = tracked && s->pbuffer_bridge;
	int32_t (*get_err)(void) = c64_gfx_api.egl_get_error;
	if (is_pb) {
		if (rects && nrects > 0 && s->width && s->height) {
			present_rect r = damage_bounds(rects, nrects, s->width, s->height);
			s->dmg_x = r.x;
			s->dmg_y = r.y;
			s->dmg_w = r.w;
			s->dmg_h = r.h;
			s->has_damage = true;
		} else {
			s->has_damage = false;
		}
	}
	pthread_mutex_unlock(&c64_gfx_lock);
	if (is_pb) {
		free(owned);
		f->ctx->x[0] = 1;
		return 1;
	}
	if (host_sym == (void *)(uintptr_t)1) {
		free(owned);
		f->ctx->x[0] = 1;
		return 1;
	}
	uint32_t (*fn)(void *, void *, const int32_t *, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, surf, rects, nrects);
	if (!ok && tracked) {
		if (get_err)
			(void)get_err();
		ok = 1;
	}
	f->ctx->x[0] = ok;
	free(owned);
	return 1;
}

bool c64_gfx_present_stats_get(void *guest_surf, c64_gfx_present_stats *out) {
	if (!guest_surf || !out)
		return false;
	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *s = find_surf_locked(guest_surf);
	bool found = s != nullptr;
	if (found)
		*out = s->present_stats;
	pthread_mutex_unlock(&c64_gfx_lock);
	return found;
}

uint64_t c64_thunk_egl_destroy_surface(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *surf = (void *)(uintptr_t)f->ctx->x[1];
	uint32_t (*fn)(void *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));

	void *extra_pb = nullptr;
	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *s = idle_surf_locked(surf);
	if (s) {
		if (s->traced_swaps) {
			uint64_t n = s->traced_swaps;
			unsigned avg_damage = s->present_stats.total_px
									? (unsigned)((s->present_stats.damage_px * 100u +
												s->present_stats.total_px / 2u) /
												s->present_stats.total_px)
									: 100u;
			fprintf(stderr,
					"[c64-gfx] present-summary xid=0x%lx swaps=%" PRIu64 " avg_wait_ns=%" PRIu64
					" avg_read_ns=%" PRIu64 " avg_flip_ns=%" PRIu64 " avg_put_ns=%" PRIu64
					" avg_damage_pct=%u\n",
					s->xid, n, s->present_stats.wait_ns / n, s->present_stats.read_ns / n,
					s->present_stats.flip_ns / n, s->present_stats.put_ns / n, avg_damage);
		}
		if (s->pbuffer && s->pbuffer != s->guest_surf)
			extra_pb = s->pbuffer;
		if (s->gc && s->host_x11 && c64_gfx_api.x_free_gc)
			c64_gfx_api.x_free_gc(s->host_x11, s->gc);
		surf_free_buffers_locked(s);
		if (s->events)
			c64_gfx_api.x_close_display(s->host_x11);
		if (s->owned_xid && s->owned_x11 && s->xid && c64_gfx_api.x_destroy_window) {
			c64_gfx_api.x_destroy_window(s->owned_x11, s->xid);
			if (c64_gfx_api.x_flush)
				c64_gfx_api.x_flush(s->owned_x11);
		}
		*s = (egl_surf_entry){0};
	}
	pthread_mutex_unlock(&c64_gfx_lock);

	if (extra_pb)
		fn(edpy, extra_pb);
	f->ctx->x[0] = fn(edpy, surf);
	return 1;
}

uint64_t c64_thunk_egl_get_current_surface(c64_native_frame *f, void *host_sym) {
	int32_t readdraw = (int32_t)f->ctx->x[0];
	void *(*fn)(int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *surf = fn(readdraw);
	if (surf) {
		pthread_mutex_lock(&c64_gfx_lock);
		for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i) {
			if (egl_surfs[i].in_use && egl_surfs[i].pbuffer_bridge &&
				egl_surfs[i].pbuffer == surf) {
				surf = egl_surfs[i].guest_surf;
				break;
			}
		}
		pthread_mutex_unlock(&c64_gfx_lock);
	}
	f->ctx->x[0] = (uint64_t)(uintptr_t)surf;
	return 1;
}

uint64_t c64_thunk_egl_query_surface(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *surf = (void *)(uintptr_t)f->ctx->x[1];
	int32_t attr = (int32_t)f->ctx->x[2];
	uint64_t val_g = f->ctx->x[3];

	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *s = find_surf_locked(surf);
	bool tracked = s && s->egl_dpy == edpy;
	bool is_pb = tracked && s->pbuffer_bridge && s->pbuffer;
	bool pb_valid = is_pb && s->pbuffer_valid;
	if (is_pb)
		surf = s->pbuffer;
	pthread_mutex_unlock(&c64_gfx_lock);

	if (is_pb && attr == C64_EGL_BUFFER_AGE_KHR) {
		int32_t age = pb_valid ? 1 : 0;
		if (val_g)
			(void)c64_vm_write(f->vm, val_g, &age, sizeof(age), nullptr);
		f->ctx->x[0] = 1;
		return 1;
	}

	int32_t val = 0;
	uint32_t (*fn)(void *, void *, int32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, surf, attr, &val);
	if (!ok && tracked && attr == C64_EGL_BUFFER_AGE_KHR && c64_gfx_api.egl_get_error) {
		if (c64_gfx_api.egl_get_error() == C64_EGL_BAD_ATTRIBUTE) {
			val = 0;
			ok = 1;
		}
	}
	if (ok && val_g)
		(void)c64_vm_write(f->vm, val_g, &val, sizeof(val), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}
