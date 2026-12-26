#include "test.h"
#include "bridge/thunk/host_thunk.h"
#include "runtime/state/session.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { STUB = 0x40000, STORAGE = 0x40000 };
typedef struct {
	c64_native_frame frame;
	uint64_t base, pc;
	uint8_t *mem;
	const char *soname;
} media_test;

/* Real AArch64 callbacks. The client data holds the next byte, stream end,
	next output sample, and diagnostic fields checked after decoding. */
static const uint32_t callbacks[] = {
	/* Encoder write: append x2 bytes from x1 to the cursor at [x5]. */
	[0] = 0xf94000a6, 0xb40000c2, 0x38401427, 0x380014c7, 0xf1000442, 0x54ffffa1,
	0xf90000a6, 0x52800000, 0xd65f03c0,
	/* Decoder read: copy min(*x2, end - cursor), update *x2, report EOS. */
	[16] = 0xa9401464, 0xf9400046, 0xcb0400a5, 0xeb0600bf, 0x9a8630a5, 0xf9000045,
	0xb4000105, 0x38401487, 0x38001427, 0xf10004a5, 0x54ffffa1, 0xf9000064,
	0x52800000, 0xd65f03c0, 0x52800020, 0xd65f03c0,
	/* Decoder write: interleave frame->blocksize pairs from the two guest planes. */
	[32] = 0xa9020861, 0xb9400024, 0xa9401845, 0xf9400867, 0xb84044a8, 0xb84044c9,
	0x288124e8, 0x71000484, 0x54ffff81, 0xf9000867, 0x52800000, 0xd65f03c0,
	/* Metadata: record STREAMINFO.sample_rate. Error: set a flag. */
	[48] = 0xb9400024, 0x35000064, 0xb9402025, 0xb9003845, 0xd65f03c0,
	[56] = 0x52800024, 0xb9003044, 0xd65f03c0
};

static bool available(const char *soname) {
	/* Keep probed media DSOs mapped; unloading transitive C++ deps like libvpl
		triggers false LeakSanitizer reports when host_thunk reloads them. */
	return c64_dlopen(soname) != nullptr;
}

/* Exercise production SONAME selection, ELF registration, leaf classification,
	stack arguments, and dispatch, including reentrant calls on a real engine. */
static uint64_t dispatch(media_test *m, const char *name, const uint64_t args[11], bool expect) {
	uint8_t symbol[24] = {[4] = 2, [6] = 1};
	m->pc += 4;
	memcpy(symbol + 8, &m->pc, 8);
	c64_native_frame *f = &m->frame;
	bool registered = c64_host_thunk_register_elf(f->vm, m->soname, 0, m->pc, 4, symbol,
										sizeof(symbol), sizeof(symbol), name, strlen(name) + 1);
	if (!c64_test_check(registered, name, __FILE__, __LINE__))
		return 0;
	uint16_t kind = c64_vm_lookup_libc_thunk(f->vm, m->pc, nullptr);
	C64_CHECK(kind >= C64_THUNK_HOST_BASE);
	if (!strncmp(name, "FLAC__", 6) || !strncmp(name, "dav1d_", 6))
		C64_CHECK(!(kind & C64_THUNK_HOST_LEAF));
	memcpy(f->ctx->x, args, 8 * sizeof(*args));
	f->ctx->sp = m->base + STORAGE - 64;
	memcpy(m->mem + STORAGE - 64, args + 8, 3 * sizeof(*args));
	uint64_t ok = c64_host_thunk_dispatch(f, kind);
	c64_test_check(ok == (uint64_t)expect, name, __FILE__, __LINE__);
	return f->ctx->x[0];
}

#define CALL0(name) dispatch(m, name, (uint64_t[11]){0}, true)
#define CALL(name, ...) dispatch(m, name, (uint64_t[11]){__VA_ARGS__}, true)
#define MISS(name, ...) ((void)dispatch(m, name, (uint64_t[11]){__VA_ARGS__}, false))

