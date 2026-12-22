#include "bridge/thunk/host_thunk.h"
#include "bridge/thunk/thunk_cpu_internal.h"
#include "runtime/state/session.h"
#include <pthread.h>
#include <string.h>

/* --- Tier 3: Stateless Compression, Image & Math Wrappers --- */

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

static uint64_t thunk_lzma_stream_buf_dec(c64_native_frame *f, void *host_sym) {
	if (f->ctx->x[2]) /* custom allocator -> defer to guest */
		return 0;
	uint64_t *memlimit_p = c64_thunk_g2h(f, f->ctx->x[0], sizeof(uint64_t), true);
	size_t *in_pos_p = c64_thunk_g2h(f, f->ctx->x[4], sizeof(size_t), true);
	size_t in_sz = (size_t)f->ctx->x[5];
	size_t *out_pos_p = c64_thunk_g2h(f, f->ctx->x[7], sizeof(size_t), true);
	size_t out_sz = (size_t)c64_thunk_read_arg(f, 8);
	const void *in_buf = in_sz ? c64_thunk_g2h(f, f->ctx->x[3], in_sz, false) : nullptr;
	void *out_buf = out_sz ? c64_thunk_g2h(f, f->ctx->x[6], out_sz, true) : nullptr;
	if (!memlimit_p || !in_pos_p || !out_pos_p || (in_sz && !in_buf) || (out_sz && !out_buf))
		return 0;
	uint64_t memlimit = 0;
	size_t in_pos = 0, out_pos = 0;
	memcpy(&memlimit, memlimit_p, sizeof(memlimit));
	memcpy(&in_pos, in_pos_p, sizeof(in_pos));
	memcpy(&out_pos, out_pos_p, sizeof(out_pos));
	int (*fn)(uint64_t *, uint32_t, const void *, const uint8_t *, size_t *, size_t, uint8_t *,
			size_t *, size_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn(&memlimit, (uint32_t)f->ctx->x[1], nullptr, (const uint8_t *)in_buf, &in_pos,
				in_sz, (uint8_t *)out_buf, &out_pos, out_sz);
	memcpy(memlimit_p, &memlimit, sizeof(memlimit));
	memcpy(in_pos_p, &in_pos, sizeof(in_pos));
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
	void *dlen_p = c64_thunk_g2h(f, f->ctx->x[1], sizeof(unsigned long), true);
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

static uint64_t thunk_zlib_uncompress2(c64_native_frame *f, void *host_sym) {
	void *dlen_p = c64_thunk_g2h(f, f->ctx->x[1], sizeof(unsigned long), true);
	void *slen_p = c64_thunk_g2h(f, f->ctx->x[3], sizeof(unsigned long), true);
	if (!dlen_p || !slen_p)
		return 0;
	unsigned long dlen = 0, slen = 0;
	memcpy(&dlen, dlen_p, sizeof(dlen));
	memcpy(&slen, slen_p, sizeof(slen));
	void *dst = dlen ? c64_thunk_g2h(f, f->ctx->x[0], dlen, true) : nullptr;
	const void *src = slen ? c64_thunk_g2h(f, f->ctx->x[2], slen, false) : nullptr;
	if ((dlen && !dst) || (slen && !src))
		return 0;
	int (*fn)(unsigned char *, unsigned long *, const unsigned char *, unsigned long *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int rc = fn((unsigned char *)dst, &dlen, (const unsigned char *)src, &slen);
	memcpy(dlen_p, &dlen, sizeof(dlen));
	memcpy(slen_p, &slen, sizeof(slen));
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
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
	{"zlibCompileFlags", "l:", nullptr, false},
	{"zError", "s:i", nullptr, false},
	{"crc32", nullptr, thunk_zlib_crc_u32, false},
	{"crc32_z", nullptr, thunk_zlib_crc_z, false},
	{"adler32", nullptr, thunk_zlib_crc_u32, false},
	{"adler32_z", nullptr, thunk_zlib_crc_z, false},
	{"crc32_combine", "l:lll", nullptr, false},
	{"crc32_combine64", "l:lll", nullptr, false},
	{"crc32_combine_gen", "l:l", nullptr, false},
	{"crc32_combine_gen64", "l:l", nullptr, false},
	{"crc32_combine_op", "l:lll", nullptr, false},
	{"adler32_combine", "l:lll", nullptr, false},
	{"adler32_combine64", "l:lll", nullptr, false},
	{"compressBound", "l:l", nullptr, false},
	{"compress", nullptr, thunk_zlib_buf4, false},
	{"compress2", nullptr, thunk_zlib_buf5, false},
	{"uncompress", nullptr, thunk_zlib_buf4, false},
	{"uncompress2", nullptr, thunk_zlib_uncompress2, false},
	{"deflateInit_", nullptr, c64_thunk_deflate_init, false},
	{"deflateInit2_", nullptr, c64_thunk_deflate_init2, false},
	{"deflate", nullptr, c64_thunk_deflate, false},
	{"deflateEnd", nullptr, c64_thunk_deflate_end, false},
	{"deflateReset", nullptr, c64_thunk_deflate_reset, false},
	{"deflateResetKeep", nullptr, c64_thunk_deflate_reset_keep, false},
	{"deflateBound", nullptr, c64_thunk_deflate_bound, false},
	{"deflateSetDictionary", nullptr, c64_thunk_deflate_set_dict, false},
	{"deflateGetDictionary", nullptr, c64_thunk_deflate_get_dict, false},
	{"deflateCopy", nullptr, c64_thunk_deflate_copy, false},
	{"deflateTune", nullptr, c64_thunk_deflate_tune, false},
	{"deflateParams", nullptr, c64_thunk_deflate_params, false},
	{"deflatePrime", nullptr, c64_thunk_deflate_prime, false},
	{"deflatePending", nullptr, c64_thunk_deflate_pending, false},
	{"inflateInit_", nullptr, c64_thunk_inflate_init, false},
	{"inflateInit2_", nullptr, c64_thunk_inflate_init2, false},
	{"inflate", nullptr, c64_thunk_inflate, false},
	{"inflateEnd", nullptr, c64_thunk_inflate_end, false},
	{"inflateReset", nullptr, c64_thunk_inflate_reset, false},
	{"inflateResetKeep", nullptr, c64_thunk_inflate_reset_keep, false},
	{"inflateReset2", nullptr, c64_thunk_inflate_reset2, false},
	{"inflateSetDictionary", nullptr, c64_thunk_inflate_set_dict, false},
	{"inflateGetDictionary", nullptr, c64_thunk_inflate_get_dict, false},
	{"inflateCopy", nullptr, c64_thunk_inflate_copy, false},
	{"inflatePrime", nullptr, c64_thunk_inflate_prime, false},
	{"inflateMark", nullptr, c64_thunk_inflate_mark, false},
	{"inflateValidate", nullptr, c64_thunk_inflate_validate, false},
	{"inflateCodesUsed", nullptr, c64_thunk_inflate_codes_used, false},
	{"inflateSync", nullptr, c64_thunk_inflate_sync, false},
	{"inflateSyncPoint", nullptr, c64_thunk_inflate_sync_point, false},
};

static const char *const libzstd_names[] = {"libzstd.so.1", "libzstd.so", nullptr};
static const c64_host_sym_desc libzstd_syms[] = {
	{"ZSTD_versionNumber", "u:", nullptr, false},
	{"ZSTD_versionString", "s:", nullptr, false},
	{"ZSTD_isError", "u:l", nullptr, false},
	{"ZSTD_getErrorName", "s:l", nullptr, false},
	{"ZSTD_getErrorCode", "u:l", nullptr, false},
	{"ZSTD_getErrorString", "s:u", nullptr, false},
	{"ZSTD_isFrame", "u:pl", nullptr, false},
	{"ZSTD_compressBound", "l:l", nullptr, false},
	{"ZSTD_getFrameContentSize", "l:pl", nullptr, false},
	{"ZSTD_getDecompressedSize", "l:pl", nullptr, false},
	{"ZSTD_findFrameCompressedSize", "l:pl", nullptr, false},
	{"ZSTD_minCLevel", "i:", nullptr, false},
	{"ZSTD_maxCLevel", "i:", nullptr, false},
	{"ZSTD_defaultCLevel", "i:", nullptr, false},
	{"ZSTD_compress", nullptr, thunk_zstd_comp, false},
	{"ZSTD_decompress", nullptr, thunk_zstd_decomp, false},
	{"ZSTD_createCCtx", nullptr, c64_thunk_zstd_create_c, false},
	{"ZSTD_freeCCtx", nullptr, c64_thunk_zstd_free_c, false},
	{"ZSTD_createDCtx", nullptr, c64_thunk_zstd_create_d, false},
	{"ZSTD_freeDCtx", nullptr, c64_thunk_zstd_free_d, false},
	{"ZSTD_createCStream", nullptr, c64_thunk_zstd_create_c, false},
	{"ZSTD_freeCStream", nullptr, c64_thunk_zstd_free_c, false},
	{"ZSTD_createDStream", nullptr, c64_thunk_zstd_create_d, false},
	{"ZSTD_freeDStream", nullptr, c64_thunk_zstd_free_d, false},
	{"ZSTD_initCStream", nullptr, c64_thunk_zstd_init_c, false},
	{"ZSTD_initDStream", nullptr, c64_thunk_zstd_init_d, false},
	{"ZSTD_resetCStream", nullptr, c64_thunk_zstd_pledge, false},
	{"ZSTD_resetDStream", nullptr, c64_thunk_zstd_init_d, false},
	{"ZSTD_CCtx_reset", nullptr, c64_thunk_zstd_reset_c, false},
	{"ZSTD_DCtx_reset", nullptr, c64_thunk_zstd_reset_d, false},
	{"ZSTD_CCtx_setParameter", nullptr, c64_thunk_zstd_set_c, false},
	{"ZSTD_CCtx_getParameter", nullptr, c64_thunk_zstd_get_c, false},
	{"ZSTD_CCtx_setPledgedSrcSize", nullptr, c64_thunk_zstd_pledge, false},
	{"ZSTD_DCtx_setParameter", nullptr, c64_thunk_zstd_set_d, false},
	{"ZSTD_DCtx_getParameter", nullptr, c64_thunk_zstd_get_d, false},
	{"ZSTD_CCtx_loadDictionary", nullptr, c64_thunk_zstd_dict_c, false},
	{"ZSTD_DCtx_loadDictionary", nullptr, c64_thunk_zstd_dict_d, false},
	{"ZSTD_compressCCtx", nullptr, c64_thunk_zstd_compress, false},
	{"ZSTD_compress2", nullptr, c64_thunk_zstd_compress2, false},
	{"ZSTD_decompressDCtx", nullptr, c64_thunk_zstd_decompress, false},
	{"ZSTD_compressStream", nullptr, c64_thunk_zstd_stream_c, false},
	{"ZSTD_compressStream2", nullptr, c64_thunk_zstd_stream2, false},
	{"ZSTD_flushStream", nullptr, c64_thunk_zstd_drain, false},
	{"ZSTD_endStream", nullptr, c64_thunk_zstd_drain, false},
	{"ZSTD_decompressStream", nullptr, c64_thunk_zstd_stream_d, false},
	{"ZSTD_CStreamInSize", "l:", nullptr, false},
	{"ZSTD_CStreamOutSize", "l:", nullptr, false},
	{"ZSTD_DStreamInSize", "l:", nullptr, false},
	{"ZSTD_DStreamOutSize", "l:", nullptr, false},
	{"ZSTD_sizeof_CCtx", nullptr, c64_thunk_zstd_sizeof_c, false},
	{"ZSTD_sizeof_DCtx", nullptr, c64_thunk_zstd_sizeof_d, false},
};

static const char *const libcrypto_names[] = {"libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so",
											nullptr};
static const c64_host_sym_desc libcrypto_syms[] = {
	{"MD5", nullptr, c64_thunk_md5, false},
	{"MD5_Init", nullptr, c64_thunk_md5_init, false},
	{"MD5_Update", nullptr, c64_thunk_md5_update, false},
	{"MD5_Final", nullptr, c64_thunk_md5_final, false},
	{"MD5_Transform", nullptr, c64_thunk_md5_transform, false},
	{"SHA1", nullptr, c64_thunk_sha1, false},
	{"SHA1_Init", nullptr, c64_thunk_sha1_init, false},
	{"SHA1_Update", nullptr, c64_thunk_sha1_update, false},
	{"SHA1_Final", nullptr, c64_thunk_sha1_final, false},
	{"SHA1_Transform", nullptr, c64_thunk_sha1_transform, false},
	{"SHA224", nullptr, c64_thunk_sha224, false},
	{"SHA224_Init", nullptr, c64_thunk_sha256_init, false},
	{"SHA224_Update", nullptr, c64_thunk_sha256_update, false},
	{"SHA224_Final", nullptr, c64_thunk_sha224_final, false},
	{"SHA256", nullptr, c64_thunk_sha256, false},
	{"SHA256_Init", nullptr, c64_thunk_sha256_init, false},
	{"SHA256_Update", nullptr, c64_thunk_sha256_update, false},
	{"SHA256_Final", nullptr, c64_thunk_sha256_final, false},
	{"SHA256_Transform", nullptr, c64_thunk_sha256_transform, false},
	{"SHA384", nullptr, c64_thunk_sha384, false},
	{"SHA384_Init", nullptr, c64_thunk_sha512_init, false},
	{"SHA384_Update", nullptr, c64_thunk_sha512_update, false},
	{"SHA384_Final", nullptr, c64_thunk_sha384_final, false},
	{"SHA512", nullptr, c64_thunk_sha512, false},
	{"SHA512_Init", nullptr, c64_thunk_sha512_init, false},
	{"SHA512_Update", nullptr, c64_thunk_sha512_update, false},
	{"SHA512_Final", nullptr, c64_thunk_sha512_final, false},
	{"SHA512_Transform", nullptr, c64_thunk_sha512_transform, false},
	{"EVP_Q_digest", nullptr, c64_thunk_evp_q_digest, false},
	{"PKCS5_PBKDF2_HMAC_SHA1", nullptr, c64_thunk_pbkdf2_hmac_sha1, false},
	{"EVP_EncodeBlock", nullptr, c64_thunk_evp_encode_block, false},
	{"EVP_DecodeBlock", nullptr, c64_thunk_evp_decode_block, false},
	{"CRYPTO_memcmp", "i:ppl", nullptr, false},
	{"RAND_bytes", nullptr, c64_thunk_rand_bytes, false},
	{"RAND_priv_bytes", nullptr, c64_thunk_rand_bytes, false},
	{"RAND_pseudo_bytes", nullptr, c64_thunk_rand_bytes, false},
	{"AES_set_encrypt_key", nullptr, c64_thunk_aes_set_key, false},
	{"AES_set_decrypt_key", nullptr, c64_thunk_aes_set_key, false},
	{"AES_encrypt", nullptr, c64_thunk_aes_block, false},
	{"AES_decrypt", nullptr, c64_thunk_aes_block, false},
	{"AES_ecb_encrypt", nullptr, c64_thunk_aes_ecb, false},
	{"AES_cbc_encrypt", nullptr, c64_thunk_aes_cbc, false},
	{"AES_cfb128_encrypt", nullptr, c64_thunk_aes_cfb128, false},
	{"AES_ofb128_encrypt", nullptr, c64_thunk_aes_ofb128, false},
};

static const char *const libpixman_names[] = {"libpixman-1.so.0", "libpixman-1.so", nullptr};
static const c64_host_sym_desc libpixman_syms[] = {
	{"pixman_blt", nullptr, thunk_pixman_blt, false},
	{"pixman_fill", nullptr, thunk_pixman_fill, false},
	{"pixman_transform_init_identity", "v:w", nullptr, false},
	{"pixman_transform_init_translate", "v:wii", nullptr, false},
	{"pixman_transform_init_scale", "v:wii", nullptr, false},
	{"pixman_transform_init_rotate", "v:wii", nullptr, false},
	{"pixman_transform_translate", "i:wwii", nullptr, false},
	{"pixman_transform_scale", "i:wwii", nullptr, false},
	{"pixman_transform_rotate", "i:wwii", nullptr, false},
	{"pixman_transform_is_identity", "i:p", nullptr, false},
	{"pixman_transform_is_scale", "i:p", nullptr, false},
	{"pixman_transform_is_int_translate", "i:p", nullptr, false},
	{"pixman_transform_is_inverse", "i:pp", nullptr, false},
	{"pixman_transform_bounds", "i:pw", nullptr, false},
	{"pixman_transform_point_3d", "i:pw", nullptr, false},
	{"pixman_transform_point", "i:pw", nullptr, false},
	{"pixman_transform_point_31_16", "i:ppw", nullptr, false},
	{"pixman_transform_point_31_16_3d", "v:ppw", nullptr, false},
	{"pixman_transform_point_31_16_affine", "v:ppw", nullptr, false},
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
	{"FT_RoundFix", "l:l", nullptr, false},
	{"FT_CeilFix", "l:l", nullptr, false},
	{"FT_FloorFix", "l:l", nullptr, false},
	{"FT_SqrtFixed", "i:i", nullptr, false},
	{"FT_Sin", "l:l", nullptr, false},
	{"FT_Cos", "l:l", nullptr, false},
	{"FT_Tan", "l:l", nullptr, false},
	{"FT_Atan2", "l:ll", nullptr, false},
	{"FT_Angle_Diff", "l:ll", nullptr, false},
	{"FT_Vector_Length", "l:p", nullptr, false},
	{"FT_Vector_Unit", "v:wl", nullptr, false},
	{"FT_Vector_Rotate", "v:wl", nullptr, false},
	{"FT_Vector_From_Polar", "v:wll", nullptr, false},
	{"FT_Vector_Polarize", "v:pww", nullptr, false},
	{"FT_Vector_Transform", "v:wp", nullptr, false},
	{"FT_Matrix_Multiply", "v:pw", nullptr, false},
	{"FT_Matrix_Invert", "i:w", nullptr, false},
};

static const char *const libpng_names[] = {"libpng16.so.16", "libpng.so", nullptr};
static const c64_host_sym_desc libpng_syms[] = {
	{"png_access_version_number", "u:", nullptr, false},
	{"png_sig_cmp", "i:pll", nullptr, false},
	{"png_get_header_ver", "s:l", nullptr, false},
	{"png_image_begin_read_from_memory", "i:wpl", nullptr, true},
	{"png_image_finish_read", "i:wpwiw", nullptr, true},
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
	{"lzma_stream_buffer_decode", nullptr, thunk_lzma_stream_buf_dec, false},
	{"lzma_easy_encoder", nullptr, c64_thunk_lzma_easy_encoder, false},
	{"lzma_alone_encoder", nullptr, c64_thunk_lzma_alone_encoder, false},
	{"lzma_auto_decoder", nullptr, c64_thunk_lzma_decoder, false},
	{"lzma_stream_decoder", nullptr, c64_thunk_lzma_decoder, false},
	{"lzma_alone_decoder", nullptr, c64_thunk_lzma_alone_decoder, false},
	{"lzma_code", nullptr, c64_thunk_lzma_code, false},
	{"lzma_end", nullptr, c64_thunk_lzma_end, false},
	{"lzma_get_progress", nullptr, c64_thunk_lzma_progress, false},
	{"lzma_memusage", nullptr, c64_thunk_lzma_mem_query, false},
	{"lzma_memlimit_get", nullptr, c64_thunk_lzma_mem_query, false},
	{"lzma_memlimit_set", nullptr, c64_thunk_lzma_memlimit_set, false},
	{"lzma_get_check", nullptr, c64_thunk_lzma_get_check, false},
};

static const char *const libbz2_names[] = {"libbz2.so.1.0", "libbz2.so.1", "libbz2.so", nullptr};
static const c64_host_sym_desc libbz2_syms[] = {
	{"BZ2_bzlibVersion", "s:", nullptr, false},
	{"BZ2_bzBuffToBuffCompress", nullptr, thunk_bz2_comp, false},
	{"BZ2_bzBuffToBuffDecompress", nullptr, thunk_bz2_decomp, false},
	{"BZ2_bzCompressInit", nullptr, c64_thunk_bz2_compress_init, false},
	{"BZ2_bzCompress", nullptr, c64_thunk_bz2_compress, false},
	{"BZ2_bzCompressEnd", nullptr, c64_thunk_bz2_compress_end, false},
	{"BZ2_bzDecompressInit", nullptr, c64_thunk_bz2_decompress_init, false},
	{"BZ2_bzDecompress", nullptr, c64_thunk_bz2_decompress, false},
	{"BZ2_bzDecompressEnd", nullptr, c64_thunk_bz2_decompress_end, false},
};

static const char *const libwebp_names[] = {"libwebp.so.7", "libwebp.so.6", "libwebp.so", nullptr};
static const char *const libwebpdec_names[] = {"libwebpdecoder.so.3", "libwebpdecoder.so",
											"libwebp.so.7", "libwebp.so.6", "libwebp.so", nullptr};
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

static uint64_t thunk_gfortran_ieee_entry(c64_native_frame *f, void *sym) {
	(void)sym;
	uint64_t dst = f->ctx->x[0];
	if (!dst || (f->ctx->fpcr & 0x9f00u) != 0)
		return 0;
	uint32_t env[2] = {f->ctx->fpcr, f->ctx->fpsr};
	if (c64_vm_write(f->vm, dst, env, sizeof(env), nullptr) != C64_OK)
		return 0;
	f->ctx->fpsr &= ~UINT32_C(0x1f);
	return 1;
}

static uint64_t thunk_gfortran_ieee_exit(c64_native_frame *f, void *sym) {
	(void)sym;
	uint64_t src = f->ctx->x[0];
	if (!src || (f->ctx->fpcr & 0x9f00u) != 0)
		return 0;
	uint32_t env[2] = {0, 0};
	if (c64_vm_read(f->vm, src, env, sizeof(env), nullptr) != C64_OK)
		return 0;
	if ((env[0] & 0x9f00u) != 0)
		return 0;
	if (f->ctx->fpcr != env[0]) {
		f->ctx->fpcr = env[0];
		++f->ctx->fp_mode_epoch;
	}
	f->ctx->fpsr = env[1] | (f->ctx->fpsr & UINT32_C(0x1f));
	return 1;
}

static const char *const gfortran_names[] = {"", nullptr};
static const c64_host_sym_desc libgfortran_syms[] = {
	{"_gfortran_ieee_procedure_entry", nullptr, thunk_gfortran_ieee_entry, false},
	{"_gfortran_ieee_procedure_exit", nullptr, thunk_gfortran_ieee_exit, false},
};

static const c64_host_lib_desc base_libs[] = {
	{"libgfortran.so", gfortran_names, libgfortran_syms,
	sizeof(libgfortran_syms) / sizeof(*libgfortran_syms)},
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
	{"libwebpdecoder.so", libwebpdec_names, libwebp_syms,
	sizeof(libwebp_syms) / sizeof(*libwebp_syms)},
	{"libxxhash.so", libxxhash_names, libxxhash_syms,
	sizeof(libxxhash_syms) / sizeof(*libxxhash_syms)},
};

#define LIB_COUNT(a) (sizeof(a) / sizeof(*(a)))
static c64_host_lib_desc cpu_libs[LIB_COUNT(base_libs) + LIB_COUNT(c64_blas_libs) + LIB_COUNT(c64_fftw_libs)];

static void init_cpu_libs(void) {
	memcpy(cpu_libs, base_libs, sizeof(base_libs));
	memcpy(cpu_libs + LIB_COUNT(base_libs), c64_blas_libs, sizeof(c64_blas_libs));
	memcpy(cpu_libs + LIB_COUNT(base_libs) + LIB_COUNT(c64_blas_libs), c64_fftw_libs, sizeof(c64_fftw_libs));
}

const c64_host_lib_desc *c64_cpu_lib_descs(size_t *count) {
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, init_cpu_libs);
	if (count)
		*count = LIB_COUNT(cpu_libs);
	return cpu_libs;
}
