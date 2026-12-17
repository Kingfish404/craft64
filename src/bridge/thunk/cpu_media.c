#include "bridge/thunk/thunk_media.h"
#include <pthread.h>
#include <stdlib.h>

/* The unversioned symlink may resolve to an older ABI, even when the
	versioned guest SONAME is modern. Reject it before registering any PC. */
bool c64_media_abi_matches(const c64_host_lib_desc *lib, void *handle) {
	if (lib == &c64_dav1d_lib) {
		void *version = c64_dlsym(handle, "dav1d_version_api");
		MEDIA_FN(api, version, unsigned, void);
		return api && (api() >> 16) == 7;
	}
	if (lib == &c64_flac_lib) {
		const char *const *version = c64_dlsym(handle, "FLAC__VERSION_STRING");
		return version && *version &&
				(!strncmp(*version, "1.4.", 4) || !strncmp(*version, "1.5.", 4));
	}
	return true;
}

static bool major_is(const char *suffix, const char *major) {
	size_t n = strlen(major);
	return !strncmp(suffix, major, n) && (!suffix[n] || suffix[n] == '.');
}

const c64_host_lib_desc *c64_media_lib(const char *soname, bool *leaf) {
	static const c64_host_lib_desc *const libs[] = {
		&c64_sws_lib, &c64_swr_lib, &c64_opus_lib, &c64_lame_lib,
		&c64_flac8_lib, &c64_flac_lib, &c64_dav1d6_lib, &c64_dav1d_lib
	};
	for (size_t i = 0; i < sizeof(libs) / sizeof(*libs); ++i) {
		const c64_host_lib_desc *lib = libs[i];
		size_t n = strlen(lib->soname_prefix);
		if (strncmp(soname, lib->soname_prefix, n) || (soname[n] && soname[n] != '.'))
			continue;
		if (lib == &c64_dav1d_lib && soname[n] && !major_is(soname + n, ".7"))
			return nullptr;
		if (lib == &c64_flac_lib && soname[n] &&
			!major_is(soname + n, ".12") && !major_is(soname + n, ".14"))
			return nullptr;
		/* Scaling mirrors coefficient tables. FLAC calls back into the
			guest. dav1d publishes and retires external mappings. */
		if (leaf)
			*leaf = lib == &c64_swr_lib || lib == &c64_opus_lib || lib == &c64_lame_lib;
		return lib;
	}
	return nullptr;
}

static pthread_mutex_t media_lock = PTHREAD_MUTEX_INITIALIZER;
static media_object *objects;
static uint64_t next_key = UINT64_C(0x6400000000000000);

static media_object **find_locked(c64_vm *vm, media_kind kind, uint64_t key) {
	media_object **link = &objects;
	while (*link) {
		media_object *o = *link;
		if (o->vm_id == vm->id && o->kind == kind && (!key || o->key == key))
			break;
		link = &o->next;
	}
	return link;
}

void *c64_media_create(c64_vm *vm, media_kind kind, size_t size, uint64_t key,
						void (*destroy)(media_object *)) {
	media_object *o = calloc(1, size);
	if (!o)
		return nullptr;
	pthread_mutex_lock(&media_lock);
	if (key && *find_locked(vm, kind, key)) {
		pthread_mutex_unlock(&media_lock);
		free(o);
		return nullptr;
	}
	*o = (media_object){.next = objects, .vm = vm, .vm_id = vm->id, .key = key ? key : ++next_key,
						.kind = kind, .busy = true, .destroy = destroy};
	objects = o;
	pthread_mutex_unlock(&media_lock);
	return o;
}

void *c64_media_take(c64_vm *vm, media_kind kind, uint64_t key) {
	if (!key)
		return nullptr;
	pthread_mutex_lock(&media_lock);
	media_object *o = *find_locked(vm, kind, key);
	if (o && !o->busy)
		o->busy = true;
	else
		o = nullptr;
	pthread_mutex_unlock(&media_lock);
	return o;
}

void c64_media_put(void *object) {
	media_object *o = object;
	if (o) {
		pthread_mutex_lock(&media_lock);
		o->busy = false;
		pthread_mutex_unlock(&media_lock);
	}
}

void c64_media_delete(void *object) {
	media_object *o = object;
	pthread_mutex_lock(&media_lock);
	*find_locked(o->vm, o->kind, o->key) = o->next;
	pthread_mutex_unlock(&media_lock);
	o->destroy(o);
	free(o);
}

void c64_media_clear(c64_vm *vm, media_kind kind) {
	for (;;) {
		pthread_mutex_lock(&media_lock);
		media_object **link = find_locked(vm, kind, 0);
		media_object *o = *link;
		if (o)
			*link = o->next;
		pthread_mutex_unlock(&media_lock);
		if (!o)
			break;
		o->destroy(o);
		free(o);
	}
}

bool c64_media_map(c64_vm *vm, media_buffer *buf, size_t size, bool writable) {
	uint64_t ap = c64_vm_aperture(vm);
	if (!size || vm->limit <= ap || size > vm->limit - ap ||
		size > SIZE_MAX - (C64_PAGE_SIZE - 1))
		return false;
	size = (size + C64_PAGE_SIZE - 1) & ~(size_t)(C64_PAGE_SIZE - 1);
	uint8_t *mem = aligned_alloc(C64_PAGE_SIZE, size);
	if (!mem)
		return false;
	memset(mem, 0, size);
	unsigned perm = C64_PERM_READ | (writable ? C64_PERM_WRITE : 0u);
	media_buffer fresh = {.base = mem};
	if (c64_thunk_vm_map_host(vm, mem, size, perm, &fresh.va, &fresh.size) != C64_OK) {
		free(mem);
		return false;
	}
	c64_media_unmap(vm, buf);
	*buf = fresh;
	return true;
}

void c64_media_unmap(c64_vm *vm, media_buffer *buf) {
	if (buf->base) {
		if (c64_thunk_vm_unmap_host(vm, buf->va, buf->size) == C64_OK)
			free(buf->base);
		*buf = (media_buffer){0};
	}
}
