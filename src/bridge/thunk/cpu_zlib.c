#include "bridge/thunk/thunk_cpu_internal.h"
#include "runtime/state/session.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* LP64 AArch64 / RV64 ABI-identical z_stream layout (112 bytes). */
typedef struct {
	uint64_t next_in;
	uint32_t avail_in;
	uint32_t pad0;
	uint64_t total_in;
	uint64_t next_out;
	uint32_t avail_out;
	uint32_t pad1;
	uint64_t total_out;
	uint64_t msg;
	uint64_t state;
	uint64_t zalloc;
	uint64_t zfree;
	uint64_t opaque;
	int32_t data_type;
	uint32_t pad2;
	uint64_t adler;
	uint64_t reserved;
} c64_guest_z_stream;

typedef struct {
	const unsigned char *next_in;
	unsigned int avail_in;
	unsigned long total_in;
	unsigned char *next_out;
	unsigned int avail_out;
	unsigned long total_out;
	const char *msg;
	void *state;
	void *zalloc;
	void *zfree;
	void *opaque;
	int data_type;
	unsigned long adler;
	unsigned long reserved;
} c64_host_z_stream;

static_assert(sizeof(c64_guest_z_stream) == 112);
static_assert(sizeof(c64_host_z_stream) == 112);

enum { Z_SHADOW_CAP = 256, Z_BOUNCE_BYTES = 65536 };

typedef struct {
	uint64_t vm_id;
	uint64_t guest_va;
	c64_host_z_stream host;
	bool in_use;
	bool is_deflate;
} z_shadow_entry;

static pthread_mutex_t z_lock = PTHREAD_MUTEX_INITIALIZER;
static z_shadow_entry z_table[Z_SHADOW_CAP];
static int (*z_deflate_end_fn)(c64_host_z_stream *);
static int (*z_inflate_end_fn)(c64_host_z_stream *);

static void z_cache_end_fns(void) {
	if (z_deflate_end_fn && z_inflate_end_fn)
		return;
	void *h = c64_dlopen("libz.so.1");
	if (!h)
		h = c64_dlopen("libz.so");
	if (!h)
		return;
	if (!z_deflate_end_fn) {
		void *s = c64_dlsym(h, "deflateEnd");
		if (s)
			memcpy(&z_deflate_end_fn, &s, sizeof(z_deflate_end_fn));
	}
	if (!z_inflate_end_fn) {
		void *s = c64_dlsym(h, "inflateEnd");
		if (s)
			memcpy(&z_inflate_end_fn, &s, sizeof(z_inflate_end_fn));
	}
}

static z_shadow_entry *z_find_locked(uint64_t vm_id, uint64_t guest_va, bool is_deflate) {
	for (unsigned i = 0; i < Z_SHADOW_CAP; ++i) {
		if (z_table[i].in_use && z_table[i].vm_id == vm_id &&
			z_table[i].guest_va == guest_va && z_table[i].is_deflate == is_deflate)
			return &z_table[i];
	}
	return nullptr;
}

static z_shadow_entry *z_alloc_locked(uint64_t vm_id, uint64_t guest_va, bool is_deflate) {
	z_shadow_entry *free_slot = nullptr;
	for (unsigned i = 0; i < Z_SHADOW_CAP; ++i) {
		if (z_table[i].in_use && z_table[i].vm_id == vm_id && z_table[i].guest_va == guest_va) {
			if (z_table[i].is_deflate && z_deflate_end_fn)
				z_deflate_end_fn(&z_table[i].host);
			else if (!z_table[i].is_deflate && z_inflate_end_fn)
				z_inflate_end_fn(&z_table[i].host);
			z_table[i] = (z_shadow_entry){0};
			free_slot = &z_table[i];
			break;
		}
		if (!z_table[i].in_use && !free_slot)
			free_slot = &z_table[i];
	}
	if (!free_slot)
		return nullptr;
	*free_slot = (z_shadow_entry){.vm_id = vm_id, .guest_va = guest_va, .in_use = true,
								.is_deflate = is_deflate};
	return free_slot;
}

