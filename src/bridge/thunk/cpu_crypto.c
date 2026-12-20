#include "bridge/thunk/thunk_cpu_internal.h"
#include "runtime/state/session.h"
#include <limits.h>
#include <string.h>

/* Pure POD OpenSSL hash & cipher contexts with identical AArch64 / RV64 LP64 layouts:
	MD5_CTX (92B), SHA_CTX (96B), SHA256_CTX (112B), SHA512_CTX (216B), AES_KEY (244B). */
enum {
	C64_MD5_CTX_BYTES = 92,
	C64_SHA1_CTX_BYTES = 96,
	C64_SHA256_CTX_BYTES = 112,
	C64_SHA512_CTX_BYTES = 216,
	C64_AES_KEY_BYTES = 244,
};

static uint64_t thunk_openssl_hash(c64_native_frame *f, void *host_sym, size_t md_bytes) {
	uint64_t data_g = f->ctx->x[0];
	size_t len = (size_t)f->ctx->x[1];
	uint64_t md_g = f->ctx->x[2];
	/* Fall back to guest libcrypto when md == NULL (avoids exposing host static buffer). */
	if (!md_g)
		return 0;
	const void *data = len ? c64_thunk_g2h(f, data_g, len, false) : nullptr;
	if (len && !data)
		return 0;
	void *md = c64_thunk_g2h(f, md_g, md_bytes, true);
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

uint64_t c64_thunk_md5(c64_native_frame *f, void *s) {
	return thunk_openssl_hash(f, s, 16);
}
uint64_t c64_thunk_sha1(c64_native_frame *f, void *s) {
	return thunk_openssl_hash(f, s, 20);
}
uint64_t c64_thunk_sha224(c64_native_frame *f, void *s) {
	return thunk_openssl_hash(f, s, 28);
}
uint64_t c64_thunk_sha256(c64_native_frame *f, void *s) {
	return thunk_openssl_hash(f, s, 32);
}
uint64_t c64_thunk_sha384(c64_native_frame *f, void *s) {
	return thunk_openssl_hash(f, s, 48);
}
uint64_t c64_thunk_sha512(c64_native_frame *f, void *s) {
	return thunk_openssl_hash(f, s, 64);
}

static uint64_t thunk_hash_init(c64_native_frame *f, void *host_sym, size_t ctx_bytes) {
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

static uint64_t thunk_hash_update(c64_native_frame *f, void *host_sym, size_t ctx_bytes) {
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

static uint64_t thunk_hash_final(c64_native_frame *f, void *host_sym, size_t ctx_bytes,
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

static uint64_t thunk_hash_transform(c64_native_frame *f, void *host_sym, size_t ctx_bytes,
									size_t blk_bytes) {
	void *ctx = c64_thunk_g2h(f, f->ctx->x[0], ctx_bytes, true);
	const void *blk = c64_thunk_g2h(f, f->ctx->x[1], blk_bytes, false);
	if (!ctx || !blk)
		return 0;
	void (*fn)(void *, const unsigned char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(ctx, (const unsigned char *)blk);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

uint64_t c64_thunk_md5_init(c64_native_frame *f, void *s) {
	return thunk_hash_init(f, s, C64_MD5_CTX_BYTES);
}
uint64_t c64_thunk_md5_update(c64_native_frame *f, void *s) {
	return thunk_hash_update(f, s, C64_MD5_CTX_BYTES);
}
uint64_t c64_thunk_md5_final(c64_native_frame *f, void *s) {
	return thunk_hash_final(f, s, C64_MD5_CTX_BYTES, 16);
}
uint64_t c64_thunk_md5_transform(c64_native_frame *f, void *s) {
	return thunk_hash_transform(f, s, C64_MD5_CTX_BYTES, 64);
}
uint64_t c64_thunk_sha1_init(c64_native_frame *f, void *s) {
	return thunk_hash_init(f, s, C64_SHA1_CTX_BYTES);
}
uint64_t c64_thunk_sha1_update(c64_native_frame *f, void *s) {
	return thunk_hash_update(f, s, C64_SHA1_CTX_BYTES);
}
uint64_t c64_thunk_sha1_final(c64_native_frame *f, void *s) {
	return thunk_hash_final(f, s, C64_SHA1_CTX_BYTES, 20);
}
uint64_t c64_thunk_sha1_transform(c64_native_frame *f, void *s) {
	return thunk_hash_transform(f, s, C64_SHA1_CTX_BYTES, 64);
}
uint64_t c64_thunk_sha224_final(c64_native_frame *f, void *s) {
	return thunk_hash_final(f, s, C64_SHA256_CTX_BYTES, 28);
}
uint64_t c64_thunk_sha256_init(c64_native_frame *f, void *s) {
	return thunk_hash_init(f, s, C64_SHA256_CTX_BYTES);
}
uint64_t c64_thunk_sha256_update(c64_native_frame *f, void *s) {
	return thunk_hash_update(f, s, C64_SHA256_CTX_BYTES);
}
uint64_t c64_thunk_sha256_final(c64_native_frame *f, void *s) {
	return thunk_hash_final(f, s, C64_SHA256_CTX_BYTES, 32);
}
uint64_t c64_thunk_sha256_transform(c64_native_frame *f, void *s) {
	return thunk_hash_transform(f, s, C64_SHA256_CTX_BYTES, 64);
}
uint64_t c64_thunk_sha384_final(c64_native_frame *f, void *s) {
	return thunk_hash_final(f, s, C64_SHA512_CTX_BYTES, 48);
}
uint64_t c64_thunk_sha512_init(c64_native_frame *f, void *s) {
	return thunk_hash_init(f, s, C64_SHA512_CTX_BYTES);
}
uint64_t c64_thunk_sha512_update(c64_native_frame *f, void *s) {
	return thunk_hash_update(f, s, C64_SHA512_CTX_BYTES);
}
uint64_t c64_thunk_sha512_final(c64_native_frame *f, void *s) {
	return thunk_hash_final(f, s, C64_SHA512_CTX_BYTES, 64);
}
uint64_t c64_thunk_sha512_transform(c64_native_frame *f, void *s) {
	return thunk_hash_transform(f, s, C64_SHA512_CTX_BYTES, 128);
}

uint64_t c64_thunk_aes_set_key(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_aes_block(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_aes_ecb(c64_native_frame *f, void *host_sym) {
	const void *in = c64_thunk_g2h(f, f->ctx->x[0], 16, false);
	void *out = c64_thunk_g2h(f, f->ctx->x[1], 16, true);
	const void *key = c64_thunk_g2h(f, f->ctx->x[2], C64_AES_KEY_BYTES, false);
	if (!in || !out || !key)
		return 0;
	void (*fn)(const void *, void *, const void *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(in, out, key, (int)f->ctx->x[3]);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

uint64_t c64_thunk_aes_cbc(c64_native_frame *f, void *host_sym) {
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

uint64_t c64_thunk_aes_cfb128(c64_native_frame *f, void *host_sym) {
	size_t len = (size_t)f->ctx->x[2];
	const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
	void *out = len ? c64_thunk_g2h(f, f->ctx->x[1], len, true) : nullptr;
	const void *key = c64_thunk_g2h(f, f->ctx->x[3], C64_AES_KEY_BYTES, false);
	void *ivec = c64_thunk_g2h(f, f->ctx->x[4], 16, true);
	void *num_p = c64_thunk_g2h(f, f->ctx->x[5], sizeof(int), true);
	if ((len && (!in || !out)) || !key || !ivec || !num_p)
		return 0;
	int num = 0;
	memcpy(&num, num_p, sizeof(num));
	void (*fn)(const void *, void *, size_t, const void *, void *, int *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(in, out, len, key, ivec, &num, (int)f->ctx->x[6]);
	memcpy(num_p, &num, sizeof(num));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

uint64_t c64_thunk_aes_ofb128(c64_native_frame *f, void *host_sym) {
	size_t len = (size_t)f->ctx->x[2];
	const void *in = len ? c64_thunk_g2h(f, f->ctx->x[0], len, false) : nullptr;
	void *out = len ? c64_thunk_g2h(f, f->ctx->x[1], len, true) : nullptr;
	const void *key = c64_thunk_g2h(f, f->ctx->x[3], C64_AES_KEY_BYTES, false);
	void *ivec = c64_thunk_g2h(f, f->ctx->x[4], 16, true);
	void *num_p = c64_thunk_g2h(f, f->ctx->x[5], sizeof(int), true);
	if ((len && (!in || !out)) || !key || !ivec || !num_p)
		return 0;
	int num = 0;
	memcpy(&num, num_p, sizeof(num));
	void (*fn)(const void *, void *, size_t, const void *, void *, int *);
	memcpy(&fn, &host_sym, sizeof(fn));
	fn(in, out, len, key, ivec, &num);
	memcpy(num_p, &num, sizeof(num));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	return 1;
}

uint64_t c64_thunk_rand_bytes(c64_native_frame *f, void *host_sym) {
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

static bool crypto_copy_cstr(c64_native_frame *f, uint64_t addr, char *dst, size_t cap) {
	if (!addr || !cap)
		return false;
	for (size_t i = 0; i < cap; ++i) {
		const char *p = c64_thunk_g2h(f, addr + i, 1, false);
		if (!p)
			return false;
		dst[i] = *p;
		if (!dst[i])
			return true;
	}
	return false;
}

uint64_t c64_thunk_evp_q_digest(c64_native_frame *f, void *host_sym) {
	/* int EVP_Q_digest(OSSL_LIB_CTX *libctx, const char *name, const char *propq,
		const void *data, size_t datalen, unsigned char *md, size_t *mdlen). */
	if (f->ctx->x[0] || f->ctx->x[2]) /* custom OSSL_LIB_CTX or propq -> guest */
		return 0;
	char name[64];
	if (!crypto_copy_cstr(f, f->ctx->x[1], name, sizeof(name)))
		return 0;
	size_t datalen = (size_t)f->ctx->x[4];
	const void *data = datalen ? c64_thunk_g2h(f, f->ctx->x[3], datalen, false) : nullptr;
	if (datalen && !data)
		return 0;
	void *md = c64_thunk_g2h(f, f->ctx->x[5], 64, true);
	if (!md)
		return 0;
	void *mdlen_p = f->ctx->x[6] ? c64_thunk_g2h(f, f->ctx->x[6], sizeof(size_t), true) : nullptr;
	if (f->ctx->x[6] && !mdlen_p)
		return 0;
	size_t mdlen = 0;
	int (*fn)(void *, const char *, const char *, const void *, size_t, unsigned char *, size_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(nullptr, name, nullptr, data, datalen, (unsigned char *)md,
				mdlen_p ? &mdlen : nullptr);
	if (rc && mdlen_p)
		memcpy(mdlen_p, &mdlen, sizeof(mdlen));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

uint64_t c64_thunk_pbkdf2_hmac_sha1(c64_native_frame *f, void *host_sym) {
	/* int PKCS5_PBKDF2_HMAC_SHA1(const char *pass, int passlen,
		const unsigned char *salt, int saltlen, int iter, int keylen, unsigned char *out). */
	uint64_t pass_g = f->ctx->x[0];
	int passlen = (int)f->ctx->x[1];
	uint64_t salt_g = f->ctx->x[2];
	int saltlen = (int)f->ctx->x[3];
	int iter = (int)f->ctx->x[4];
	int keylen = (int)f->ctx->x[5];
	uint64_t out_g = f->ctx->x[6];
	if (saltlen < 0 || keylen < 0 || iter <= 0 || passlen < -1)
		return 0;
	size_t plen = 0;
	if (pass_g) {
		if (passlen == -1) {
			while (plen < 4096u) {
				const char *ch = c64_thunk_g2h(f, pass_g + plen, 1, false);
				if (!ch)
					return 0;
				if (!*ch)
					break;
				++plen;
			}
			if (plen >= 4096u)
				return 0;
			passlen = (int)plen;
		} else {
			plen = (size_t)passlen;
		}
	} else if (passlen > 0) {
		return 0;
	}
	const void *pass = (pass_g && plen) ? c64_thunk_g2h(f, pass_g, plen, false) : nullptr;
	if (pass_g && plen && !pass)
		return 0;
	const void *salt = (salt_g && saltlen) ? c64_thunk_g2h(f, salt_g, (size_t)saltlen, false)
											: nullptr;
	if (salt_g && saltlen && !salt)
		return 0;
	void *out = keylen ? c64_thunk_g2h(f, out_g, (size_t)keylen, true) : nullptr;
	if (keylen && !out)
		return 0;
	static const char empty = 0;
	int (*fn)(const char *, int, const unsigned char *, int, int, int, unsigned char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(pass ? (const char *)pass : (pass_g ? &empty : nullptr), passlen,
				(const unsigned char *)(salt ? salt : (salt_g ? (const void *)&empty : nullptr)),
				saltlen, iter, keylen, (unsigned char *)out);
	if (keylen && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

uint64_t c64_thunk_evp_encode_block(c64_native_frame *f, void *host_sym) {
	int dlen = (int)f->ctx->x[2];
	if (dlen < 0 || dlen > (INT_MAX - 2) / 4 * 3)
		return 0;
	size_t out_len = ((size_t)dlen + 2u) / 3u * 4u + 1u;
	void *dst = c64_thunk_g2h(f, f->ctx->x[0], out_len, true);
	const void *src = dlen ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)dlen, false) : nullptr;
	if (!dst || (dlen && !src))
		return 0;
	static const unsigned char empty = 0;
	int (*fn)(unsigned char *, const unsigned char *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((unsigned char *)dst, src ? (const unsigned char *)src : &empty, dlen);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

uint64_t c64_thunk_evp_decode_block(c64_native_frame *f, void *host_sym) {
	int n = (int)f->ctx->x[2];
	if (n < 0)
		return 0;
	size_t out_len = (size_t)(n / 4) * 3u;
	void *dst = out_len ? c64_thunk_g2h(f, f->ctx->x[0], out_len, true) : nullptr;
	const void *src = n ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)n, false) : nullptr;
	if ((out_len && !dst) || (n && !src))
		return 0;
	static const unsigned char empty = 0;
	int (*fn)(unsigned char *, const unsigned char *, int);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((unsigned char *)(dst ? dst : (void *)(uintptr_t)&empty),
				src ? (const unsigned char *)src : &empty, n);
	if (out_len && f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}
