#include "bridge/graphics/vaapi.h"
#include <unistd.h>

typedef struct {
	unsigned type, value;
} config_attr;
static_assert(sizeof(config_attr) == 8 && sizeof(c64_va_image_format) == 48);

static const char *const va_names[] = {"libva.so.2", "libva.so", nullptr};
static const char *const drm_names[] = {"libva-drm.so.2", "libva-drm.so", nullptr};
static const char *const x11_names[] = {"libva-x11.so.2", "libva-x11.so", nullptr};
static pthread_once_t va_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t displays_lock = PTHREAD_MUTEX_INITIALIZER;
static c64_va_display *displays;
static uint64_t next_token = 1;
c64_va_helpers c64_va_api;

/* Cleanup and sized output queries can need symbols the guest never imports. */
static void load_helpers(void) {
	void *lib = c64_dlopen(va_names[0]);
	if (!lib)
		lib = c64_dlopen(va_names[1]);
	if (!lib)
		return;
#define LOAD(field, name) do { \
		void *sym = c64_dlsym(lib, name); \
		memcpy(&c64_va_api.field, &sym, sizeof(sym)); \
	} while (0)
	LOAD(terminate, "vaTerminate");
	LOAD(profiles, "vaMaxNumProfiles");
	LOAD(entries, "vaMaxNumEntrypoints");
	LOAD(attributes, "vaMaxNumConfigAttributes");
	LOAD(formats, "vaMaxNumImageFormats");
	LOAD(unmap, "vaUnmapBuffer");
	LOAD(destroy_buffer, "vaDestroyBuffer");
	LOAD(destroy_image, "vaDestroyImage");
	LOAD(destroy_surfaces, "vaDestroySurfaces");
#undef LOAD
}

static uint64_t display_drm(c64_native_frame *f, void *symbol) {
	pthread_once(&va_once, load_helpers);
	int guest = (int)f->ctx->x[0];
	f->ctx->x[0] = 0;
	if (!c64_va_api.terminate)
		return 1;
	c64_va_display *d = calloc(1, sizeof(*d));
	if (!d)
		return 1;
	d->fd = c64_thunk_dup_guest_fd(guest);
	if (d->fd < 0 || pthread_mutex_init(&d->lock, nullptr)) {
		if (d->fd >= 0)
			close(d->fd);
		free(d);
		return 1;
	}
	void *(*fn)(int);
	memcpy(&fn, &symbol, sizeof(fn));
	d->host = fn(d->fd);
	if (!d->host) {
		pthread_mutex_destroy(&d->lock);
		close(d->fd);
		free(d);
		return 1;
	}
	d->vm_id = f->vm->id;
	pthread_mutex_lock(&displays_lock);
	d->token = UINT64_C(0x5641000000000000) | next_token++;
	d->next = displays;
	displays = d;
	f->ctx->x[0] = d->token;
	pthread_mutex_unlock(&displays_lock);
	return 1;
}

static c64_va_display **find_display(c64_native_frame *f) {
	c64_va_display **link = &displays;
	while (*link && ((*link)->vm_id != f->vm->id || (*link)->token != f->ctx->x[0]))
		link = &(*link)->next;
	return link;
}

/* Hold a reference across calls. Never hold the table lock across a driver
	call or a guest mapping, which may need to upgrade the execution gate. */
static c64_va_display *acquire_display(c64_native_frame *f) {
	pthread_mutex_lock(&displays_lock);
	c64_va_display *d = *find_display(f);
	if (d)
		++d->users;
	pthread_mutex_unlock(&displays_lock);
	return d;
}

static uint64_t finish(c64_native_frame *f, c64_va_display *d, uint64_t value) {
	if (d) {
		pthread_mutex_lock(&displays_lock);
		--d->users;
		pthread_mutex_unlock(&displays_lock);
	}
	f->ctx->x[0] = value;
	return 1;
}

