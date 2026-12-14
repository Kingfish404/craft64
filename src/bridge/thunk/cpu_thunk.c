#include "bridge/thunk/host_thunk.h"
#include "bridge/thunk/thunk_cpu_internal.h"
#include "runtime/state/session.h"
#include <string.h>

/* --- Tier 3: Safe Stateless OpenSSL One-Shot Hash Wrapper --- */

static uint64_t thunk_openssl_hash(c64_native_frame *f, void *host_sym) {
	uint64_t data_g = f->ctx->x[0];
	size_t len = (size_t)f->ctx->x[1];
	uint64_t md_g = f->ctx->x[2];
	/* Fall back to guest libcrypto when md == NULL (avoids exposing host static buffer). */
	if (!md_g)
		return 0;
	const void *data = len ? c64_thunk_g2h(f, data_g, len, false) : nullptr;
	if (len && !data)
		return 0;
	void *md = c64_thunk_g2h(f, md_g, 64, true);
	if (!md)
		return 0;
	void *(*fn)(const void *, size_t, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *ret = fn(data, len, md);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = ret ? md_g : 0;
	return 1;
}

/* OpenSSL SHA_CTX (96B), SHA256_CTX (112B), SHA512_CTX (216B) are pure POD
	integer structs with identical layout across AArch64 and RV64 LP64. */
enum { C64_SHA1_CTX_BYTES = 96, C64_SHA256_CTX_BYTES = 112, C64_SHA512_CTX_BYTES = 216 };

static uint64_t thunk_sha_init(c64_native_frame *f, void *host_sym, size_t ctx_bytes) {
	void *ctx = c64_thunk_g2h(f, f->ctx->x[0], ctx_bytes, true);
	if (!ctx)
		return 0;
	int (*fn)(void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(ctx);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_sha_update(c64_native_frame *f, void *host_sym, size_t ctx_bytes) {
	void *ctx = c64_thunk_g2h(f, f->ctx->x[0], ctx_bytes, true);
	size_t len = (size_t)f->ctx->x[2];
	const void *data = len ? c64_thunk_g2h(f, f->ctx->x[1], len, false) : nullptr;
	if (!ctx || (len && !data))
		return 0;
	int (*fn)(void *, const void *, size_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(ctx, data, len);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_sha_final(c64_native_frame *f, void *host_sym, size_t ctx_bytes,
								size_t md_bytes) {
	void *md = c64_thunk_g2h(f, f->ctx->x[0], md_bytes, true);
	void *ctx = c64_thunk_g2h(f, f->ctx->x[1], ctx_bytes, true);
	if (!md || !ctx)
		return 0;
	int (*fn)(unsigned char *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((unsigned char *)md, ctx);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_sha1_init(c64_native_frame *f, void *s) {
	return thunk_sha_init(f, s, C64_SHA1_CTX_BYTES);
}
static uint64_t thunk_sha1_update(c64_native_frame *f, void *s) {
	return thunk_sha_update(f, s, C64_SHA1_CTX_BYTES);
}
static uint64_t thunk_sha1_final(c64_native_frame *f, void *s) {
	return thunk_sha_final(f, s, C64_SHA1_CTX_BYTES, 20);
}
static uint64_t thunk_sha256_init(c64_native_frame *f, void *s) {
	return thunk_sha_init(f, s, C64_SHA256_CTX_BYTES);
}
static uint64_t thunk_sha256_update(c64_native_frame *f, void *s) {
	return thunk_sha_update(f, s, C64_SHA256_CTX_BYTES);
}
static uint64_t thunk_sha256_final(c64_native_frame *f, void *s) {
	return thunk_sha_final(f, s, C64_SHA256_CTX_BYTES, 32);
}
static uint64_t thunk_sha512_init(c64_native_frame *f, void *s) {
	return thunk_sha_init(f, s, C64_SHA512_CTX_BYTES);
}
static uint64_t thunk_sha512_update(c64_native_frame *f, void *s) {
	return thunk_sha_update(f, s, C64_SHA512_CTX_BYTES);
}
static uint64_t thunk_sha512_final(c64_native_frame *f, void *s) {
	return thunk_sha_final(f, s, C64_SHA512_CTX_BYTES, 64);
}

/* OpenSSL AES_KEY layout (unsigned int rd_key[60]; int rounds;) is identical
	across AArch64 and RV64 LP64 (244 bytes). Both key schedule and cipher
	functions resolve from the same host libcrypto DSO. */
enum { C64_AES_KEY_BYTES = 244 };

static uint64_t thunk_aes_set_key(c64_native_frame *f, void *host_sym) {
	uint64_t user_key_g = f->ctx->x[0];
	int bits = (int)f->ctx->x[1];
	uint64_t key_g = f->ctx->x[2];
	if (bits != 128 && bits != 192 && bits != 256)
		return 0;
	const void *user_key = c64_thunk_g2h(f, user_key_g, (size_t)(bits / 8), false);
	void *key = c64_thunk_g2h(f, key_g, C64_AES_KEY_BYTES, true);
	if (!user_key || !key)
		return 0;
	int (*fn)(const void *, int, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(user_key, bits, key);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_aes_block(c64_native_frame *f, void *host_sym) {
	const void *in = c64_thunk_g2h(f, f->ctx->x[0], 16, false);
	void *out = c64_thunk_g2h(f, f->ctx->x[1], 16, true);
	const void *key = c64_thunk_g2h(f, f->ctx->x[2], C64_AES_KEY_BYTES, false);
	if (!in || !out || !key)
		return 0;
	void (*fn)(const void *, void *, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(in, out, key);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

static uint64_t thunk_aes_cbc(c64_native_frame *f, void *host_sym) {
	size_t len = (size_t)f->ctx->x[2];
	const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
	void *out = len ? c64_thunk_g2h(f, f->ctx->x[1], len, true) : nullptr;
	const void *key = c64_thunk_g2h(f, f->ctx->x[3], C64_AES_KEY_BYTES, false);
	void *ivec = c64_thunk_g2h(f, f->ctx->x[4], 16, true);
	if ((len && (!in || !out)) || !key || !ivec)
		return 0;
	void (*fn)(const void *, void *, size_t, const void *, void *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(in, out, len, key, ivec, (int)f->ctx->x[5]);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

static uint64_t thunk_rand_bytes(c64_native_frame *f, void *host_sym) {
	uint64_t buf_g = f->ctx->x[0];
	int num = (int)f->ctx->x[1];
	if (num < 0)
		return 0;
	void *buf = num ? c64_thunk_g2h(f, buf_g, (size_t)num, true) : nullptr;
	if (num && !buf)
		return 0;
	int (*fn)(unsigned char *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((unsigned char *)buf, num);
	if (num && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_lz4_4(c64_native_frame *f, void *host_sym) {
	int src_sz = (int)f->ctx->x[2], dst_cap = (int)f->ctx->x[3];
	if (src_sz < 0 || dst_cap < 0)
		return 0;
	const void *src = src_sz ? c64_thunk_g2h(f, f->ctx->x[0], (size_t)src_sz, false) : nullptr;
	void *dst = dst_cap ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)dst_cap, true) : nullptr;
	if ((src_sz && !src) || (dst_cap && !dst))
		return 0;
	int (*fn)(const char *, char *, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((const char *)src, (char *)dst, src_sz, dst_cap);
	if (dst_cap && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_lz4_5(c64_native_frame *f, void *host_sym) {
	int src_sz = (int)f->ctx->x[2], dst_cap = (int)f->ctx->x[3], arg4 = (int)f->ctx->x[4];
	if (src_sz < 0 || dst_cap < 0)
		return 0;
	const void *src = src_sz ? c64_thunk_g2h(f, f->ctx->x[0], (size_t)src_sz, false) : nullptr;
	void *dst = dst_cap ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)dst_cap, true) : nullptr;
	if ((src_sz && !src) || (dst_cap && !dst))
		return 0;
	int (*fn)(const char *, char *, int, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((const char *)src, (char *)dst, src_sz, dst_cap, arg4);
	if (dst_cap && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_lz4_decompress_partial(c64_native_frame *f, void *host_sym) {
	int src_sz = (int)f->ctx->x[2], target_sz = (int)f->ctx->x[3], dst_cap = (int)f->ctx->x[4];
	if (src_sz < 0 || target_sz < 0 || dst_cap < 0)
		return 0;
	const void *src = src_sz ? c64_thunk_g2h(f, f->ctx->x[0], (size_t)src_sz, false) : nullptr;
	void *dst = dst_cap ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)dst_cap, true) : nullptr;
	if ((src_sz && !src) || (dst_cap && !dst))
		return 0;
	int (*fn)(const char *, char *, int, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((const char *)src, (char *)dst, src_sz, target_sz, dst_cap);
	if (dst_cap && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_brotli_dec(c64_native_frame *f, void *host_sym) {
	size_t enc_sz = (size_t)f->ctx->x[0];
	const void *enc = enc_sz ? c64_thunk_g2h(f, f->ctx->x[1], enc_sz, false) : nullptr;
	size_t *dec_sz_p = c64_thunk_g2h(f, f->ctx->x[2], sizeof(size_t), true);
	if ((enc_sz && !enc) || !dec_sz_p)
		return 0;
	size_t dec_sz = 0;
	memcpy(&dec_sz, dec_sz_p, sizeof(dec_sz));
	void *dec = dec_sz ? c64_thunk_g2h(f, f->ctx->x[3], dec_sz, true) : nullptr;
	if (dec_sz && !dec)
		return 0;
	int (*fn)(size_t, const uint8_t *, size_t *, uint8_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(enc_sz, (const uint8_t *)enc, &dec_sz, (uint8_t *)dec);
	memcpy(dec_sz_p, &dec_sz, sizeof(dec_sz));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_brotli_enc(c64_native_frame *f, void *host_sym) {
	int quality = (int)f->ctx->x[0], lgwin = (int)f->ctx->x[1], mode = (int)f->ctx->x[2];
	size_t in_sz = (size_t)f->ctx->x[3];
	const void *in_buf = in_sz ? c64_thunk_g2h(f, f->ctx->x[4], in_sz, false) : nullptr;
	size_t *out_sz_p = c64_thunk_g2h(f, f->ctx->x[5], sizeof(size_t), true);
	if ((in_sz && !in_buf) || !out_sz_p)
		return 0;
	size_t out_sz = 0;
	memcpy(&out_sz, out_sz_p, sizeof(out_sz));
	void *out_buf = out_sz ? c64_thunk_g2h(f, f->ctx->x[6], out_sz, true) : nullptr;
	if (out_sz && !out_buf)
		return 0;
	int (*fn)(int, int, int, size_t, const uint8_t *, size_t *, uint8_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(quality, lgwin, mode, in_sz, (const uint8_t *)in_buf, &out_sz, (uint8_t *)out_buf);
	memcpy(out_sz_p, &out_sz, sizeof(out_sz));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_lzma_crc32(c64_native_frame *f, void *host_sym) {
	size_t sz = (size_t)f->ctx->x[1];
	const void *buf = sz ? c64_thunk_g2h(f, f->ctx->x[0], sz, false) : nullptr;
	if (sz && !buf)
		return 0;
	uint32_t (*fn)(const uint8_t *, size_t, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)fn((const uint8_t *)buf, sz, (uint32_t)f->ctx->x[2]);
	return 1;
}

static uint64_t thunk_lzma_crc64(c64_native_frame *f, void *host_sym) {
	size_t sz = (size_t)f->ctx->x[1];
	const void *buf = sz ? c64_thunk_g2h(f, f->ctx->x[0], sz, false) : nullptr;
	if (sz && !buf)
		return 0;
	uint64_t (*fn)(const uint8_t *, size_t, uint64_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = fn((const uint8_t *)buf, sz, f->ctx->x[2]);
	return 1;
}

static uint64_t thunk_lzma_easy_buf_enc(c64_native_frame *f, void *host_sym) {
	if (f->ctx->x[2]) /* custom allocator -> defer to guest */
		return 0;
	size_t in_sz = (size_t)f->ctx->x[4], out_sz = (size_t)f->ctx->x[7];
	const void *in_buf = in_sz ? c64_thunk_g2h(f, f->ctx->x[3], in_sz, false) : nullptr;
	void *out_buf = out_sz ? c64_thunk_g2h(f, f->ctx->x[5], out_sz, true) : nullptr;
	size_t *out_pos_p = c64_thunk_g2h(f, f->ctx->x[6], sizeof(size_t), true);
	if ((in_sz && !in_buf) || (out_sz && !out_buf) || !out_pos_p)
		return 0;
	size_t out_pos = 0;
	memcpy(&out_pos, out_pos_p, sizeof(out_pos));
	int (*fn)(uint32_t, int, const void *, const uint8_t *, size_t, uint8_t *, size_t *, size_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((uint32_t)f->ctx->x[0], (int)f->ctx->x[1], nullptr, (const uint8_t *)in_buf, in_sz,
				(uint8_t *)out_buf, &out_pos, out_sz);
	memcpy(out_pos_p, &out_pos, sizeof(out_pos));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_bz2_comp(c64_native_frame *f, void *host_sym) {
	unsigned *dest_len_p = c64_thunk_g2h(f, f->ctx->x[1], sizeof(unsigned), true);
	unsigned src_len = (unsigned)f->ctx->x[3];
	if (!dest_len_p)
		return 0;
	unsigned dest_len = 0;
	memcpy(&dest_len, dest_len_p, sizeof(dest_len));
	void *dest = dest_len ? c64_thunk_g2h(f, f->ctx->x[0], dest_len, true) : nullptr;
	const void *src = src_len ? c64_thunk_g2h(f, f->ctx->x[2], src_len, false) : nullptr;
	if ((dest_len && !dest) || (src_len && !src))
		return 0;
	int (*fn)(char *, unsigned *, char *, unsigned, int, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((char *)dest, &dest_len, (char *)(uintptr_t)src, src_len, (int)f->ctx->x[4],
				(int)f->ctx->x[5], (int)f->ctx->x[6]);
	memcpy(dest_len_p, &dest_len, sizeof(dest_len));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_bz2_decomp(c64_native_frame *f, void *host_sym) {
	unsigned *dest_len_p = c64_thunk_g2h(f, f->ctx->x[1], sizeof(unsigned), true);
	unsigned src_len = (unsigned)f->ctx->x[3];
	if (!dest_len_p)
		return 0;
	unsigned dest_len = 0;
	memcpy(&dest_len, dest_len_p, sizeof(dest_len));
	void *dest = dest_len ? c64_thunk_g2h(f, f->ctx->x[0], dest_len, true) : nullptr;
	const void *src = src_len ? c64_thunk_g2h(f, f->ctx->x[2], src_len, false) : nullptr;
	if ((dest_len && !dest) || (src_len && !src))
		return 0;
	int (*fn)(char *, unsigned *, char *, unsigned, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((char *)dest, &dest_len, (char *)(uintptr_t)src, src_len, (int)f->ctx->x[4],
				(int)f->ctx->x[5]);
	memcpy(dest_len_p, &dest_len, sizeof(dest_len));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_webp_info(c64_native_frame *f, void *host_sym) {
	size_t sz = (size_t)f->ctx->x[1];
	const void *data = sz ? c64_thunk_g2h(f, f->ctx->x[0], sz, false) : nullptr;
	int *wp = f->ctx->x[2] ? c64_thunk_g2h(f, f->ctx->x[2], sizeof(int), true) : nullptr;
	int *hp = f->ctx->x[3] ? c64_thunk_g2h(f, f->ctx->x[3], sizeof(int), true) : nullptr;
	if ((sz && !data) || (f->ctx->x[2] && !wp) || (f->ctx->x[3] && !hp))
		return 0;
	int w = 0, h = 0;
	int (*fn)(const uint8_t *, size_t, int *, int *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((const uint8_t *)data, sz, wp ? &w : nullptr, hp ? &h : nullptr);
	if (rc) {
		if (wp)
			memcpy(wp, &w, sizeof(w));
		if (hp)
			memcpy(hp, &h, sizeof(h));
		if ((wp || hp) && f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
	}
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_webp_decode_into(c64_native_frame *f, void *host_sym) {
	size_t data_sz = (size_t)f->ctx->x[1], out_sz = (size_t)f->ctx->x[3];
	uint64_t out_g = f->ctx->x[2];
	const void *data = data_sz ? c64_thunk_g2h(f, f->ctx->x[0], data_sz, false) : nullptr;
	void *out = out_sz ? c64_thunk_g2h(f, out_g, out_sz, true) : nullptr;
	if ((data_sz && !data) || (out_sz && !out))
		return 0;
	uint8_t *(*fn)(const uint8_t *, size_t, uint8_t *, size_t, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint8_t *ret = fn((const uint8_t *)data, data_sz, (uint8_t *)out, out_sz, (int)f->ctx->x[4]);
	if (ret && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = ret ? out_g : 0;
	return 1;
}

static uint64_t thunk_xxh32(c64_native_frame *f, void *host_sym) {
	size_t len = (size_t)f->ctx->x[1];
	const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
	if (len && !in)
		return 0;
	uint32_t (*fn)(const void *, size_t, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)fn(in, len, (uint32_t)f->ctx->x[2]);
	return 1;
}

static uint64_t thunk_xxh64(c64_native_frame *f, void *host_sym) {
	size_t len = (size_t)f->ctx->x[1];
	const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
	if (len && !in)
		return 0;
	uint64_t (*fn)(const void *, size_t, uint64_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = fn(in, len, f->ctx->x[2]);
	return 1;
}

static uint64_t thunk_xxh3_64(c64_native_frame *f, void *host_sym) {
	size_t len = (size_t)f->ctx->x[1];
	const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
	if (len && !in)
		return 0;
	uint64_t (*fn)(const void *, size_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = fn(in, len);
	return 1;
}

static uint64_t thunk_zlib_crc_u32(c64_native_frame *f, void *host_sym) {
	uint64_t buf_g = f->ctx->x[1];
	uint32_t len = (uint32_t)f->ctx->x[2];
	unsigned long (*fn)(unsigned long, const unsigned char *, unsigned);
	memcpy(&fn, &host_sym, sizeof(fn));
	if (!buf_g || !len) {
		static const unsigned char dummy = 0;
		f->ctx->x[0] = fn((unsigned long)f->ctx->x[0], buf_g ? &dummy : nullptr, 0u);
		return 1;
	}
	const void *buf = c64_thunk_g2h(f, buf_g, len, false);
	if (buf) {
		f->ctx->x[0] = fn((unsigned long)f->ctx->x[0], (const unsigned char *)buf, len);
		return 1;
	}
	/* Stream discontiguous High-VA anonymous pages without copying. */
	unsigned long acc = (unsigned long)f->ctx->x[0];
	uint64_t cur = buf_g;
	uint32_t rem = len;
	while (rem) {
		uint32_t chunk = (uint32_t)(C64_PAGE_SIZE - (cur & (C64_PAGE_SIZE - 1)));
		if (chunk > rem)
			chunk = rem;
		const void *p = c64_thunk_g2h(f, cur, chunk, false);
		if (!p)
			return 0;
		acc = fn(acc, (const unsigned char *)p, chunk);
		cur += chunk;
		rem -= chunk;
	}
	f->ctx->x[0] = acc;
	return 1;
}

static uint64_t thunk_zlib_crc_z(c64_native_frame *f, void *host_sym) {
	uint64_t buf_g = f->ctx->x[1];
	size_t len = (size_t)f->ctx->x[2];
	unsigned long (*fn)(unsigned long, const unsigned char *, size_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	if (!buf_g || !len) {
		static const unsigned char dummy = 0;
		f->ctx->x[0] = fn((unsigned long)f->ctx->x[0], buf_g ? &dummy : nullptr, 0u);
		return 1;
	}
	const void *buf = c64_thunk_g2h(f, buf_g, len, false);
	if (buf) {
		f->ctx->x[0] = fn((unsigned long)f->ctx->x[0], (const unsigned char *)buf, len);
		return 1;
	}
	unsigned long acc = (unsigned long)f->ctx->x[0];
	uint64_t cur = buf_g;
	size_t rem = len;
	while (rem) {
		size_t chunk = (size_t)(C64_PAGE_SIZE - (cur & (C64_PAGE_SIZE - 1)));
		if (chunk > rem)
			chunk = rem;
		const void *p = c64_thunk_g2h(f, cur, chunk, false);
		if (!p)
			return 0;
		acc = fn(acc, (const unsigned char *)p, chunk);
		cur += chunk;
		rem -= chunk;
	}
	f->ctx->x[0] = acc;
	return 1;
}

static uint64_t thunk_zlib_buf(c64_native_frame *f, void *host_sym, bool has_level) {
	unsigned long *dlen_p = c64_thunk_g2h(f, f->ctx->x[1], sizeof(*dlen_p), true);
	if (!dlen_p)
		return 0;
	unsigned long dlen = 0;
	memcpy(&dlen, dlen_p, sizeof(dlen));
	size_t slen = (size_t)f->ctx->x[3];
	void *dst = dlen ? c64_thunk_g2h(f, f->ctx->x[0], dlen, true) : nullptr;
	const void *src = slen ? c64_thunk_g2h(f, f->ctx->x[2], slen, false) : nullptr;
	if ((dlen && !dst) || (slen && !src))
		return 0;
	int rc;
	if (has_level) {
		int (*fn)(unsigned char *, unsigned long *, const unsigned char *, unsigned long, int);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn((unsigned char *)dst, &dlen, (const unsigned char *)src, slen, (int)f->ctx->x[4]);
	} else {
		int (*fn)(unsigned char *, unsigned long *, const unsigned char *, unsigned long);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn((unsigned char *)dst, &dlen, (const unsigned char *)src, slen);
	}
	memcpy(dlen_p, &dlen, sizeof(dlen));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_zlib_buf4(c64_native_frame *f, void *host_sym) {
	return thunk_zlib_buf(f, host_sym, false);
}

static uint64_t thunk_zlib_buf5(c64_native_frame *f, void *host_sym) {
	return thunk_zlib_buf(f, host_sym, true);
}

static uint64_t thunk_zstd_comp(c64_native_frame *f, void *host_sym) {
	size_t dcap = (size_t)f->ctx->x[1], ssz = (size_t)f->ctx->x[3];
	void *dst = dcap ? c64_thunk_g2h(f, f->ctx->x[0], dcap, true) : nullptr;
	const void *src = ssz ? c64_thunk_g2h(f, f->ctx->x[2], ssz, false) : nullptr;
	if ((dcap && !dst) || (ssz && !src))
		return 0;
	size_t (*fn)(void *, size_t, const void *, size_t, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = fn(dst, dcap, src, ssz, (int)f->ctx->x[4]);
	if (dcap && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

static uint64_t thunk_zstd_decomp(c64_native_frame *f, void *host_sym) {
	size_t dcap = (size_t)f->ctx->x[1], ssz = (size_t)f->ctx->x[3];
	void *dst = dcap ? c64_thunk_g2h(f, f->ctx->x[0], dcap, true) : nullptr;
	const void *src = ssz ? c64_thunk_g2h(f, f->ctx->x[2], ssz, false) : nullptr;
	if ((dcap && !dst) || (ssz && !src))
		return 0;
	size_t (*fn)(void *, size_t, const void *, size_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = fn(dst, dcap, src, ssz);
	if (dcap && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

static bool pixman_span_bytes(int stride, int bpp, int x, int y, int w, int h, size_t *out) {
	if (stride <= 0 || w <= 0 || h <= 0 || x < 0 || y < 0 ||
		(bpp != 8 && bpp != 16 && bpp != 32))
		return false;
	uint64_t row_bytes = (uint64_t)(unsigned)stride * 4u;
	uint64_t last_row = (uint64_t)(unsigned)y + (uint64_t)(unsigned)(h - 1);
	uint64_t end_x = ((uint64_t)(unsigned)x + (uint64_t)(unsigned)w) * (uint64_t)(unsigned)(bpp / 8);
	if (last_row > (UINT64_MAX - end_x) / row_bytes)
		return false;
	uint64_t total = last_row * row_bytes + end_x;
	if (total > SIZE_MAX)
		return false;
	*out = (size_t)total;
	return true;
}

static uint64_t thunk_pixman_fill(c64_native_frame *f, void *host_sym) {
	int stride = (int)f->ctx->x[1], bpp = (int)f->ctx->x[2];
	int x = (int)f->ctx->x[3], y = (int)f->ctx->x[4];
	int w = (int)f->ctx->x[5], h = (int)f->ctx->x[6];
	uint32_t filler = (uint32_t)f->ctx->x[7];
	size_t bytes = 0;
	if (!pixman_span_bytes(stride, bpp, x, y, w, h, &bytes))
		return 0;
	uint32_t *bits = c64_thunk_g2h(f, f->ctx->x[0], bytes, true);
	if (!bits)
		return 0;
	int (*fn)(uint32_t *, int, int, int, int, int, int, uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(int64_t)fn(bits, stride, bpp, x, y, w, h, filler);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

static uint64_t thunk_pixman_blt(c64_native_frame *f, void *host_sym) {
	int ss = (int)f->ctx->x[2], ds = (int)f->ctx->x[3];
	int sbpp = (int)f->ctx->x[4], dbpp = (int)f->ctx->x[5];
	int sx = (int)f->ctx->x[6], sy = (int)f->ctx->x[7];
	int dx = (int)c64_thunk_read_arg(f, 8), dy = (int)c64_thunk_read_arg(f, 9);
	int w = (int)c64_thunk_read_arg(f, 10), h = (int)c64_thunk_read_arg(f, 11);
	size_t sbytes = 0, dbytes = 0;
	if (!pixman_span_bytes(ss, sbpp, sx, sy, w, h, &sbytes) ||
		!pixman_span_bytes(ds, dbpp, dx, dy, w, h, &dbytes))
		return 0;
	uint32_t *src = c64_thunk_g2h(f, f->ctx->x[0], sbytes, false);
	uint32_t *dst = c64_thunk_g2h(f, f->ctx->x[1], dbytes, true);
	if (!src || !dst)
		return 0;
	int (*fn)(uint32_t *, uint32_t *, int, int, int, int, int, int, int, int, int, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(int64_t)fn(src, dst, ss, ds, sbpp, dbpp, sx, sy, dx, dy, w, h);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

/* --- Tier 3 Library Descriptor Tables --- */

static const char *const libz_names[] = {"libz.so.1", "libz.so", nullptr};
static const c64_host_sym_desc libz_syms[] = {
	{"zlibVersion", "s:", nullptr, false},
	{"crc32", nullptr, thunk_zlib_crc_u32, false},
	{"crc32_z", nullptr, thunk_zlib_crc_z, false},
	{"adler32", nullptr, thunk_zlib_crc_u32, false},
	{"adler32_z", nullptr, thunk_zlib_crc_z, false},
	{"crc32_combine", "l:lll", nullptr, false},
	{"adler32_combine", "l:lll", nullptr, false},
	{"compressBound", "l:l", nullptr, false},
	{"compress", nullptr, thunk_zlib_buf4, false},
	{"compress2", nullptr, thunk_zlib_buf5, false},
	{"uncompress", nullptr, thunk_zlib_buf4, false},
	{"uncompress2", "i:wwpw", nullptr, false},
	{"deflateInit_", nullptr, c64_thunk_deflate_init, false},
	{"deflateInit2_", nullptr, c64_thunk_deflate_init2, false},
	{"deflate", nullptr, c64_thunk_deflate, false},
	{"deflateEnd", nullptr, c64_thunk_deflate_end, false},
	{"deflateReset", nullptr, c64_thunk_deflate_reset, false},
	{"deflateBound", nullptr, c64_thunk_deflate_bound, false},
	{"deflateSetDictionary", nullptr, c64_thunk_deflate_set_dict, false},
	{"deflateParams", nullptr, c64_thunk_deflate_params, false},
	{"deflatePrime", nullptr, c64_thunk_deflate_prime, false},
	{"deflatePending", nullptr, c64_thunk_deflate_pending, false},
	{"inflateInit_", nullptr, c64_thunk_inflate_init, false},
	{"inflateInit2_", nullptr, c64_thunk_inflate_init2, false},
	{"inflate", nullptr, c64_thunk_inflate, false},
	{"inflateEnd", nullptr, c64_thunk_inflate_end, false},
	{"inflateReset", nullptr, c64_thunk_inflate_reset, false},
	{"inflateReset2", nullptr, c64_thunk_inflate_reset2, false},
	{"inflateSetDictionary", nullptr, c64_thunk_inflate_set_dict, false},
	{"inflateSync", nullptr, c64_thunk_inflate_sync, false},
	{"inflateSyncPoint", nullptr, c64_thunk_inflate_sync_point, false},
};

static const char *const libzstd_names[] = {"libzstd.so.1", "libzstd.so", nullptr};
static const c64_host_sym_desc libzstd_syms[] = {
	{"ZSTD_versionNumber", "u:", nullptr, false},
	{"ZSTD_versionString", "s:", nullptr, false},
	{"ZSTD_isError", "u:l", nullptr, false},
	{"ZSTD_getErrorName", "s:l", nullptr, false},
	{"ZSTD_compressBound", "l:l", nullptr, false},
	{"ZSTD_getFrameContentSize", "l:pl", nullptr, false},
	{"ZSTD_getDecompressedSize", "l:pl", nullptr, false},
	{"ZSTD_findFrameCompressedSize", "l:pl", nullptr, false},
	{"ZSTD_minCLevel", "i:", nullptr, false},
	{"ZSTD_maxCLevel", "i:", nullptr, false},
	{"ZSTD_defaultCLevel", "i:", nullptr, false},
	{"ZSTD_compress", nullptr, thunk_zstd_comp, false},
	{"ZSTD_decompress", nullptr, thunk_zstd_decomp, false},
};

static const char *const libcrypto_names[] = {"libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so",
											nullptr};
static const c64_host_sym_desc libcrypto_syms[] = {
	{"SHA1", nullptr, thunk_openssl_hash, false},
	{"SHA1_Init", nullptr, thunk_sha1_init, false},
	{"SHA1_Update", nullptr, thunk_sha1_update, false},
	{"SHA1_Final", nullptr, thunk_sha1_final, false},
	{"SHA224", nullptr, thunk_openssl_hash, false},
	{"SHA256", nullptr, thunk_openssl_hash, false},
	{"SHA256_Init", nullptr, thunk_sha256_init, false},
	{"SHA256_Update", nullptr, thunk_sha256_update, false},
	{"SHA256_Final", nullptr, thunk_sha256_final, false},
	{"SHA384", nullptr, thunk_openssl_hash, false},
	{"SHA512", nullptr, thunk_openssl_hash, false},
	{"SHA512_Init", nullptr, thunk_sha512_init, false},
	{"SHA512_Update", nullptr, thunk_sha512_update, false},
	{"SHA512_Final", nullptr, thunk_sha512_final, false},
	{"MD5", nullptr, thunk_openssl_hash, false},
	{"CRYPTO_memcmp", "i:ppl", nullptr, false},
	{"RAND_bytes", nullptr, thunk_rand_bytes, false},
	{"RAND_priv_bytes", nullptr, thunk_rand_bytes, false},
	{"AES_set_encrypt_key", nullptr, thunk_aes_set_key, false},
	{"AES_set_decrypt_key", nullptr, thunk_aes_set_key, false},
	{"AES_encrypt", nullptr, thunk_aes_block, false},
	{"AES_decrypt", nullptr, thunk_aes_block, false},
	{"AES_cbc_encrypt", nullptr, thunk_aes_cbc, false},
};

static const char *const libpixman_names[] = {"libpixman-1.so.0", "libpixman-1.so", nullptr};
static const c64_host_sym_desc libpixman_syms[] = {
	{"pixman_blt", nullptr, thunk_pixman_blt, false},
	{"pixman_fill", nullptr, thunk_pixman_fill, false},
	{"pixman_transform_point_3d", "i:pw", nullptr, false},
	{"pixman_transform_point", "i:pw", nullptr, false},
	{"pixman_transform_multiply", "i:wpp", nullptr, false},
	{"pixman_transform_invert", "i:wp", nullptr, false},
	{"pixman_f_transform_multiply", "v:wpp", nullptr, false},
	{"pixman_f_transform_invert", "i:wp", nullptr, false},
	{"pixman_f_transform_point", "i:pw", nullptr, false},
	{"pixman_f_transform_point_3d", "v:pw", nullptr, false},
};

static const char *const libfreetype_names[] = {"libfreetype.so.6", "libfreetype.so", nullptr};
static const c64_host_sym_desc libfreetype_syms[] = {
	{"FT_MulFix", "l:ll", nullptr, false},
	{"FT_MulDiv", "l:lll", nullptr, false},
	{"FT_DivFix", "l:ll", nullptr, false},
	{"FT_Sin", "l:l", nullptr, false},
	{"FT_Cos", "l:l", nullptr, false},
	{"FT_Tan", "l:l", nullptr, false},
	{"FT_Atan2", "l:ll", nullptr, false},
	{"FT_Angle_Diff", "l:ll", nullptr, false},
	{"FT_Vector_Length", "l:p", nullptr, false},
	{"FT_Vector_Unit", "v:wl", nullptr, false},
	{"FT_Vector_Rotate", "v:wl", nullptr, false},
	{"FT_Matrix_Multiply", "v:pw", nullptr, false},
	{"FT_Matrix_Invert", "i:w", nullptr, false},
};

static const char *const libpng_names[] = {"libpng16.so.16", "libpng.so", nullptr};
static const c64_host_sym_desc libpng_syms[] = {
	{"png_access_version_number", "u:", nullptr, false},
	{"png_sig_cmp", "i:pll", nullptr, false},
	{"png_get_header_ver", "s:l", nullptr, false},
	{"png_image_begin_read_from_memory", "i:wpl", nullptr, true},
	{"png_image_finish_read", "i:wpiwiw", nullptr, true},
	{"png_image_free", "v:w", nullptr, true},
};

static const char *const libturbojpeg_names[] = {"libturbojpeg.so.0", "libturbojpeg.so", nullptr};
static const c64_host_sym_desc libturbojpeg_syms[] = {
	{"tjInitDecompress", "l:", nullptr, false},
	{"tjInitCompress", "l:", nullptr, false},
	{"tjDestroy", "i:l", nullptr, false},
	{"tjGetErrorStr", "s:", nullptr, false},
	{"tjDecompressHeader3", "i:lplwwww", nullptr, false},
	{"tjDecompress2", "i:lplwiiiii", nullptr, false},
	{"tjCompress2", "i:lpiiiiwwiii", nullptr, false},
};

static const char *const liblz4_names[] = {"liblz4.so.1", "liblz4.so", nullptr};
static const c64_host_sym_desc liblz4_syms[] = {
	{"LZ4_versionNumber", "i:", nullptr, false},
	{"LZ4_versionString", "s:", nullptr, false},
	{"LZ4_compressBound", "i:i", nullptr, false},
	{"LZ4_compress_default", nullptr, thunk_lz4_4, false},
	{"LZ4_compress_fast", nullptr, thunk_lz4_5, false},
	{"LZ4_decompress_safe", nullptr, thunk_lz4_4, false},
	{"LZ4_decompress_safe_partial", nullptr, thunk_lz4_decompress_partial, false},
	{"LZ4_compress_HC", nullptr, thunk_lz4_5, false},
};

static const char *const libbrotlidec_names[] = {"libbrotlidec.so.1", "libbrotlidec.so", nullptr};
static const c64_host_sym_desc libbrotlidec_syms[] = {
	{"BrotliDecoderVersion", "u:", nullptr, false},
	{"BrotliDecoderDecompress", nullptr, thunk_brotli_dec, false},
};

static const char *const libbrotlienc_names[] = {"libbrotlienc.so.1", "libbrotlienc.so", nullptr};
static const c64_host_sym_desc libbrotlienc_syms[] = {
	{"BrotliEncoderVersion", "u:", nullptr, false},
	{"BrotliEncoderMaxCompressedSize", "l:l", nullptr, false},
	{"BrotliEncoderCompress", nullptr, thunk_brotli_enc, false},
};

static const char *const liblzma_names[] = {"liblzma.so.5", "liblzma.so", nullptr};
static const c64_host_sym_desc liblzma_syms[] = {
	{"lzma_version_number", "u:", nullptr, false},
	{"lzma_version_string", "s:", nullptr, false},
	{"lzma_crc32", nullptr, thunk_lzma_crc32, false},
	{"lzma_crc64", nullptr, thunk_lzma_crc64, false},
	{"lzma_stream_buffer_bound", "l:l", nullptr, false},
	{"lzma_easy_buffer_encode", nullptr, thunk_lzma_easy_buf_enc, false},
};

static const char *const libbz2_names[] = {"libbz2.so.1.0", "libbz2.so.1", "libbz2.so", nullptr};
static const c64_host_sym_desc libbz2_syms[] = {
	{"BZ2_bzlibVersion", "s:", nullptr, false},
	{"BZ2_bzBuffToBuffCompress", nullptr, thunk_bz2_comp, false},
	{"BZ2_bzBuffToBuffDecompress", nullptr, thunk_bz2_decomp, false},
};

static const char *const libwebp_names[] = {"libwebp.so.7", "libwebp.so.6", "libwebp.so", nullptr};
static const c64_host_sym_desc libwebp_syms[] = {
	{"WebPGetDecoderVersion", "i:", nullptr, false},
	{"WebPGetInfo", nullptr, thunk_webp_info, false},
	{"WebPDecodeRGBAInto", nullptr, thunk_webp_decode_into, false},
	{"WebPDecodeARGBInto", nullptr, thunk_webp_decode_into, false},
	{"WebPDecodeBGRAInto", nullptr, thunk_webp_decode_into, false},
	{"WebPDecodeRGBInto", nullptr, thunk_webp_decode_into, false},
	{"WebPDecodeBGRInto", nullptr, thunk_webp_decode_into, false},
};

static const char *const libxxhash_names[] = {"libxxhash.so.0", "libxxhash.so", nullptr};
static const c64_host_sym_desc libxxhash_syms[] = {
	{"XXH_versionNumber", "u:", nullptr, false},
	{"XXH32", nullptr, thunk_xxh32, false},
	{"XXH64", nullptr, thunk_xxh64, false},
	{"XXH3_64bits", nullptr, thunk_xxh3_64, false},
	{"XXH3_64bits_withSeed", nullptr, thunk_xxh64, false},
};

static const c64_host_lib_desc cpu_libs[] = {
	{"libz.so", libz_names, libz_syms, sizeof(libz_syms) / sizeof(*libz_syms)},
	{"libzstd.so", libzstd_names, libzstd_syms, sizeof(libzstd_syms) / sizeof(*libzstd_syms)},
	{"libcrypto.so", libcrypto_names, libcrypto_syms,
	sizeof(libcrypto_syms) / sizeof(*libcrypto_syms)},
	{"libpixman-1.so", libpixman_names, libpixman_syms,
	sizeof(libpixman_syms) / sizeof(*libpixman_syms)},
	{"libfreetype.so", libfreetype_names, libfreetype_syms,
	sizeof(libfreetype_syms) / sizeof(*libfreetype_syms)},
	{"libpng16.so", libpng_names, libpng_syms, sizeof(libpng_syms) / sizeof(*libpng_syms)},
	{"libturbojpeg.so", libturbojpeg_names, libturbojpeg_syms,
	sizeof(libturbojpeg_syms) / sizeof(*libturbojpeg_syms)},
	{"liblz4.so", liblz4_names, liblz4_syms, sizeof(liblz4_syms) / sizeof(*liblz4_syms)},
	{"libbrotlidec.so", libbrotlidec_names, libbrotlidec_syms,
	sizeof(libbrotlidec_syms) / sizeof(*libbrotlidec_syms)},
	{"libbrotlienc.so", libbrotlienc_names, libbrotlienc_syms,
	sizeof(libbrotlienc_syms) / sizeof(*libbrotlienc_syms)},
	{"liblzma.so", liblzma_names, liblzma_syms, sizeof(liblzma_syms) / sizeof(*liblzma_syms)},
	{"libbz2.so", libbz2_names, libbz2_syms, sizeof(libbz2_syms) / sizeof(*libbz2_syms)},
	{"libwebp.so", libwebp_names, libwebp_syms, sizeof(libwebp_syms) / sizeof(*libwebp_syms)},
	{"libxxhash.so", libxxhash_names, libxxhash_syms,
	sizeof(libxxhash_syms) / sizeof(*libxxhash_syms)},
};

const c64_host_lib_desc *c64_cpu_lib_descs(size_t *count) {
	if (count)
		*count = sizeof(cpu_libs) / sizeof(*cpu_libs);
	return cpu_libs;
}