static void z_sync_to_guest(c64_vm *vm, c64_guest_z_stream *gz, const c64_host_z_stream *hz,
							uint64_t next_in_g, uint64_t next_out_g) {
	gz->next_in = next_in_g;
	gz->avail_in = hz->avail_in;
	gz->total_in = hz->total_in;
	gz->next_out = next_out_g;
	gz->avail_out = hz->avail_out;
	gz->total_out = hz->total_out;
	gz->msg = hz->msg ? c64_thunk_mirror_cstr(vm, hz->msg) : 0;
	gz->state = 0;
	gz->data_type = hz->data_type;
	gz->adler = hz->adler;
}

static bool z_read_guest(c64_native_frame *f, uint64_t strm_g, c64_guest_z_stream *out) {
	void *p = c64_thunk_g2h(f, strm_g, sizeof(*out), true);
	if (p) {
		memcpy(out, p, sizeof(*out));
		return true;
	}
	return c64_vm_read(f->vm, strm_g, out, sizeof(*out), nullptr) == C64_OK;
}

static bool z_write_guest(c64_native_frame *f, uint64_t strm_g, const c64_guest_z_stream *in) {
	void *p = c64_thunk_g2h(f, strm_g, sizeof(*in), true);
	if (p) {
		memcpy(p, in, sizeof(*in));
		return true;
	}
	return c64_vm_write(f->vm, strm_g, in, sizeof(*in), nullptr) == C64_OK;
}

static uint64_t z_init_common(c64_native_frame *f, void *host_sym, bool is_deflate, bool is_v2) {
	uint64_t strm_g = f->ctx->x[0];
	int stream_size = (int)(is_deflate ? (is_v2 ? f->ctx->x[7] : f->ctx->x[3])
										: (is_v2 ? f->ctx->x[3] : f->ctx->x[2]));
	if (!strm_g || stream_size != (int)sizeof(c64_guest_z_stream))
		return 0;
	uint64_t ver_g = is_deflate ? (is_v2 ? f->ctx->x[6] : f->ctx->x[2])
								: (is_v2 ? f->ctx->x[2] : f->ctx->x[1]);
	const char *ver = ver_g ? c64_thunk_g2h(f, ver_g, 1, false) : nullptr;
	if (!ver)
		return 0;
	c64_guest_z_stream gz = {0};
	if (!z_read_guest(f, strm_g, &gz))
		return 0;
	/* Custom guest allocators must run in guest zlib so callbacks execute natively. */
	if (gz.zalloc || gz.zfree)
		return 0;

	pthread_mutex_lock(&z_lock);
	z_cache_end_fns();
	z_shadow_entry *ent = z_alloc_locked(f->vm->id, strm_g, is_deflate);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	ent->host = (c64_host_z_stream){0};
	int rc;
	if (is_deflate && !is_v2) {
		int (*fn)(c64_host_z_stream *, int, const char *, int);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn(&ent->host, (int)f->ctx->x[1], ver, stream_size);
	} else if (is_deflate) {
		int (*fn)(c64_host_z_stream *, int, int, int, int, int, const char *, int);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn(&ent->host, (int)f->ctx->x[1], (int)f->ctx->x[2], (int)f->ctx->x[3],
				(int)f->ctx->x[4], (int)f->ctx->x[5], ver, stream_size);
	} else if (!is_v2) {
		int (*fn)(c64_host_z_stream *, const char *, int);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn(&ent->host, ver, stream_size);
	} else {
		int (*fn)(c64_host_z_stream *, int, const char *, int);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn(&ent->host, (int)f->ctx->x[1], ver, stream_size);
	}
	if (rc != 0) {
		c64_host_z_stream hz = ent->host;
		ent->in_use = false;
		pthread_mutex_unlock(&z_lock);
		gz.msg = hz.msg ? c64_thunk_mirror_cstr(f->vm, hz.msg) : 0;
		gz.state = 0;
		(void)z_write_guest(f, strm_g, &gz);
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->ctx->x[0] = (uint64_t)(int64_t)rc;
		return 1;
	}
	c64_host_z_stream hz = ent->host;
	pthread_mutex_unlock(&z_lock);
	gz.total_in = hz.total_in;
	gz.total_out = hz.total_out;
	gz.msg = hz.msg ? c64_thunk_mirror_cstr(f->vm, hz.msg) : 0;
	gz.state = 0;
	gz.data_type = hz.data_type;
	gz.adler = hz.adler;
	(void)z_write_guest(f, strm_g, &gz);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = 0;
	return 1;
}