static int release_display(c64_vm *vm, c64_va_display *d, int (*terminate)(void *)) {
	c64_va_cleanup_buffers(vm, d);
	if (d->errors) {
		(void)c64_thunk_vm_unmap_host(vm, d->error_va, d->error_bytes);
		free(d->errors);
	}
	int rc = terminate(d->host);
	close(d->fd);
	pthread_mutex_destroy(&d->lock);
	free(d);
	return rc;
}

static uint64_t terminate_display(c64_native_frame *f, void *symbol) {
	int (*fn)(void *);
	memcpy(&fn, &symbol, sizeof(fn));
	pthread_mutex_lock(&displays_lock);
	c64_va_display **link = find_display(f);
	c64_va_display *d = *link;
	int rc = d ? VA_BUSY : VA_BAD_DISPLAY;
	if (d && !d->users)
		*link = d->next;
	else
		d = nullptr;
	pthread_mutex_unlock(&displays_lock);
	if (d)
		rc = release_display(f->vm, d, fn);
	return finish(f, nullptr, (unsigned)rc);
}

void c64_vaapi_vm_cleanup(c64_vm *vm) {
	pthread_mutex_lock(&displays_lock);
	c64_va_display **link = &displays;
	while (*link) {
		c64_va_display *d = *link;
		if (d->vm_id != vm->id) {
			link = &d->next;
			continue;
		}
		*link = d->next;
		pthread_mutex_unlock(&displays_lock);
		(void)release_display(vm, d, c64_va_api.terminate);
		pthread_mutex_lock(&displays_lock);
		link = &displays;
	}
	pthread_mutex_unlock(&displays_lock);
}

static uint64_t return_null(c64_native_frame *f, void *symbol) {
	/* Guest Xlib Display objects and callbacks have no host representation. */
	(void)symbol;
	return finish(f, nullptr, 0);
}

static uint64_t error_string(c64_native_frame *f, void *symbol) {
	const char *(*fn)(int);
	memcpy(&fn, &symbol, sizeof(fn));
	return finish(f, nullptr, c64_thunk_mirror_cstr(f->vm, fn((int)f->ctx->x[0])));
}

static uint64_t vendor_string(c64_native_frame *f, void *symbol) {
	const char *(*fn)(void *);
	memcpy(&fn, &symbol, sizeof(fn));
	c64_va_display *d = acquire_display(f);
	return finish(f, d, d ? c64_thunk_mirror_cstr(f->vm, fn(d->host)) : 0);
}

static uint64_t display_info(c64_native_frame *f, void *symbol) {
	int (*fn)(void *);
	memcpy(&fn, &symbol, sizeof(fn));
	c64_va_display *d = acquire_display(f);
	return finish(f, d, (unsigned)fn(d ? d->host : nullptr));
}

static int initialize(c64_native_frame *f, c64_va_display *d, void *symbol) {
	int (*fn)(void *, int *, int *);
	memcpy(&fn, &symbol, sizeof(fn));
	uint64_t *x = f->ctx->x;
	int major = 0, minor = 0;
	if (!c64_va_output(f, x[1], sizeof(major)) || !c64_va_output(f, x[2], sizeof(minor)))
		return VA_BAD_ARGUMENT;
	int rc = fn(d->host, &major, &minor);
	if (!rc && (!c64_va_write(f, x[1], &major, sizeof(major)) ||
				!c64_va_write(f, x[2], &minor, sizeof(minor))))
		return VA_BAD_ARGUMENT;
	return rc;
}

static int id_call(c64_native_frame *f, c64_va_display *d, void *symbol) {
	int (*fn)(void *, uint32_t);
	memcpy(&fn, &symbol, sizeof(fn));
	return fn(d->host, (uint32_t)f->ctx->x[1]);
}

static int begin_picture(c64_native_frame *f, c64_va_display *d, void *symbol) {
	int (*fn)(void *, uint32_t, uint32_t);
	memcpy(&fn, &symbol, sizeof(fn));
	return fn(d->host, (uint32_t)f->ctx->x[1], (uint32_t)f->ctx->x[2]);
}