static void test_scale(media_test *m) {
	uint64_t g = m->base;
	uint64_t *ptrs = (void *)m->mem;
	int *strides = (void *)(m->mem + 64);
	uint8_t *src = m->mem + 1024, *dst = m->mem + 2048;
	MISS("sws_getContext", 16, 4, 8, 16, 4, 8, 1, 1);
	uint64_t ctx = CALL("sws_getContext", 16, 4, 8, 16, 4, 8, 1);
	C64_REQUIRE(ctx);
	C64_REQUIRE(CALL("sws_getCachedContext", ctx, 16, 4, 8, 16, 4, 8, 1) == ctx);
	for (int i = 0; i < 64; ++i)
		src[i] = (uint8_t)i;
	ptrs[0] = g + 1024 + 48;
	ptrs[4] = g + 2048;
	strides[0] = -16;
	strides[4] = 16;
	c64_reservation *reservation = m->frame.reservation;
	reservation->size = 8;
	C64_REQUIRE(CALL("sws_scale", ctx, g, g + 64, 0, 4, g + 32, g + 80) == 4);
	C64_CHECK(!reservation->size);
	for (int i = 0; i < 4; ++i)
		C64_CHECK(!memcmp(dst + i * 16, src + (3 - i) * 16, 16));
	ptrs[0] = g + 1024;
	ptrs[4] = g + 2048 + 48;
	strides[0] = 16;
	strides[4] = -16;
	memset(dst, 0, 64);
	C64_REQUIRE(CALL("sws_scale", ctx, g, g + 64, 0, 4, g + 32, g + 80) == 4);
	C64_CHECK(!memcmp(dst, src + 48, 16));
	ptrs[4] = g;
	MISS("sws_scale", ctx, g, g + 64, 0, 4, g + 32, g + 80);
	/* PAL8, unlike GRAY8, requires the guest to supply a 1024-byte palette. */
	C64_REQUIRE(CALL("sws_getCachedContext", ctx, 16, 4, 11, 16, 4, 2, 2) == ctx);
	ptrs[4] = g + 2048;
	strides[4] = 48;
	MISS("sws_scale", ctx, g, g + 64, 0, 4, g + 32, g + 80);
	ptrs[1] = g + STORAGE - 512;
	MISS("sws_scale", ctx, g, g + 64, 0, 4, g + 32, g + 80);
	ptrs[1] = g + 4096;
	C64_REQUIRE(CALL("sws_scale", ctx, g, g + 64, 0, 4, g + 32, g + 80) == 4);
	uint64_t coeff = CALL("sws_getCoefficients", 1);
	C64_CHECK(c64_thunk_g2h(&m->frame, coeff, 16, false) != nullptr);
	C64_REQUIRE(CALL("sws_getCachedContext", ctx, 16, 4, 0, 16, 4, 2, 2) == ctx);
	C64_CHECK(CALL("sws_setColorspaceDetails", ctx, coeff, 0, coeff, 1, 0, 65536, 65536) == 0);
	C64_REQUIRE(CALL("sws_getColorspaceDetails", ctx, g + 96, g + 112, g + 104, g + 116,
					g + 120, g + 124, g + 128) == 0);
	C64_CHECK(c64_thunk_g2h(&m->frame, ptrs[12], 16, false));
	C64_CHECK(c64_thunk_g2h(&m->frame, ptrs[13], 16, false));
	C64_CHECK(strides[15] == 65536 && strides[16] == 65536);
	CALL("sws_freeContext", ctx);
	C64_CHECK(!c64_thunk_g2h(&m->frame, ptrs[12], 16, false));
	MISS("sws_freeContext", ctx);
}

static void sine_pcm(int16_t *pcm, unsigned frames) {
	for (unsigned i = 0; i < frames; ++i) {
		double phase = 6.283185307179586 * 440.0 * i / 48000.0;
		pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(12000 * sin(phase));
	}
}

