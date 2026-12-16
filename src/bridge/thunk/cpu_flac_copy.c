#include "bridge/thunk/thunk_flac.h"

/* FLAC's unions contain pointers and unused storage. Build the active
	variant field by field, including arrays reached through a second pointer.
	All offsets below are LP64 offsets relative to the enclosing structure. */
typedef struct {
	media_buffer *buffer;
	size_t used;
} flac_copy;

static uint32_t read_u32(const uint8_t *p) {
	uint32_t value;
	memcpy(&value, p, sizeof(value));
	return value;
}

static const uint8_t *read_ptr(const uint8_t *p) {
	const uint8_t *value;
	memcpy(&value, p, sizeof(value));
	return value;
}

static uint8_t *reserve(flac_copy *c, uint8_t *field, size_t bytes) {
	size_t padded = (bytes + 7) & ~(size_t)7;
	if (!bytes || padded < bytes || padded > c->buffer->size - c->used)
		return nullptr;
	uint64_t va = c->buffer->va + c->used;
	memcpy(field, &va, 8);
	uint8_t *p = c->buffer->base + c->used;
	c->used += padded;
	memset(p, 0, padded);
	return p;
}

static bool put_array(flac_copy *c, uint8_t *field, const void *src, size_t bytes) {
	if (!bytes || !src)
		return true;
	uint8_t *p = reserve(c, field, bytes);
	if (!p)
		return false;
	memcpy(p, src, bytes);
	return true;
}

/* FLAC 1.3 has int32 warmups. FLAC 1.4 widened them to int64 for 32-bit
	audio, moving the residual pointer and the trailing wasted_bits field. */
enum { OLD_SUB = 320, NEW_SUB = 448, OLD_FRAME = 2608, NEW_FRAME = 3632 };
static_assert(sizeof(flac_header) + 8 * NEW_SUB + 8 == NEW_FRAME);
static_assert(sizeof(flac_header) + 8 * OLD_SUB + 8 == OLD_FRAME);

static bool copy_subframe(flac_copy *c, uint8_t *dst, const uint8_t *src, bool old, unsigned n) {
	unsigned type = read_u32(src);
	size_t wasted = (old ? OLD_SUB : NEW_SUB) - 8u;
	memcpy(dst, src, 4);
	memcpy(dst + wasted, src + wasted, 4);
	if (!type) {
		memcpy(dst + 8, src + 8, old ? 4 : 8);
		return true;
	}
	if (type == 1) {
		bool wide = !old && read_u32(src + 16) == 1;
		if (!old)
			memcpy(dst + 16, src + 16, 4);
		return put_array(c, dst + 8, read_ptr(src + 8), (size_t)n * (wide ? 8u : 4u));
	}
	bool lpc = type == 3;
	unsigned order = read_u32(src + 32);
	unsigned partition = read_u32(src + 16);
	if ((!lpc && type != 2) || order > (lpc ? 32u : 4u) || order > n || partition > 15)
		return false;
	memcpy(dst + 8, src + 8, 4);
	memcpy(dst + 16, src + 16, 4);
	const uint8_t *rice = read_ptr(src + 24);
	if (rice) {
		uint8_t *contents = reserve(c, dst + 24, 24);
		size_t bytes = (size_t)4 << partition;
		if (!contents || !put_array(c, contents, read_ptr(rice), bytes) ||
			!put_array(c, contents + 8, read_ptr(rice + 8), bytes))
			return false;
		memcpy(contents + 16, &partition, 4);
	}
	memcpy(dst + 32, src + 32, lpc ? 12u + 4u * order : 4u);
	size_t warmup = lpc ? (old ? 172u : 176u) : (old ? 36u : 40u);
	size_t residual = lpc ? (old ? 304u : 432u) : (old ? 56u : 72u);
	memcpy(dst + warmup, src + warmup, order * (old ? 4u : 8u));
	return put_array(c, dst + residual, read_ptr(src + residual), (size_t)(n - order) * 4);
}