static int surface_status(c64_native_frame *f, c64_va_display *d, void *symbol) {
	int (*fn)(void *, uint32_t, unsigned *);
	memcpy(&fn, &symbol, sizeof(fn));
	unsigned status = 0;
	if (!c64_va_output(f, f->ctx->x[2], sizeof(status)))
		return VA_BAD_ARGUMENT;
	int rc = fn(d->host, (uint32_t)f->ctx->x[1], &status);
	if (!rc && !c64_va_write(f, f->ctx->x[2], &status, sizeof(status)))
		return VA_BAD_ARGUMENT;
	return rc;
}

/* These queries take no input capacity. Allocate the driver's advertised
	maximum, then copy only the elements it actually returned. */
enum query_kind { PROFILES, ENTRIES, ATTRIBUTES, FORMATS };
static int query(c64_native_frame *f, c64_va_display *d, void *symbol, enum query_kind kind) {
	uint64_t *x = f->ctx->x;
	int (*limits[])(void *) = {c64_va_api.profiles, c64_va_api.entries, c64_va_api.attributes,
								c64_va_api.formats};
	int cap = limits[kind] ? limits[kind](d->host) : 0;
	if (cap <= 0 || cap > VA_MAX_ITEMS)
		return VA_FAILED;
	unsigned index = kind == ENTRIES ? 2u : kind == ATTRIBUTES ? 4u : 1u;
	size_t size = kind == FORMATS ? sizeof(c64_va_image_format)
				: kind == ATTRIBUTES ? sizeof(config_attr) : sizeof(int);
	int n = 0, profile = 0;
	unsigned entry = 0;
	if (!x[index] || !c64_va_output(f, x[index + 1], sizeof(n)) ||
		(kind == ATTRIBUTES && (!c64_va_output(f, x[2], sizeof(profile)) ||
								!c64_va_output(f, x[3], sizeof(entry)))))
		return VA_BAD_ARGUMENT;
	void *out = calloc((size_t)cap, size);
	if (!out)
		return VA_NO_MEMORY;
	int rc;
	if (kind == ATTRIBUTES) {
		int (*fn)(void *, uint32_t, int *, unsigned *, config_attr *, int *);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, (uint32_t)x[1], &profile, &entry, out, &n);
	} else if (kind == ENTRIES) {
		int (*fn)(void *, int, unsigned *, int *);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, (int)x[1], out, &n);
	} else if (kind == FORMATS) {
		int (*fn)(void *, c64_va_image_format *, int *);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, out, &n);
	} else {
		int (*fn)(void *, int *, int *);
		memcpy(&fn, &symbol, sizeof(fn));
		rc = fn(d->host, out, &n);
	}
	if (!rc && (n < 0 || n > cap || !c64_va_write(f, x[index], out, (size_t)n * size) ||
				!c64_va_write(f, x[index + 1], &n, sizeof(n))))
		rc = VA_BAD_ARGUMENT;
	if (!rc && kind == ATTRIBUTES && (!c64_va_write(f, x[2], &profile, sizeof(profile)) ||
										!c64_va_write(f, x[3], &entry, sizeof(entry))))
		rc = VA_BAD_ARGUMENT;
	free(out);
	return rc;
}