static void test_resample(media_test *m) {
	uint64_t g = m->base;
	uint64_t *a = (void *)m->mem;
	a[0] = CALL0("swr_alloc");
	C64_REQUIRE(a[0]);
	a[1] = (UINT64_C(2) << 32) | 2;
	a[2] = 3;
	MISS("swr_alloc_set_opts2", g, g + 8, 3, 44100, g + 8, 1, 48000);
	a[1]--;
	a[3] = 1;
	MISS("swr_alloc_set_opts2", g, g + 8, 3, 44100, g + 8, 1, 48000);
	a[3] = 0;
	C64_REQUIRE(CALL("swr_alloc_set_opts2", g, g + 8, 3, 44100, g + 8, 1, 48000) == 0);
	uint64_t s = a[0];
	C64_REQUIRE(s && CALL("swr_init", s) == 0);
	C64_CHECK(CALL("swr_is_initialized", s) == 1);
	int16_t *pcm = (void *)(m->mem + 4096);
	float *out = (void *)(m->mem + 16384);
	sine_pcm(pcm, 960);
	a[4] = g + 4096;
	a[5] = g + STORAGE - 128;
	MISS("swr_convert", s, g + 40, 1024, g + 32, 960);
	a[5] = g + 16384;
	c64_reservation *reservation = m->frame.reservation;
	reservation->size = 4;
	uint64_t n = CALL("swr_convert", s, g + 40, 1024, g + 32, 960);
	C64_CHECK(!reservation->size);
	C64_REQUIRE(n > 800 && n <= 882);
	double power = 0;
	for (size_t i = 0; i < 2 * n; ++i)
		power += (double)out[i] * out[i];
	C64_CHECK(power > 40 && power < 200);
	C64_CHECK(CALL("swr_get_delay", s, 48000) > 0);
	C64_CHECK(n + CALL("swr_convert", s, g + 40, 1024, 0, 0) == 882);
	CALL("swr_free", g);
	C64_CHECK(a[0] == 0);
	MISS("swr_init", s);
	/* Leave one active context to the VM destruction hook. */
	if (available("libswresample.so.4") && !available("libswresample.so.5")) {
		s = CALL("swr_alloc_set_opts", 0, 3, 8, 44100, 3, 1, 48000);
		C64_REQUIRE(s && CALL("swr_init", s) == 0);
		a[6] = g + 24576;
		n = CALL("swr_convert", s, g + 40, 1024, g + 32, 960);
		C64_CHECK(n > 800 && n < 900 && !memcmp(out, m->mem + 24576, n * 4));
	}
}

