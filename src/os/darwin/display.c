#define _GNU_SOURCE
#include "os/darwin/internal.h"
#include "bridge/thunk/host_thunk.h"
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>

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
} darwin_ximage;

typedef struct {
	unsigned long shmseg;
	int shmid;
	char *shmaddr;
	int read_only;
} darwin_xshm_info;

typedef struct {
	void *lib;
	void *xext;
	void *dpy;
	unsigned long win;
	void *gc;
	void *visual;
	unsigned int depth;
	unsigned int width;
	unsigned int height;
	uint8_t *rgba_bounce;
	size_t rgba_cap;
	uint8_t *bgra;
	size_t bgra_cap;
	bool shm_tried;
	bool shm_attached;
	darwin_xshm_info shm_info;
	darwin_ximage *shm_img;
	unsigned int shm_w;
	unsigned int shm_h;
	void *(*open_display)(const char *);
	int (*close_display)(void *);
	int (*default_screen)(void *);
	unsigned long (*default_root)(void *);
	void *(*default_visual)(void *, int);
	int (*default_depth)(void *, int);
	unsigned long (*create_simple_window)(void *, unsigned long, int, int, unsigned int,
										unsigned int, unsigned int, unsigned long, unsigned long);
	int (*store_name)(void *, unsigned long, const char *);
	int (*map_window)(void *, unsigned long);
	int (*destroy_window)(void *, unsigned long);
	void *(*create_gc)(void *, unsigned long, unsigned long, void *);
	int (*free_gc)(void *, void *);
	darwin_ximage *(*create_image)(void *, void *, unsigned int, int, int, char *, unsigned int,
									unsigned int, int, int);
	int (*put_image)(void *, unsigned long, void *, darwin_ximage *, int, int, int, int,
					unsigned int, unsigned int);
	int (*flush)(void *);
	int (*sync)(void *, int);
	int (*xshm_query)(void *);
	darwin_ximage *(*xshm_create_image)(void *, void *, unsigned int, int, char *,
										darwin_xshm_info *, unsigned int, unsigned int);
	int (*xshm_attach)(void *, darwin_xshm_info *);
	int (*xshm_detach)(void *, darwin_xshm_info *);
	int (*xshm_put_image)(void *, unsigned long, void *, darwin_ximage *, int, int, int, int,
						unsigned int, unsigned int, int);
} darwin_display;

static bool load_x11_syms(darwin_display *d) {
	d->lib = c64_dlopen("libX11.so.6");
	if (!d->lib)
		return false;
	void *s;
#define LOAD_SYM(field, name)                                                                      \
	do {                                                                                           \
		s = c64_dlsym(d->lib, name);                                                               \
		if (!s)                                                                                    \
			return false;                                                                          \
		memcpy(&d->field, &s, sizeof(s));                                                          \
	} while (0)
	LOAD_SYM(open_display, "XOpenDisplay");
	LOAD_SYM(close_display, "XCloseDisplay");
	LOAD_SYM(default_screen, "XDefaultScreen");
	LOAD_SYM(default_root, "XDefaultRootWindow");
	LOAD_SYM(default_visual, "XDefaultVisual");
	LOAD_SYM(default_depth, "XDefaultDepth");
	LOAD_SYM(create_simple_window, "XCreateSimpleWindow");
	LOAD_SYM(store_name, "XStoreName");
	LOAD_SYM(map_window, "XMapWindow");
	LOAD_SYM(destroy_window, "XDestroyWindow");
	LOAD_SYM(create_gc, "XCreateGC");
	LOAD_SYM(free_gc, "XFreeGC");
	LOAD_SYM(create_image, "XCreateImage");
	LOAD_SYM(put_image, "XPutImage");
	LOAD_SYM(flush, "XFlush");
	LOAD_SYM(sync, "XSync");
#undef LOAD_SYM
	d->xext = c64_dlopen("libXext.so.6");
	if (d->xext) {
#define LOAD_EXT(field, name)                                                                      \
	do {                                                                                           \
		s = c64_dlsym(d->xext, name);                                                              \
		memcpy(&d->field, &s, sizeof(s));                                                          \
	} while (0)
		LOAD_EXT(xshm_query, "XShmQueryExtension");
		LOAD_EXT(xshm_create_image, "XShmCreateImage");
		LOAD_EXT(xshm_attach, "XShmAttach");
		LOAD_EXT(xshm_detach, "XShmDetach");
		LOAD_EXT(xshm_put_image, "XShmPutImage");
#undef LOAD_EXT
	}
	return true;
}