static int config(c64_native_frame *f, c64_va_display *d, void *symbol, bool create) {
	uint64_t *x = f->ctx->x;
	unsigned n = (unsigned)x[4];
	uint32_t id = 0;
	if (n > VA_MAX_ITEMS || (create && !c64_va_output(f, x[5], sizeof(id))))
		return VA_BAD_ARGUMENT;
	size_t bytes = n * sizeof(config_attr);
	config_attr *attrs = n ? malloc(bytes) : nullptr;
	if (n && !attrs)
		return VA_NO_MEMORY;
	int rc = VA_BAD_ARGUMENT;
	if (c64_va_read(f, x[3], attrs, bytes)) {
		if (create) {
			int (*fn)(void *, int, unsigned, config_attr *, int, uint32_t *);
			memcpy(&fn, &symbol, sizeof(fn));
			rc = fn(d->host, (int)x[1], (unsigned)x[2], attrs, (int)n, &id);
			if (!rc && !c64_va_write(f, x[5], &id, sizeof(id)))
				rc = VA_BAD_ARGUMENT;
		} else {
			int (*fn)(void *, int, unsigned, config_attr *, int);
			memcpy(&fn, &symbol, sizeof(fn));
			rc = fn(d->host, (int)x[1], (unsigned)x[2], attrs, (int)n);
			if (!rc && !c64_va_write(f, x[3], attrs, bytes))
				rc = VA_BAD_ARGUMENT;
		}
	}
	free(attrs);
	return rc;
}

enum id_kind { CONTEXT, DESTROY, RENDER };
static int id_list(c64_native_frame *f, c64_va_display *d, void *symbol, enum id_kind kind) {
	uint64_t *x = f->ctx->x;
	unsigned index = kind == CONTEXT ? 5u : kind == DESTROY ? 1u : 2u;
	unsigned n = (unsigned)x[index + 1];
	uint32_t id = 0;
	if (n > VA_MAX_ITEMS || (kind == CONTEXT && !c64_va_output(f, x[7], sizeof(id))))
		return VA_BAD_ARGUMENT;
	uint32_t *ids = n ? malloc(n * sizeof(*ids)) : nullptr;
	if (n && !ids)
		return VA_NO_MEMORY;
	int rc = VA_BAD_ARGUMENT;
	if (c64_va_read(f, x[index], ids, n * sizeof(*ids))) {
		if (kind == CONTEXT) {
			int (*fn)(void *, uint32_t, int, int, int, uint32_t *, int, uint32_t *);
			memcpy(&fn, &symbol, sizeof(fn));
			rc = fn(d->host, (uint32_t)x[1], (int)x[2], (int)x[3], (int)x[4], ids, (int)n, &id);
			if (!rc && !c64_va_write(f, x[7], &id, sizeof(id)))
				rc = VA_BAD_ARGUMENT;
		} else if (kind == DESTROY) {
			int (*fn)(void *, uint32_t *, int);
			memcpy(&fn, &symbol, sizeof(fn));
			rc = fn(d->host, ids, (int)n);
		} else {
			int (*fn)(void *, uint32_t, uint32_t *, int);
			memcpy(&fn, &symbol, sizeof(fn));
			rc = fn(d->host, (uint32_t)x[1], ids, (int)n);
		}
	}
	free(ids);
	return rc;
}

/* Every status-returning entry checks the VM-scoped token first. */
#define METHOD(name, method) \
	static uint64_t name(c64_native_frame *f, void *symbol) { \
		c64_va_display *d = acquire_display(f); \
		int rc = d ? method(f, d, symbol) : VA_BAD_DISPLAY; \
		return finish(f, d, (unsigned)rc); \
	}
#define METHOD_ARG(name, method, arg) \
	static uint64_t name(c64_native_frame *f, void *symbol) { \
		c64_va_display *d = acquire_display(f); \
		int rc = d ? method(f, d, symbol, (arg)) : VA_BAD_DISPLAY; \
		return finish(f, d, (unsigned)rc); \
	}
