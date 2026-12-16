#ifndef C64_THUNK_MEDIA_H
#define C64_THUNK_MEDIA_H

#include "bridge/thunk/host_thunk.h"
#include "runtime/state/session.h"
#include <string.h>

#define MEDIA_SYM(name, thunk) {name, nullptr, thunk, false}
#define MEDIA_SIG(name, sig) {name, sig, nullptr, false}
#define MEDIA_LIB(prefix, names, syms) {prefix, names, syms, sizeof(syms) / sizeof(*syms)}
#define MEDIA_FN(name, sym, type, ...) \
	type (*name)(__VA_ARGS__); \
	memcpy(&name, &(sym), sizeof(name))

extern const c64_host_lib_desc c64_sws_lib, c64_swr_lib, c64_opus_lib, c64_lame_lib;
extern const c64_host_lib_desc c64_flac_lib, c64_flac8_lib, c64_dav1d_lib, c64_dav1d6_lib;
const c64_host_lib_desc *c64_media_lib(const char *soname, bool *leaf);
bool c64_media_abi_matches(const c64_host_lib_desc *lib, void *handle);
void *c64_media_symbol(const c64_host_lib_desc *lib, const char *name);
bool c64_media_open_file(uint64_t path, bool write, int *fd);

typedef enum {
	MEDIA_SWS, MEDIA_COEFF, MEDIA_SWR, MEDIA_OPUS_ENC, MEDIA_OPUS_DEC, MEDIA_LAME,
	MEDIA_FLAC_ENC, MEDIA_FLAC_DEC, MEDIA_DAV, MEDIA_DATA, MEDIA_PICTURE
} media_kind;

/* Embedded as the first field of each provider's shadow state. An acquired
	object is exclusive, but no table lock spans host calls or guest callbacks. */
typedef struct media_object {
	struct media_object *next;
	c64_vm *vm;
	uint64_t vm_id, key;
	media_kind kind;
	bool busy;
	void *host;
	void (*destroy)(struct media_object *);
} media_object;

void *c64_media_create(c64_vm *vm, media_kind kind, size_t size, uint64_t key,
						void (*destroy)(media_object *));
void *c64_media_take(c64_vm *vm, media_kind kind, uint64_t key);
void c64_media_put(void *object);
void c64_media_delete(void *object);
void c64_media_clear(c64_vm *vm, media_kind kind);
void c64_sws_cleanup(c64_vm *vm);
void c64_swr_cleanup(c64_vm *vm);
void c64_opus_cleanup(c64_vm *vm);
void c64_lame_cleanup(c64_vm *vm);
void c64_flac_cleanup(c64_vm *vm);
void c64_dav1d_cleanup(c64_vm *vm);

/* Only dedicated, zero-padded pages may be exposed to guest code. */
typedef struct {
	uint8_t *base;
	uint64_t va;
	size_t size;
} media_buffer;
bool c64_media_map(c64_vm *vm, media_buffer *buf, size_t size, bool writable);
void c64_media_unmap(c64_vm *vm, media_buffer *buf);

static inline bool media_read(c64_native_frame *f, uint64_t addr, void *dest, size_t size) {
	const void *p = c64_thunk_g2h(f, addr, size, false);
	if (p)
		memcpy(dest, p, size);
	return p != nullptr;
}

static inline uint64_t media_result(c64_native_frame *f, int64_t rc) {
	f->ctx->x[0] = (uint64_t)rc;
	if (f->reservation)
		c64_reservation_clear(f->reservation);
	return 1;
}

static inline uint64_t media_done(c64_native_frame *f, void *obj, int64_t rc) {
	c64_media_put(obj);
	return media_result(f, rc);
}

static inline uint64_t media_miss(void *obj) {
	c64_media_put(obj);
	return 0;
}

#endif