static uint64_t z_step_common(c64_native_frame *f, void *host_sym, bool is_deflate) {
	uint64_t strm_g = f->ctx->x[0];
	int flush = (int)f->ctx->x[1];
	c64_guest_z_stream gz = {0};
	if (!strm_g || !z_read_guest(f, strm_g, &gz))
		return 0;
	int (*fn)(c64_host_z_stream *, int);
	memcpy(&fn, &host_sym, sizeof(fn));

	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, is_deflate);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	uint32_t avail_in = gz.avail_in, avail_out = gz.avail_out;
	const void *in_h = avail_in ? c64_thunk_g2h(f, gz.next_in, avail_in, false) : nullptr;
	void *out_h = avail_out ? c64_thunk_g2h(f, gz.next_out, avail_out, true) : nullptr;
	uint8_t *in_bounce = nullptr, *out_bounce = nullptr;
	uint32_t in_chunk = avail_in, out_chunk = avail_out;
	int step_flush = flush;
	if (avail_in && !in_h) {
		in_chunk = avail_in > Z_BOUNCE_BYTES ? Z_BOUNCE_BYTES : avail_in;
		in_bounce = malloc(in_chunk);
		if (!in_bounce || c64_vm_read(f->vm, gz.next_in, in_bounce, in_chunk, nullptr) != C64_OK) {
			free(in_bounce);
			pthread_mutex_unlock(&z_lock);
			return 0;
		}
		in_h = in_bounce;
		if (in_chunk < avail_in)
			step_flush = 0; /* Z_NO_FLUSH while feeding partial bounce chunk */
	}
	if (avail_out && !out_h) {
		out_chunk = avail_out > Z_BOUNCE_BYTES ? Z_BOUNCE_BYTES : avail_out;
		out_bounce = malloc(out_chunk);
		if (!out_bounce) {
			free(in_bounce);
			pthread_mutex_unlock(&z_lock);
			return 0;
		}
		out_h = out_bounce;
	}
	ent->host.next_in = (const unsigned char *)in_h;
	ent->host.avail_in = in_chunk;
	ent->host.total_in = gz.total_in;
	ent->host.next_out = (unsigned char *)out_h;
	ent->host.avail_out = out_chunk;
	ent->host.total_out = gz.total_out;
	ent->host.msg = nullptr;
	int rc = fn(&ent->host, step_flush);
	uint32_t consumed = in_chunk - ent->host.avail_in;
	uint32_t produced = out_chunk - ent->host.avail_out;
	if (out_bounce && produced)
		(void)c64_vm_write(f->vm, gz.next_out, out_bounce, produced, nullptr);
	free(in_bounce);
	free(out_bounce);
	uint64_t new_in = gz.next_in + consumed;
	uint64_t new_out = gz.next_out + produced;
	ent->host.avail_in = avail_in - consumed;
	ent->host.avail_out = avail_out - produced;
	z_sync_to_guest(f->vm, &gz, &ent->host, new_in, new_out);
	pthread_mutex_unlock(&z_lock);
	(void)z_write_guest(f, strm_g, &gz);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t z_end_common(c64_native_frame *f, void *host_sym, bool is_deflate) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	if (is_deflate && !z_deflate_end_fn)
		z_deflate_end_fn = fn;
	else if (!is_deflate && !z_inflate_end_fn)
		z_inflate_end_fn = fn;
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, is_deflate);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	int rc = fn(&ent->host);
	ent->in_use = false;
	c64_guest_z_stream gz = {0};
	if (z_read_guest(f, strm_g, &gz)) {
		z_sync_to_guest(f->vm, &gz, &ent->host, gz.next_in, gz.next_out);
		(void)z_write_guest(f, strm_g, &gz);
	}
	pthread_mutex_unlock(&z_lock);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t z_simple_op(c64_native_frame *f, void *host_sym, bool is_deflate) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, is_deflate);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	int rc = fn(&ent->host);
	c64_guest_z_stream gz = {0};
	if (z_read_guest(f, strm_g, &gz)) {
		z_sync_to_guest(f->vm, &gz, &ent->host, gz.next_in, gz.next_out);
		(void)z_write_guest(f, strm_g, &gz);
	}
	pthread_mutex_unlock(&z_lock);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t z_set_dict_common(c64_native_frame *f, void *host_sym, bool is_deflate) {
	uint64_t strm_g = f->ctx->x[0];
	uint32_t len = (uint32_t)f->ctx->x[2];
	const void *dict = len ? c64_thunk_g2h(f, f->ctx->x[1], len, false) : nullptr;
	if (!strm_g || (len && !dict))
		return 0;
	int (*fn)(c64_host_z_stream *, const unsigned char *, unsigned);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, is_deflate);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	int rc = fn(&ent->host, (const unsigned char *)dict, len);
	c64_guest_z_stream gz = {0};
	if (z_read_guest(f, strm_g, &gz)) {
		gz.adler = ent->host.adler;
		(void)z_write_guest(f, strm_g, &gz);
	}
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t z_get_dict_common(c64_native_frame *f, void *host_sym, bool is_deflate) {
	uint64_t strm_g = f->ctx->x[0];
	uint64_t dict_g = f->ctx->x[1];
	uint64_t len_g = f->ctx->x[2];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *, unsigned char *, unsigned *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint8_t *tmp = dict_g ? malloc(32768u) : nullptr;
	if (dict_g && !tmp)
		return 0;
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, is_deflate);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		free(tmp);
		return 0;
	}
	unsigned dlen = 0;
	int rc = fn(&ent->host, tmp, &dlen);
	pthread_mutex_unlock(&z_lock);
	if (rc == 0) {
		if (dict_g && dlen) {
			void *dst = c64_thunk_g2h(f, dict_g, dlen, true);
			if (dst) {
				memcpy(dst, tmp, dlen);
			} else if (c64_vm_write(f->vm, dict_g, tmp, dlen, nullptr) != C64_OK) {
				free(tmp);
				return 0;
			}
		}
		if (len_g) {
			void *lp = c64_thunk_g2h(f, len_g, sizeof(dlen), true);
			if (lp) {
				memcpy(lp, &dlen, sizeof(dlen));
			} else if (c64_vm_write(f->vm, len_g, &dlen, sizeof(dlen), nullptr) != C64_OK) {
				free(tmp);
				return 0;
			}
		}
		if ((dict_g || len_g) && f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
	}
	free(tmp);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t z_prime_common(c64_native_frame *f, void *host_sym, bool is_deflate) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, is_deflate);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	int rc = fn(&ent->host, (int)f->ctx->x[1], (int)f->ctx->x[2]);
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t z_copy_common(c64_native_frame *f, void *host_sym, bool is_deflate) {
	uint64_t dst_g = f->ctx->x[0];
	uint64_t src_g = f->ctx->x[1];
	if (!dst_g || !src_g || dst_g == src_g)
		return 0;
	c64_guest_z_stream gz_src = {0};
	if (!z_read_guest(f, src_g, &gz_src))
		return 0;
	int (*fn)(c64_host_z_stream *, c64_host_z_stream *);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_cache_end_fns();
	z_shadow_entry *src_ent = z_find_locked(f->vm->id, src_g, is_deflate);
	if (!src_ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	z_shadow_entry *dst_ent = z_alloc_locked(f->vm->id, dst_g, is_deflate);
	if (!dst_ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	dst_ent->host = (c64_host_z_stream){0};
	int rc = fn(&dst_ent->host, &src_ent->host);
	if (rc != 0) {
		dst_ent->in_use = false;
		pthread_mutex_unlock(&z_lock);
		f->ctx->x[0] = (uint64_t)(int64_t)rc;
		return 1;
	}
	c64_host_z_stream hz = dst_ent->host;
	pthread_mutex_unlock(&z_lock);
	c64_guest_z_stream gz_dst = gz_src;
	z_sync_to_guest(f->vm, &gz_dst, &hz, gz_src.next_in, gz_src.next_out);
	(void)z_write_guest(f, dst_g, &gz_dst);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = 0;
	return 1;
}

uint64_t c64_thunk_deflate_init(c64_native_frame *f, void *host_sym) {
	return z_init_common(f, host_sym, true, false);
}
uint64_t c64_thunk_deflate_init2(c64_native_frame *f, void *host_sym) {
	return z_init_common(f, host_sym, true, true);
}
uint64_t c64_thunk_deflate(c64_native_frame *f, void *host_sym) {
	return z_step_common(f, host_sym, true);
}
uint64_t c64_thunk_deflate_end(c64_native_frame *f, void *host_sym) {
	return z_end_common(f, host_sym, true);
}
uint64_t c64_thunk_deflate_reset(c64_native_frame *f, void *host_sym) {
	return z_simple_op(f, host_sym, true);
}
uint64_t c64_thunk_deflate_reset_keep(c64_native_frame *f, void *host_sym) {
	return z_simple_op(f, host_sym, true);
}
uint64_t c64_thunk_deflate_bound(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	unsigned long slen = (unsigned long)f->ctx->x[1];
	unsigned long (*fn)(c64_host_z_stream *, unsigned long);
	memcpy(&fn, &host_sym, sizeof(fn));
	if (!strm_g) {
		f->ctx->x[0] = fn(nullptr, slen);
		return 1;
	}
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, true);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	unsigned long res = fn(&ent->host, slen);
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = res;
	return 1;
}
uint64_t c64_thunk_deflate_set_dict(c64_native_frame *f, void *host_sym) {
	return z_set_dict_common(f, host_sym, true);
}
uint64_t c64_thunk_deflate_get_dict(c64_native_frame *f, void *host_sym) {
	return z_get_dict_common(f, host_sym, true);
}
uint64_t c64_thunk_deflate_copy(c64_native_frame *f, void *host_sym) {
	return z_copy_common(f, host_sym, true);
}
uint64_t c64_thunk_deflate_tune(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *, int, int, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, true);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	int rc = fn(&ent->host, (int)f->ctx->x[1], (int)f->ctx->x[2],
				(int)f->ctx->x[3], (int)f->ctx->x[4]);
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}
uint64_t c64_thunk_deflate_params(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, true);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	c64_guest_z_stream gz = {0};
	if (!z_read_guest(f, strm_g, &gz)) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	void *out_h = gz.avail_out ? c64_thunk_g2h(f, gz.next_out, gz.avail_out, true) : nullptr;
	if (gz.avail_out && !out_h) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	ent->host.next_out = (unsigned char *)out_h;
	ent->host.avail_out = gz.avail_out;
	ent->host.total_out = gz.total_out;
	int rc = fn(&ent->host, (int)f->ctx->x[1], (int)f->ctx->x[2]);
	uint32_t produced = gz.avail_out - ent->host.avail_out;
	z_sync_to_guest(f->vm, &gz, &ent->host, gz.next_in, gz.next_out + produced);
	pthread_mutex_unlock(&z_lock);
	(void)z_write_guest(f, strm_g, &gz);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}