static void destroy_shm(darwin_display *d) {
	if (d->shm_attached && d->dpy && d->xshm_detach) {
		d->xshm_detach(d->dpy, &d->shm_info);
		if (d->sync)
			d->sync(d->dpy, 0);
	}
	d->shm_attached = false;
	if (d->shm_img) {
		d->shm_img->data = nullptr;
		if (d->shm_img->f.destroy_image)
			d->shm_img->f.destroy_image(d->shm_img);
		d->shm_img = nullptr;
	}
	if (d->shm_info.shmaddr && d->shm_info.shmaddr != (char *)-1)
		shmdt(d->shm_info.shmaddr);
	if (d->shm_info.shmid >= 0 && d->shm_tried)
		shmctl(d->shm_info.shmid, IPC_RMID, nullptr);
	d->shm_info = (darwin_xshm_info){.shmid = -1};
	d->shm_w = 0;
	d->shm_h = 0;
	d->shm_tried = false;
}

static bool ensure_shm(darwin_display *d, unsigned int w, unsigned int h) {
	if (!d->xshm_query || !d->xshm_create_image || !d->xshm_attach || !d->xshm_detach ||
		!d->xshm_put_image)
		return false;
	if (d->shm_attached && d->shm_w == w && d->shm_h == h && d->shm_img)
		return true;
	if (d->shm_tried && !d->shm_attached && d->shm_w == w && d->shm_h == h)
		return false;
	destroy_shm(d);
	d->shm_tried = true;
	d->shm_w = w;
	d->shm_h = h;
	d->shm_info.shmid = -1;
	if (!d->xshm_query(d->dpy))
		return false;
	darwin_ximage *img = d->xshm_create_image(d->dpy, d->visual, d->depth, 2 /* ZPixmap */,
											nullptr, &d->shm_info, w, h);
	if (!img || img->bits_per_pixel != 32 || img->bytes_per_line != (int)(w * 4u) ||
		img->height != (int)h) {
		if (img && img->f.destroy_image)
			img->f.destroy_image(img);
		return false;
	}
	size_t bytes = (size_t)img->bytes_per_line * (size_t)img->height;
	int shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
	if (shmid < 0) {
		if (img->f.destroy_image)
			img->f.destroy_image(img);
		return false;
	}
	void *addr = shmat(shmid, nullptr, 0);
	if (addr == (void *)-1) {
		shmctl(shmid, IPC_RMID, nullptr);
		if (img->f.destroy_image)
			img->f.destroy_image(img);
		return false;
	}
	d->shm_info.shmid = shmid;
	d->shm_info.shmaddr = (char *)addr;
	d->shm_info.read_only = 0;
	img->data = (char *)addr;
	if (!d->xshm_attach(d->dpy, &d->shm_info)) {
		img->data = nullptr;
		if (img->f.destroy_image)
			img->f.destroy_image(img);
		shmdt(addr);
		shmctl(shmid, IPC_RMID, nullptr);
		d->shm_info = (darwin_xshm_info){.shmid = -1};
		return false;
	}
	d->sync(d->dpy, 0);
	shmctl(shmid, IPC_RMID, nullptr);
	d->shm_info.shmid = -1;
	d->shm_img = img;
	d->shm_attached = true;
	return true;
}

static const uint8_t *direct_read_ptr(const c64_vm *vm, uint64_t gaddr, size_t bytes) {
	uint64_t ap = c64_vm_aperture(vm);
	if (!vm || !vm->direct.permissions || !bytes || gaddr >= ap ||
		bytes > ap - gaddr)
		return nullptr;
	uint64_t first = gaddr >> 12, last = (gaddr + bytes - 1u) >> 12;
	for (uint64_t pg = first; pg <= last; ++pg)
		if (!(vm->direct.permissions[pg] & C64_PERM_READ))
			return nullptr;
	return (const uint8_t *)(vm->direct.bias + gaddr);
}

static void swizzle_rgba_to_bgra(uint8_t *dst_bytes, const uint8_t *src_bytes, size_t pixels) {
	for (size_t i = 0; i < pixels; ++i) {
		uint32_t px;
		memcpy(&px, src_bytes + i * 4u, sizeof(px));
		uint32_t bgra = ((px & 0x00ff0000u) >> 16) | (px & 0x0000ff00u) |
						((px & 0x000000ffu) << 16) | 0xff000000u;
		memcpy(dst_bytes + i * 4u, &bgra, sizeof(bgra));
	}
}