METHOD(init, initialize)
METHOD(one_id, id_call)
METHOD(begin, begin_picture)
METHOD(status, surface_status)
METHOD_ARG(profiles, query, PROFILES)
METHOD_ARG(entries, query, ENTRIES)
METHOD_ARG(attributes, query, ATTRIBUTES)
METHOD_ARG(formats, query, FORMATS)
METHOD_ARG(create_config, config, true)
METHOD_ARG(get_config, config, false)
METHOD_ARG(create_context, id_list, CONTEXT)
METHOD_ARG(destroy_surfaces, id_list, DESTROY)
METHOD_ARG(render, id_list, RENDER)
METHOD(create_surfaces, c64_va_create_surfaces)
METHOD(surface_attributes, c64_va_query_surface_attributes)
METHOD(surface_error, c64_va_surface_error)
METHOD(export_surface, c64_va_export_surface)
METHOD(create_buffer, c64_va_create_buffer)
METHOD(set_elements, c64_va_set_elements)
METHOD(map_buffer, c64_va_map)
METHOD(unmap_buffer, c64_va_unmap)
METHOD(destroy_buffer, c64_va_destroy_buffer)
METHOD(buffer_info, c64_va_buffer_info)
METHOD(create_image, c64_va_create_image)
METHOD(derive_image, c64_va_derive_image)
METHOD(destroy_image, c64_va_destroy_image)
METHOD(get_image, c64_va_get_image)
METHOD(put_image, c64_va_put_image)
#undef METHOD_ARG
#undef METHOD

const c64_host_lib_desc *c64_vaapi_lib_descs(size_t *count) {
#define SYM(name, handler) {name, nullptr, handler, false}
	static const c64_host_sym_desc drm[] = {SYM("vaGetDisplayDRM", display_drm)};
	static const c64_host_sym_desc x11[] = {SYM("vaGetDisplay", return_null)};
	static const c64_host_sym_desc va[] = {
		SYM("vaInitialize", init),
		SYM("vaTerminate", terminate_display),
		SYM("vaErrorStr", error_string),
		SYM("vaQueryVendorString", vendor_string),
		SYM("vaDisplayIsValid", display_info),
		SYM("vaSetInfoCallback", return_null),
		SYM("vaSetErrorCallback", return_null),
		SYM("vaMaxNumProfiles", display_info),
		SYM("vaMaxNumEntrypoints", display_info),
		SYM("vaMaxNumConfigAttributes", display_info),
		SYM("vaMaxNumImageFormats", display_info),
		SYM("vaMaxNumSubpictureFormats", display_info),
		SYM("vaMaxNumDisplayAttributes", display_info),
		SYM("vaQueryConfigProfiles", profiles),
		SYM("vaQueryConfigEntrypoints", entries),
		SYM("vaGetConfigAttributes", get_config),
		SYM("vaCreateConfig", create_config),
		SYM("vaDestroyConfig", one_id),
		SYM("vaQueryConfigAttributes", attributes),
		SYM("vaCreateSurfaces", create_surfaces),
		SYM("vaDestroySurfaces", destroy_surfaces),
		SYM("vaSyncSurface", one_id),
		SYM("vaQuerySurfaceStatus", status),
		SYM("vaQuerySurfaceError", surface_error),
		SYM("vaQuerySurfaceAttributes", surface_attributes),
		SYM("vaCreateContext", create_context),
		SYM("vaDestroyContext", one_id),
		SYM("vaCreateBuffer", create_buffer),
		SYM("vaBufferSetNumElements", set_elements),
		SYM("vaMapBuffer", map_buffer),
		SYM("vaUnmapBuffer", unmap_buffer),
		SYM("vaDestroyBuffer", destroy_buffer),
		SYM("vaBufferInfo", buffer_info),
		SYM("vaBeginPicture", begin),
		SYM("vaRenderPicture", render),
		SYM("vaEndPicture", one_id),
		SYM("vaQueryImageFormats", formats),
		SYM("vaCreateImage", create_image),
		SYM("vaDeriveImage", derive_image),
		SYM("vaDestroyImage", destroy_image),
		SYM("vaGetImage", get_image),
		SYM("vaPutImage", put_image),
		SYM("vaExportSurfaceHandle", export_surface),
	};
#undef SYM
	static const c64_host_lib_desc libs[] = {
		{"libva.so", va_names, va, sizeof(va) / sizeof(*va)},
		{"libva-drm.so", drm_names, drm, 1},
		{"libva-x11.so", x11_names, x11, 1},
	};
	*count = sizeof(libs) / sizeof(*libs);
	return libs;
}