uint64_t c64_thunk_deflate_prime(c64_native_frame *f, void *host_sym) {
	return z_prime_common(f, host_sym, true);
}
uint64_t c64_thunk_deflate_pending(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	void *pend_p = f->ctx->x[1] ? c64_thunk_g2h(f, f->ctx->x[1], sizeof(unsigned), true) : nullptr;
	void *bits_p = f->ctx->x[2] ? c64_thunk_g2h(f, f->ctx->x[2], sizeof(int), true) : nullptr;
	if (!strm_g || (f->ctx->x[1] && !pend_p) || (f->ctx->x[2] && !bits_p))
		return 0;
	int (*fn)(c64_host_z_stream *, unsigned *, int *);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, true);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	unsigned pend = 0;
	int bits = 0;
	int rc = fn(&ent->host, pend_p ? &pend : nullptr, bits_p ? &bits : nullptr);
	pthread_mutex_unlock(&z_lock);
	if (pend_p)
		memcpy(pend_p, &pend, sizeof(pend));
	if (bits_p)
		memcpy(bits_p, &bits, sizeof(bits));
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

uint64_t c64_thunk_inflate_init(c64_native_frame *f, void *host_sym) {
	return z_init_common(f, host_sym, false, false);
}
uint64_t c64_thunk_inflate_init2(c64_native_frame *f, void *host_sym) {
	return z_init_common(f, host_sym, false, true);
}
uint64_t c64_thunk_inflate(c64_native_frame *f, void *host_sym) {
	return z_step_common(f, host_sym, false);
}
uint64_t c64_thunk_inflate_end(c64_native_frame *f, void *host_sym) {
	return z_end_common(f, host_sym, false);
}
uint64_t c64_thunk_inflate_reset(c64_native_frame *f, void *host_sym) {
	return z_simple_op(f, host_sym, false);
}
uint64_t c64_thunk_inflate_reset_keep(c64_native_frame *f, void *host_sym) {
	return z_simple_op(f, host_sym, false);
}
uint64_t c64_thunk_inflate_reset2(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, false);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	int rc = fn(&ent->host, (int)f->ctx->x[1]);
	c64_guest_z_stream gz = {0};
	if (z_read_guest(f, strm_g, &gz)) {
		z_sync_to_guest(f->vm, &gz, &ent->host, gz.next_in, gz.next_out);
		(void)z_write_guest(f, strm_g, &gz);
	}
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}
uint64_t c64_thunk_inflate_set_dict(c64_native_frame *f, void *host_sym) {
	return z_set_dict_common(f, host_sym, false);
}
uint64_t c64_thunk_inflate_get_dict(c64_native_frame *f, void *host_sym) {
	return z_get_dict_common(f, host_sym, false);
}
uint64_t c64_thunk_inflate_copy(c64_native_frame *f, void *host_sym) {
	return z_copy_common(f, host_sym, false);
}
uint64_t c64_thunk_inflate_prime(c64_native_frame *f, void *host_sym) {
	return z_prime_common(f, host_sym, false);
}
uint64_t c64_thunk_inflate_mark(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	long (*fn)(c64_host_z_stream *);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, false);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	long res = fn(&ent->host);
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = (uint64_t)res;
	return 1;
}
uint64_t c64_thunk_inflate_validate(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	int (*fn)(c64_host_z_stream *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, false);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	int rc = fn(&ent->host, (int)f->ctx->x[1]);
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}
uint64_t c64_thunk_inflate_codes_used(c64_native_frame *f, void *host_sym) {
	uint64_t strm_g = f->ctx->x[0];
	if (!strm_g)
		return 0;
	unsigned long (*fn)(c64_host_z_stream *);
	memcpy(&fn, &host_sym, sizeof(fn));
	pthread_mutex_lock(&z_lock);
	z_shadow_entry *ent = z_find_locked(f->vm->id, strm_g, false);
	if (!ent) {
		pthread_mutex_unlock(&z_lock);
		return 0;
	}
	unsigned long res = fn(&ent->host);
	pthread_mutex_unlock(&z_lock);
	f->ctx->x[0] = (uint64_t)res;
	return 1;
}
uint64_t c64_thunk_inflate_sync(c64_native_frame *f, void *host_sym) {
	return z_simple_op(f, host_sym, false);
}
uint64_t c64_thunk_inflate_sync_point(c64_native_frame *f, void *host_sym) {
	return z_simple_op(f, host_sym, false);
}

void c64_zlib_stream_cleanup(c64_vm *vm) {
	if (!vm)
		return;
	uint64_t vm_id = vm->id;
	pthread_mutex_lock(&z_lock);
	for (unsigned i = 0; i < Z_SHADOW_CAP; ++i) {
		if (!z_table[i].in_use || z_table[i].vm_id != vm_id)
			continue;
		if (z_table[i].is_deflate && z_deflate_end_fn)
			z_deflate_end_fn(&z_table[i].host);
		else if (!z_table[i].is_deflate && z_inflate_end_fn)
			z_inflate_end_fn(&z_table[i].host);
		z_table[i] = (z_shadow_entry){0};
	}
	pthread_mutex_unlock(&z_lock);
}