bool c64_flac_copy_frame(c64_vm *vm, media_buffer *b, bool legacy, const flac_header *header,
						const int32_t *const *pcm, uint64_t *planes) {
	unsigned n = header->blocksize, channels = header->channels;
	if (!channels || channels > 8 || !n || n > 65535)
		return false;
	size_t frame = legacy ? OLD_FRAME : NEW_FRAME;
	size_t stride = legacy ? OLD_SUB : NEW_SUB;
	/* PCM + residuals + up to one pair of Rice parameters per sample. */
	size_t total = frame + 64 + channels * (64u + 16u * n);
	if (b->size < total && !c64_media_map(vm, b, total, true))
		return false;
	flac_copy c = {b, frame + 64};
	memset(b->base, 0, c.used);
	const uint8_t *src = (const uint8_t *)header;
	memcpy(b->base, src, 24);
	memcpy(b->base + 24, src + 24, header->number_type ? 8 : 4);
	b->base[32] = header->crc;
	memcpy(b->base + frame - 8, src + frame - 8, 2);
	for (unsigned i = 0; i < channels; ++i) {
		size_t off = sizeof(*header) + i * stride;
		if (!copy_subframe(&c, b->base + off, src + off, legacy, n) ||
			!put_array(&c, b->base + frame + 8 * i, pcm[i], (size_t)n * 4))
			return false;
	}
	*planes = b->va + frame;
	return true;
}

static bool copy_comment(flac_copy *c, uint8_t *dst, const uint8_t *src) {
	uint32_t n = read_u32(src);
	memcpy(dst, src, 4);
	const uint8_t *str = read_ptr(src + 8);
	if (!str)
		return !n;
	uint8_t *copy = reserve(c, dst + 8, (size_t)n + 1);
	if (!copy)
		return false;
	memcpy(copy, str, n);
	return true;
}

static bool copy_cues(flac_copy *c, uint8_t *dst, const uint8_t *src) {
	memcpy(dst, src, 129);
	memcpy(dst + 136, src + 136, 16);
	unsigned count = read_u32(src + 148);
	if (!count)
		return true;
	const uint8_t *tracks = read_ptr(src + 152);
	uint8_t *out = reserve(c, dst + 152, (size_t)count * 32);
	if (!tracks || !out)
		return false;
	for (unsigned i = 0; i < count; ++i, tracks += 32, out += 32) {
		memcpy(out, tracks, 24);
		if (!put_array(c, out + 24, read_ptr(tracks + 24), (size_t)tracks[23] * 16))
			return false;
	}
	return true;
}

bool c64_flac_copy_metadata(c64_vm *vm, media_buffer *b, const void *metadata) {
	const uint8_t *src = metadata;
	unsigned type = read_u32(src), len = read_u32(src + 8);
	/* A four-byte empty Vorbis entry expands to a 16-byte descriptor
		and an aligned terminator. Other metadata expands less. */
	size_t total = 256 + 6 * (size_t)len;
	if (len > 0xffffff || (b->size < total && !c64_media_map(vm, b, total, true)))
		return false;
	flac_copy c = {b, 176};
	memset(b->base, 0, c.used);
	memcpy(b->base, src, 12);
	src += 16;
	uint8_t *dst = b->base + 16;
	switch (type) {
	case 0: /* STREAMINFO */
		memcpy(dst, src, 28);
		memcpy(dst + 32, src + 32, 24);
		return true;
	case 1: /* PADDING */
		return true;
	case 2: /* APPLICATION */
		memcpy(dst, src, 4);
		return len >= 4 && put_array(&c, dst + 8, read_ptr(src + 8), len - 4);
	case 3: /* SEEKTABLE */
		memcpy(dst, src, 4);
		return put_array(&c, dst + 8, read_ptr(src + 8), (size_t)read_u32(src) * 24);
	case 4: { /* VORBIS_COMMENT */
		if (!copy_comment(&c, dst, src))
			return false;
		unsigned count = read_u32(src + 16);
		memcpy(dst + 16, src + 16, 4);
		if (!count)
			return true;
		const uint8_t *entries = read_ptr(src + 24);
		uint8_t *out = reserve(&c, dst + 24, (size_t)count * 16);
		if (!entries || !out)
			return false;
		for (unsigned i = 0; i < count; ++i)
			if (!copy_comment(&c, out + i * 16, entries + i * 16))
				return false;
		return true;
	}
	case 5: /* CUESHEET */
		return copy_cues(&c, dst, src);
	case 6: /* PICTURE */
		memcpy(dst, src, 4);
		memcpy(dst + 24, src + 24, 20);
		for (unsigned off = 8; off <= 16; off += 8) {
			const uint8_t *str = read_ptr(src + off);
			if (str && !put_array(&c, dst + off, str, strlen((const char *)str) + 1))
				return false;
		}
		return put_array(&c, dst + 48, read_ptr(src + 48), read_u32(src + 40));
	default:
		return put_array(&c, dst, read_ptr(src), len);
	}
}