static void test_opus(media_test *m) {
	uint64_t g = m->base;
	int *values = (void *)m->mem;
	int16_t *pcm = (void *)(m->mem + 4096), *out = (void *)(m->mem + 16384);
	sine_pcm(pcm, 960);
	uint64_t enc = CALL("opus_encoder_create", 48000, 2, 2049, g);
	C64_REQUIRE(enc && !values[0]);
	C64_CHECK(CALL("opus_encoder_ctl", enc, 4002, 128000) == 0);
	C64_CHECK(CALL("opus_encoder_ctl", enc, 4003, g) == 0 && values[0] == 128000);
	C64_CHECK(CALL("opus_encoder_ctl", enc, 4027, g + 4) == 0);
	MISS("opus_encoder_ctl", enc, 9999, g);
	MISS("opus_encode", enc, g + STORAGE - 64, 960, g + 8192, 4096);
	uint64_t len = CALL("opus_encode", enc, g + 4096, 960, g + 8192, 4096);
	C64_REQUIRE(len > 0 && len < 4096);
	C64_CHECK(CALL("opus_packet_get_nb_samples", g + 8192, len, 48000) == 960);
	C64_CHECK(CALL("opus_packet_get_nb_channels", g + 8192) == 2);
	C64_CHECK(CALL("opus_packet_get_nb_frames", g + 8192, len) == 1);
	C64_CHECK(CALL("opus_packet_get_samples_per_frame", g + 8192, 48000) == 960);
	uint64_t dec = CALL("opus_decoder_create", 48000, 2, g);
	C64_REQUIRE(dec && !values[0]);
	C64_CHECK(CALL("opus_decoder_get_nb_samples", dec, g + 8192, len) == 960);
	C64_REQUIRE(CALL("opus_decode", dec, g + 8192, len, g + 16384, 960, 0) == 960);
	C64_REQUIRE(values[1] >= 0 && values[1] < 800);
	double xy = 0, xx = 0, yy = 0;
	for (int i = values[1]; i < 960; ++i) {
		double x = pcm[2 * (i - values[1])], y = out[2 * i];
		xy += x * y;
		xx += x * x;
		yy += y * y;
	}
	C64_CHECK(xy > 0.90 * sqrt(xx * yy));
	CALL("opus_encoder_destroy", enc);
	CALL("opus_decoder_destroy", dec);
	MISS("opus_encoder_ctl", enc, 4028);
	/* Placement sizes depend on the host Opus build. The stereo decoder
		alone can exceed the space left in the shared PCM fixture. */
	uint64_t enc_size = CALL("opus_encoder_get_size", 2);
	uint64_t dec_size = CALL("opus_decoder_get_size", 2);
	C64_REQUIRE(enc_size > 0 && enc_size <= INT32_MAX && dec_size > 0 && dec_size <= INT32_MAX);
	const uint64_t mask = C64_PAGE_SIZE - 1u;
	uint64_t place = 0x600000, decoder = place + ((enc_size + mask) & ~mask);
	uint64_t end = decoder + ((dec_size + mask) & ~mask);
	C64_REQUIRE(c64_vm_map(m->frame.vm, (c64_guest_range){{place}, {end - place}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	MISS("opus_decoder_init", end - 1, 48000, 2);
	C64_REQUIRE(CALL("opus_encoder_init", place, 48000, 2, 2049) == 0);
	C64_REQUIRE(CALL("opus_encoder_init", place, 48000, 2, 2049) == 0);
	len = CALL("opus_encode", place, g + 4096, 960, g + 8192, 4096);
	C64_REQUIRE(len > 0 && len < 4096);
	C64_REQUIRE(CALL("opus_decoder_init", decoder, 48000, 2) == 0);
	C64_CHECK(CALL("opus_decode", decoder, g + 8192, len, g + 16384, 960, 0) == 960);
	float *fp = (void *)(m->mem + 24576);
	for (unsigned i = 0; i < 1920; ++i)
		fp[i] = (float)pcm[i] / 32768.0f;
	len = CALL("opus_encode_float", place, g + 24576, 960, g + 8192, 4096);
	C64_REQUIRE(len > 0 && len < 4096);
	C64_CHECK(CALL("opus_decode_float", decoder, g + 8192, len, g + 32768, 960, 0) == 960);
	C64_CHECK(CALL("opus_decoder_ctl", decoder, 4039, g) == 0 && values[0] == 960);
}

static void test_lame(media_test *m) {
	uint64_t g = m->base, lame = CALL0("lame_init");
	C64_REQUIRE(lame);
	C64_CHECK(CALL("lame_set_num_channels", lame, 2) == 0);
	C64_CHECK(CALL("lame_set_in_samplerate", lame, 48000) == 0);
	C64_CHECK(CALL("lame_set_brate", lame, 128) == 0);
	float scale = 0.75f;
	memcpy(&m->frame.ctx->v[0], &scale, 4);
	C64_CHECK(CALL("lame_set_scale", lame) == 0);
	memset(&m->frame.ctx->v[0], 0, sizeof(m->frame.ctx->v[0]));
	CALL("lame_get_scale", lame);
	C64_CHECK(!memcmp(&scale, &m->frame.ctx->v[0], 4));
	C64_REQUIRE(CALL("lame_init_params", lame) == 0);
	sine_pcm((void *)(m->mem + 4096), 4608);
	MISS("lame_encode_buffer_interleaved", lame, g + 4096, 4608, g + 32768, 0);
	uint64_t n = CALL("lame_encode_buffer_interleaved", lame, g + 4096, 4608, g + 32768, 16384);
	C64_REQUIRE(n < 16384);
	uint64_t tail = CALL("lame_encode_flush", lame, g + 32768 + n, 16384 - n);
	C64_REQUIRE(tail > 0 && tail <= 16384 - n && n + tail > 4);
	uint8_t *out = m->mem + 32768;
	C64_CHECK((out[0] == 0xff && (out[1] & 0xfe) == 0xfa) || !memcmp(out, "ID3", 3));
	C64_CHECK(CALL("lame_close", lame) == 0);
}

static int flac_fd;

static int open_flac_file(uint64_t path, bool write) {
	if (path != 0x1234 || (write && ftruncate(flac_fd, 0)) || lseek(flac_fd, 0, SEEK_SET) < 0)
		return -1;
	return dup(flac_fd);
}

static void flac_file_roundtrip(media_test *m) {
	uint64_t g = m->base;
	uint64_t *client = (void *)m->mem;
	uint64_t enc = CALL0("FLAC__stream_encoder_new");
	C64_REQUIRE(enc);
	C64_CHECK(CALL("FLAC__stream_encoder_set_channels", enc, 2));
	C64_CHECK(CALL("FLAC__stream_encoder_set_bits_per_sample", enc, 16));
	C64_CHECK(CALL("FLAC__stream_encoder_set_sample_rate", enc, 48000));
	C64_REQUIRE(CALL("FLAC__stream_encoder_init_file", enc, 0x1234, 0, g) == 0);
	client[8] = g + 4096;
	client[9] = g + 8192;
	C64_REQUIRE(CALL("FLAC__stream_encoder_process", enc, g + 64, 1024));
	C64_REQUIRE(CALL("FLAC__stream_encoder_finish", enc));
	CALL("FLAC__stream_encoder_delete", enc);
	memset(client, 0, 64);
	client[2] = g + 32768;
	uint64_t dec = CALL0("FLAC__stream_decoder_new");
	C64_REQUIRE(dec);
	C64_REQUIRE(CALL("FLAC__stream_decoder_init_file", dec, 0x1234, STUB + 128,
					STUB + 192, STUB + 224, g) == 0);
	C64_REQUIRE(CALL("FLAC__stream_decoder_process_until_end_of_stream", dec));
	C64_CHECK(client[6] == 0 && client[7] == 48000 && client[2] == g + 40960);
	int32_t *in = (void *)(m->mem + 4096), *out = (void *)(m->mem + 32768);
	for (unsigned i = 0; i < 1024; ++i)
		C64_CHECK(out[2 * i] == in[i] && out[2 * i + 1] == in[1024 + i]);
	C64_CHECK(CALL("FLAC__stream_decoder_finish", dec));
	CALL("FLAC__stream_decoder_delete", dec);
}

static void test_flac(media_test *m) {
	uint64_t g = m->base;
	uint64_t *client = (void *)m->mem;
	int32_t *pcm = (void *)(m->mem + 4096);
	for (int i = 0; i < 1024; ++i) {
		pcm[i * 2] = i * 31 - 16000;
		pcm[i * 2 + 1] = (i * 53 % 8192) - 4096;
	}
	uint64_t enc = CALL0("FLAC__stream_encoder_new");
	C64_REQUIRE(enc);
	C64_CHECK(CALL("FLAC__stream_encoder_set_channels", enc, 2));
	C64_CHECK(CALL("FLAC__stream_encoder_set_bits_per_sample", enc, 16));
	C64_CHECK(CALL("FLAC__stream_encoder_set_sample_rate", enc, 48000));
	C64_CHECK(CALL("FLAC__stream_encoder_set_compression_level", enc, 5));
	C64_CHECK(CALL("FLAC__stream_encoder_set_total_samples_estimate", enc, 1024));
	C64_CHECK(CALL("FLAC__stream_encoder_set_verify", enc, 1));
	client[0] = g + 16384;
	C64_REQUIRE(CALL("FLAC__stream_encoder_init_stream", enc, STUB, 0, 0, 0, g) == 0);
	C64_REQUIRE(CALL("FLAC__stream_encoder_process_interleaved", enc, g + 4096, 1024));
	C64_REQUIRE(CALL("FLAC__stream_encoder_finish", enc));
	CALL("FLAC__stream_encoder_delete", enc);
	C64_REQUIRE(client[0] > g + 16384 && client[0] < g + 32768);
	C64_REQUIRE(!memcmp(m->mem + 16384, "fLaC", 4));
	client[1] = client[0];
	client[0] = g + 16384;
	client[2] = g + 32768;
	uint64_t dec = CALL0("FLAC__stream_decoder_new");
	C64_REQUIRE(dec);
	C64_CHECK(CALL("FLAC__stream_decoder_set_md5_checking", dec, 1));
	C64_CHECK(CALL("FLAC__stream_decoder_set_metadata_respond_all", dec));
	C64_REQUIRE(CALL("FLAC__stream_decoder_init_stream", dec, STUB + 64, 0, 0, 0, 0,
					STUB + 128, STUB + 192, STUB + 224, g) == 0);
	C64_REQUIRE(CALL("FLAC__stream_decoder_process_until_end_of_metadata", dec));
	C64_CHECK(client[7] == 48000);
	C64_CHECK(CALL("FLAC__stream_decoder_get_total_samples", dec) == 1024);
	C64_REQUIRE(CALL("FLAC__stream_decoder_process_until_end_of_stream", dec));
	C64_CHECK(client[6] == 0 && client[2] == g + 32768 + 8192);
	C64_CHECK(!memcmp(pcm, m->mem + 32768, 8192));
	C64_CHECK(CALL("FLAC__stream_decoder_get_channels", dec) == 2);
	C64_CHECK(client[4] && client[5] - client[4] == 3632);
	C64_CHECK(CALL("FLAC__stream_decoder_finish", dec));
	CALL("FLAC__stream_decoder_delete", dec);
	C64_CHECK(c64_thunk_g2h(&m->frame, client[4], 1, false) == nullptr);

	static const c64_thunk_os_hooks hooks = {.open_guest_file = open_flac_file};
	FILE *scratch = tmpfile();
	C64_REQUIRE(scratch);
	flac_fd = fileno(scratch);
	c64_host_thunk_set_os_hooks(&hooks);
	flac_file_roundtrip(m);
	c64_host_thunk_set_os_hooks(nullptr);
	fclose(scratch);
}

/* A single 64x64 blue YUV420 key frame encoded with SVT-AV1. */
static const uint8_t av1[] = {
	0x12, 0x00, 0x0a, 0x0b, 0x02, 0x00, 0x00, 0x05, 0x15, 0x7f, 0xfc, 0x4a, 0xf9,
	0x00, 0x40, 0x32, 0x15, 0x10, 0x00, 0xac, 0x02, 0x05, 0x14, 0x20, 0x81, 0x00,
	0x00, 0x03, 0x24, 0xfe, 0x6a, 0x75, 0xf5, 0xb5, 0x7d, 0xaa, 0x9a, 0x8c
};

static void test_dav(media_test *m) {
	uint64_t g = m->base;
	uint64_t *settings = (void *)m->mem, *ctx = (void *)(m->mem + 128);
	uint64_t *data = (void *)(m->mem + 256), *pic = (void *)(m->mem + 512);
	uint64_t version = CALL0("dav1d_version");
	C64_CHECK(version && c64_thunk_g2h(&m->frame, version, 4, false));
	settings[12] = 1234;
	CALL("dav1d_default_settings", g);
	C64_CHECK(settings[12] == 1234 && settings[1] == 1 && !settings[4] && !settings[5] && !settings[7]);
	settings[0] = 1;
	settings[4] = STUB;
	MISS("dav1d_open", g + 128, g);
	settings[4] = 0;
	settings[7] = STUB;
	MISS("dav1d_open", g + 128, g);
	settings[7] = 0;
	C64_REQUIRE(CALL("dav1d_open", g + 128, g) == 0 && *ctx);
	MISS("dav1d_data_create", g + STORAGE - 64, 8193);
	uint64_t va = CALL("dav1d_data_create", g + 256, 8193);
	C64_REQUIRE(va && va == data[0] && data[1] == 8193 && data[2]);
	C64_CHECK(c64_thunk_g2h(&m->frame, va, 8193, true));
	CALL("dav1d_data_unref", g + 256);
	C64_CHECK(!data[0] && !data[2] && !c64_thunk_g2h(&m->frame, va, 1, false));
	memcpy(m->mem + 2048, av1, sizeof(av1));
	MISS("dav1d_data_wrap", g + 256, g + 2048, sizeof(av1), STUB, 0);
	C64_REQUIRE(CALL("dav1d_data_wrap", g + 256, g + 2048, sizeof(av1), 0, 0) == 0);
	C64_CHECK(data[0] == g + 2048);
	CALL("dav1d_data_unref", g + 256);
	va = CALL("dav1d_data_create", g + 256, sizeof(av1));
	C64_REQUIRE(va && c64_vm_write(m->frame.vm, va, av1, sizeof(av1), nullptr) == C64_OK);
	data[3] = 5678;
	C64_REQUIRE(CALL("dav1d_send_data", *ctx, g + 256) == 0);
	C64_CHECK(!data[0] && !data[1] && !data[2] && !c64_thunk_g2h(&m->frame, va, 1, false));
	pic[34] = 1234;
	C64_REQUIRE(CALL("dav1d_get_picture", *ctx, g + 512) == 0);
	C64_CHECK(pic[34] == 1234 && pic[7] == ((UINT64_C(64) << 32) | 64));
	C64_CHECK(pic[8] == ((UINT64_C(8) << 32) | 1) && pic[9] == 5678 && pic[32] && !pic[33]);
	uint64_t mapped[5];
	memcpy(mapped, pic, sizeof(mapped));
	C64_CHECK(c64_thunk_g2h(&m->frame, pic[0], 808, false));
	C64_CHECK(c64_thunk_g2h(&m->frame, pic[1], 1152, false));
	const uint8_t colors[] = {41, 240, 110};
	for (unsigned i = 0; i < 3; ++i) {
		size_t stride = pic[i ? 6 : 5];
		unsigned dim = i ? 32u : 64u;
		const uint8_t *pixels = c64_thunk_g2h(&m->frame, pic[2 + i], stride * dim, false);
		C64_CHECK(pixels && pixels[0] == colors[i] && pixels[stride * (dim - 1)] == colors[i]);
	}
	C64_CHECK(CALL("dav1d_get_event_flags", *ctx, g + 160) == 0);
	CALL("dav1d_picture_unref", g + 512);
	for (unsigned i = 0; i < 5; ++i)
		C64_CHECK(!pic[i] && !c64_thunk_g2h(&m->frame, mapped[i], 1, false));
	CALL("dav1d_flush", *ctx);
	CALL("dav1d_close", g + 128);
	C64_CHECK(!*ctx);
	/* A final live reference must be retired even without data_unref. */
	va = CALL("dav1d_data_create", g + 256, 64);
	C64_REQUIRE(va);
	c64_host_thunk_vm_cleanup(m->frame.vm);
	C64_CHECK(!c64_thunk_g2h(&m->frame, va, 1, false));
}

void c64_test_thunk_media(void) {
	static const struct {
		const char *soname;
		void (*test)(media_test *);
	} cases[] = {
		{"libswscale.so.7", test_scale}, {"libswresample.so.4", test_resample},
		{"libopus.so.0", test_opus}, {"libmp3lame.so.0", test_lame},
		{"libFLAC.so.12", test_flac}, {"libdav1d.so.7", test_dav}
	};
	c64_test_begin("media thunk SONAME registration");
	C64_CHECK(c64_host_thunk_matches_soname("libFLAC.so.8"));
	C64_CHECK(c64_host_thunk_matches_soname("libdav1d.so.6"));
	for (size_t i = 0; i < C64_COUNT(cases); ++i)
		C64_CHECK(c64_host_thunk_matches_soname(cases[i].soname));
	for (size_t i = 0; i < C64_COUNT(cases); ++i) {
		if (!available(cases[i].soname) && !(cases[i].test == test_scale &&
			(available("libswscale.so") || available("libswscale.so.6") ||
			available("libswscale.so.8") || available("libswscale.so.5"))))
			continue;
		c64_test_begin(cases[i].soname);
		c64_engine *e = c64_test_chain_program(STUB, callbacks, C64_COUNT(callbacks));
		C64_REQUIRE(e);
		e->vm->wall_clock = true;
		media_test m = {.frame = {.vm = e->vm, .ctx = &e->context, .reservation = &e->reservation,
							.bias = e->vm->direct.bias}, .pc = 0x500000, .soname = cases[i].soname};
		m.mem = aligned_alloc(C64_PAGE_SIZE, STORAGE);
		C64_REQUIRE(m.mem);
		memset(m.mem, 0, STORAGE);
		size_t size;
		C64_REQUIRE(c64_vm_map_host_buffer(e->vm, m.mem, STORAGE, C64_PERM_READ | C64_PERM_WRITE,
										&m.base, &size) == C64_OK);
		cases[i].test(&m);
		c64_engine_destroy(e);
		free(m.mem);
	}
}