uint64_t c64_darwin_present_rgba(c64_darwin_process *p, uint64_t guest_rgba, uint32_t width,
								uint32_t height) {
	if (!p || !guest_rgba || width < 16u || width > 4096u || height < 16u || height > 4096u)
		return 1u;
	size_t pixels = (size_t)width * (size_t)height;
	size_t bytes = pixels * 4u;

	const uint8_t *src = direct_read_ptr(p->vm, guest_rgba, bytes);
	darwin_display *d = p->display;
	if (!d) {
		if (p->display_failed)
			return 0u;
		const char *dname = getenv("DISPLAY");
		if (!dname || !*dname) {
			p->display_failed = true;
			return 0u; /* Headless no-op success when DISPLAY is unset. */
		}
		d = calloc(1, sizeof(*d));
		if (!d)
			return 1u;
		d->shm_info.shmid = -1;
		if (!load_x11_syms(d)) {
			free(d);
			p->display_failed = true;
			return 0u;
		}
		d->dpy = d->open_display(dname);
		if (!d->dpy) {
			free(d);
			p->display_failed = true;
			return 0u;
		}
		int scr = d->default_screen(d->dpy);
		unsigned long root = d->default_root(d->dpy);
		d->visual = d->default_visual(d->dpy, scr);
		int depth = d->default_depth(d->dpy, scr);
		d->depth = depth > 0 ? (unsigned int)depth : 24u;
		d->win = d->create_simple_window(d->dpy, root, 0, 0, width, height, 0, 0, 0);
		if (!d->win) {
			d->close_display(d->dpy);
			free(d);
			p->display_failed = true;
			return 1u;
		}
		d->store_name(d->dpy, d->win, "CRaft64 Darwin");
		d->map_window(d->dpy, d->win);
		d->gc = d->create_gc(d->dpy, d->win, 0, nullptr);
		d->sync(d->dpy, 0);
		d->width = width;
		d->height = height;
		p->display = d;
	}

	if (!src) {
		if (bytes > d->rgba_cap) {
			uint8_t *nb = realloc(d->rgba_bounce, bytes);
			if (!nb)
				return 1u;
			d->rgba_bounce = nb;
			d->rgba_cap = bytes;
		}
		if (c64_vm_read(p->vm, guest_rgba, d->rgba_bounce, bytes, nullptr) != C64_OK)
			return 1u;
		src = d->rgba_bounce;
	}

	if (d->gc && ensure_shm(d, width, height)) {
		swizzle_rgba_to_bgra((uint8_t *)d->shm_img->data, src, pixels);
		d->xshm_put_image(d->dpy, d->win, d->gc, d->shm_img, 0, 0, 0, 0, width, height, 0);
		d->flush(d->dpy);
		return 0u;
	}

	if (bytes > d->bgra_cap) {
		uint8_t *nb = realloc(d->bgra, bytes);
		if (!nb)
			return 1u;
		d->bgra = nb;
		d->bgra_cap = bytes;
	}
	swizzle_rgba_to_bgra(d->bgra, src, pixels);
	darwin_ximage *img = d->create_image(d->dpy, d->visual, d->depth, 2 /* ZPixmap */, 0,
										(char *)d->bgra, width, height, 32, (int)(width * 4u));
	if (img && d->gc) {
		d->put_image(d->dpy, d->win, d->gc, img, 0, 0, 0, 0, width, height);
		img->data = nullptr;
		if (img->f.destroy_image)
			img->f.destroy_image(img);
		d->flush(d->dpy);
	}
	return 0u;
}

void c64_darwin_display_destroy(c64_darwin_process *p) {
	if (!p || !p->display)
		return;
	darwin_display *d = p->display;
	if (d->dpy) {
		destroy_shm(d);
		if (d->gc && d->free_gc)
			d->free_gc(d->dpy, d->gc);
		if (d->win && d->destroy_window)
			d->destroy_window(d->dpy, d->win);
		if (d->close_display)
			d->close_display(d->dpy);
	}
	free(d->rgba_bounce);
	free(d->bgra);
	free(d);
	p->display = nullptr;
}
