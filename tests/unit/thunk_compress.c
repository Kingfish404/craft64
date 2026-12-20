#include "test.h"
#include "bridge/thunk/host_thunk.h"
#include <string.h>

enum { INPUT = 220013, FIRST = 8193, FLUSH_BYTES = 70001, CAPACITY = 262144, TINY = 257 };
static uint8_t original[INPUT];

typedef struct {
	const c64_host_lib_desc *lib;
	void *handle;
	c64_guest_context ctx;
	c64_native_frame frame;
	c64_reservation reservation;
	uint64_t monitor;
	uint64_t stream, other, scratch, src, packed, dst;
} fixture;

/* Exercise descriptor lookup, the real dispatcher, and the VM destroy hook. */
static bool invoke(fixture *t, const char *name, const uint64_t args[6]) {
	const c64_host_sym_desc *desc = nullptr;
	for (size_t i = 0; i < t->lib->sym_count; ++i)
		if (!strcmp(t->lib->syms[i].name, name)) {
			desc = &t->lib->syms[i];
			break;
		}
	void *sym = c64_dlsym(t->handle, name);
	if (!c64_test_check(desc && sym, name, __FILE__, __LINE__))
		return false;
	c64_vm *vm = t->frame.vm;
	uint64_t pc = c64_thunk_alloc_dynamic_stub(vm, sym, desc);
	uint16_t id = c64_vm_lookup_libc_thunk(vm, pc, nullptr);
	if (!c64_test_check(id >= C64_THUNK_HOST_BASE, name, __FILE__, __LINE__))
		return false;
	memcpy(t->ctx.x, args, 6 * sizeof(*args));
	t->monitor = t->stream;
	t->reservation.size = 8;
	return c64_host_thunk_dispatch(&t->frame, id) == 1;
}

#define CALL(t, name, ...) invoke(t, #name, (uint64_t[6]){__VA_ARGS__})
#define EXPECT(t, name, result, ...) \
	C64_REQUIRE(CALL(t, name, __VA_ARGS__) && (t)->ctx.x[0] == (result))
#define PUT(t, addr, obj) \
	C64_REQUIRE(c64_vm_write((t)->frame.vm, addr, &(obj), sizeof(obj), nullptr) == C64_OK)
#define GET(t, addr, obj) \
	C64_REQUIRE(c64_vm_read((t)->frame.vm, addr, &(obj), sizeof(obj), nullptr) == C64_OK)

static void check_bytes(fixture *t, size_t len) {
	uint8_t data[INPUT];
	C64_REQUIRE(len <= sizeof(data));
	C64_REQUIRE(c64_vm_read(t->frame.vm, t->dst, data, len, nullptr) == C64_OK);
	C64_CHECK(!memcmp(data, original, len));
	/* Each subsequent round trip must produce its own bytes. */
	memset(data, 0, len);
	C64_REQUIRE(c64_vm_write(t->frame.vm, t->dst, data, len, nullptr) == C64_OK);
}

typedef struct {
	uint64_t addr, size, pos;
} zbuf;

static void zstd_roundtrip(fixture *t) {
	C64_REQUIRE(CALL(t, ZSTD_createCCtx, 0));
	uint64_t c = t->ctx.x[0];
	C64_REQUIRE(c && c > t->frame.vm->limit);
	C64_CHECK(!CALL(t, ZSTD_freeDCtx, c) && t->ctx.x[0] == c);
	C64_CHECK(!CALL(t, ZSTD_freeCCtx, 0x1234) && t->ctx.x[0] == 0x1234);
	C64_REQUIRE(CALL(t, ZSTD_CCtx_setParameter, c, 100, 3));
	EXPECT(t, ZSTD_isError, 0, t->ctx.x[0]);
	EXPECT(t, ZSTD_CCtx_getParameter, 0, c, 100, t->scratch);
	int level;
	GET(t, t->scratch, level);
	C64_CHECK(level == 3 && !t->monitor);
	EXPECT(t, ZSTD_CCtx_setPledgedSrcSize, 0, c, INPUT);
	zbuf in = {t->src - 13, FIRST + 13, 13};
	zbuf out = {t->packed - 7, CAPACITY + 7, 7};
	PUT(t, t->stream, in);
	PUT(t, t->other, out);
	C64_REQUIRE(CALL(t, ZSTD_compressStream2, c, t->other, t->stream, 0));
	C64_CHECK(t->ctx.x[0] < CAPACITY && !t->monitor && !t->reservation.size);
	GET(t, t->stream, in);
	C64_REQUIRE(in.pos == FIRST + 13 && in.addr == t->src - 13);
	in.size += FLUSH_BYTES;
	PUT(t, t->stream, in);
	EXPECT(t, ZSTD_compressStream2, 0, c, t->other, t->stream, 1);
	GET(t, t->stream, in);
	GET(t, t->other, out);
	C64_REQUIRE(in.pos == in.size && out.pos > 65536);
	in.size = INPUT + 13;
	out.size = out.pos + TINY;
	PUT(t, t->stream, in);
	PUT(t, t->other, out);
	C64_REQUIRE(CALL(t, ZSTD_compressStream2, c, t->other, t->stream, 2));
	C64_CHECK(t->ctx.x[0] > 0 && t->ctx.x[0] < CAPACITY);
	GET(t, t->other, out);
	C64_REQUIRE(out.pos == out.size);
	out.size = CAPACITY + 7;
	PUT(t, t->other, out);
	EXPECT(t, ZSTD_compressStream2, 0, c, t->other, t->stream, 2);
	GET(t, t->stream, in);
	GET(t, t->other, out);
	C64_REQUIRE(in.pos == in.size && out.pos > 65536 && out.pos <= out.size);
	C64_CHECK(out.addr == t->packed - 7 && out.size == CAPACITY + 7);
	size_t packed = out.pos - 7;
	C64_REQUIRE(CALL(t, ZSTD_createDCtx, 0));
	uint64_t d = t->ctx.x[0];
	C64_REQUIRE(d && d != c);
	EXPECT(t, ZSTD_DCtx_setParameter, 0, d, 100, 25);
	EXPECT(t, ZSTD_DCtx_getParameter, 0, d, 100, t->scratch);
	GET(t, t->scratch, level);
	C64_CHECK(level == 25);
	in = (zbuf){t->packed, packed, packed + 1};
	out = (zbuf){t->dst, FIRST, 0};
	PUT(t, t->stream, in);
	PUT(t, t->other, out);
	C64_CHECK(!CALL(t, ZSTD_decompressStream, d, t->other, t->stream));
	in.pos = 0;
	PUT(t, t->stream, in);
	C64_REQUIRE(CALL(t, ZSTD_decompressStream, d, t->other, t->stream));
	C64_CHECK(t->ctx.x[0] > 0 && t->ctx.x[0] < CAPACITY);
	GET(t, t->other, out);
	C64_REQUIRE(out.pos == FIRST);
	out.size = INPUT;
	PUT(t, t->other, out);
	EXPECT(t, ZSTD_decompressStream, 0, d, t->other, t->stream);
	GET(t, t->stream, in);
	GET(t, t->other, out);
	C64_CHECK(in.pos == packed && out.pos == INPUT && !t->monitor);
	check_bytes(t, INPUT);

	EXPECT(t, ZSTD_CCtx_reset, 0, c, 3);
	EXPECT(t, ZSTD_DCtx_reset, 0, d, 3);
	EXPECT(t, ZSTD_CCtx_loadDictionary, 0, c, t->src, FIRST);
	EXPECT(t, ZSTD_DCtx_loadDictionary, 0, d, t->src, FIRST);
	C64_CHECK(CALL(t, ZSTD_sizeof_CCtx, c) && t->ctx.x[0]);
	C64_CHECK(CALL(t, ZSTD_sizeof_DCtx, d) && t->ctx.x[0]);
	C64_REQUIRE(CALL(t, ZSTD_compressCCtx, c, t->packed, CAPACITY, t->src, INPUT, 1));
	packed = t->ctx.x[0];
	C64_REQUIRE(packed && packed <= CAPACITY);
	EXPECT(t, ZSTD_decompressDCtx, INPUT, d, t->dst, INPUT, t->packed, packed);
	C64_CHECK(!t->monitor);
	check_bytes(t, INPUT);
	EXPECT(t, ZSTD_CCtx_reset, 0, c, 3);
	EXPECT(t, ZSTD_DCtx_reset, 0, d, 3);
	C64_REQUIRE(CALL(t, ZSTD_CCtx_setParameter, c, 100, 1));
	EXPECT(t, ZSTD_isError, 0, t->ctx.x[0]);
	C64_REQUIRE(CALL(t, ZSTD_compress2, c, t->packed, CAPACITY, t->src, INPUT));
	packed = t->ctx.x[0];
	C64_REQUIRE(packed && packed <= CAPACITY);
	if (t->frame.vm->direct.mapping && t->packed < c64_vm_aperture(t->frame.vm))
		EXPECT(t, ZSTD_isFrame, 1, t->packed, packed);
	EXPECT(t, ZSTD_decompressDCtx, INPUT, d, t->dst, INPUT, t->packed, packed);
	check_bytes(t, INPUT);
	EXPECT(t, ZSTD_freeCCtx, 0, c);
	EXPECT(t, ZSTD_freeDCtx, 0, d);
	C64_CHECK(!CALL(t, ZSTD_sizeof_DCtx, d));
}

static void zstd_legacy(fixture *t) {
	C64_CHECK(CALL(t, ZSTD_CStreamInSize, 0) && t->ctx.x[0]);
	C64_CHECK(CALL(t, ZSTD_CStreamOutSize, 0) && t->ctx.x[0]);
	C64_CHECK(CALL(t, ZSTD_DStreamInSize, 0) && t->ctx.x[0]);
	C64_CHECK(CALL(t, ZSTD_DStreamOutSize, 0) && t->ctx.x[0]);
	C64_REQUIRE(CALL(t, ZSTD_createCStream, 0));
	uint64_t c = t->ctx.x[0];
	EXPECT(t, ZSTD_freeCStream, 0, c);
	C64_REQUIRE(CALL(t, ZSTD_createCStream, 0));
	C64_REQUIRE(t->ctx.x[0] && t->ctx.x[0] != c);
	uint64_t fresh = t->ctx.x[0];
	C64_CHECK(!CALL(t, ZSTD_initCStream, c, 3));
	EXPECT(t, ZSTD_initCStream, 0, fresh, 3);
	EXPECT(t, ZSTD_resetCStream, 0, fresh, FIRST);
	zbuf in = {t->src, FIRST, 0}, out = {t->packed, CAPACITY, 0};
	PUT(t, t->stream, in);
	PUT(t, t->other, out);
	C64_REQUIRE(CALL(t, ZSTD_compressStream, fresh, t->other, t->stream));
	EXPECT(t, ZSTD_flushStream, 0, fresh, t->other);
	EXPECT(t, ZSTD_endStream, 0, fresh, t->other);
	GET(t, t->other, out);
	C64_REQUIRE(out.pos > 0 && out.pos <= CAPACITY);
	EXPECT(t, ZSTD_freeCStream, 0, fresh);
	C64_REQUIRE(CALL(t, ZSTD_createDStream, 0));
	uint64_t d = t->ctx.x[0];
	C64_REQUIRE(CALL(t, ZSTD_initDStream, d) && t->ctx.x[0] < CAPACITY);
	C64_REQUIRE(CALL(t, ZSTD_resetDStream, d) && t->ctx.x[0] < CAPACITY);
	in = (zbuf){t->packed, out.pos, 0};
	out = (zbuf){t->dst, FIRST, 0};
	PUT(t, t->stream, in);
	PUT(t, t->other, out);
	EXPECT(t, ZSTD_decompressStream, 0, d, t->other, t->stream);
	check_bytes(t, FIRST);
	EXPECT(t, ZSTD_freeDStream, 0, d);
}

typedef struct {
	uint64_t next_in, avail_in, total_in, next_out, avail_out, total_out;
	uint64_t allocator, internal, reserved[4], seek_pos, padding[4];
} lz_stream;

static_assert(sizeof(lz_stream) == 136);

static void lzma_roundtrip(fixture *t) {
	uint64_t addr = t->stream;
	lz_stream g = {.allocator = t->scratch};
	PUT(t, addr, g);
	C64_CHECK(!CALL(t, lzma_easy_encoder, addr, 0, 4) && t->ctx.x[0] == addr);
	g = (lz_stream){.next_in = t->src, .avail_in = FIRST, .next_out = t->packed,
					.avail_out = CAPACITY, .total_in = 7, .reserved = {13}};
	PUT(t, addr, g);
	EXPECT(t, lzma_easy_encoder, 0, addr, 0, 4);
	GET(t, addr, g);
	C64_REQUIRE(!g.internal && !g.total_in && g.reserved[0] == 13);
	EXPECT(t, lzma_code, 0, addr, 0);
	GET(t, addr, g);
	C64_CHECK(!g.avail_in && g.next_in == t->src + FIRST && g.total_in == FIRST);
	C64_CHECK(!t->monitor && !g.internal && g.next_out == t->packed + g.total_out);
	EXPECT(t, lzma_get_progress, 0, addr, t->scratch, t->scratch + 8);
	uint64_t progress[2];
	GET(t, t->scratch, progress);
	C64_CHECK(progress[0] == FIRST && progress[1] == g.total_out && !t->monitor);
	/* Both SYNC_FLUSH and FULL_FLUSH finish only after all hidden chunks. */
	for (unsigned action = 1; action <= 2; ++action) {
		g.avail_in = FLUSH_BYTES;
		PUT(t, addr, g);
		EXPECT(t, lzma_code, 1, addr, action);
		GET(t, addr, g);
		C64_REQUIRE(!g.avail_in && g.total_in == FIRST + action * FLUSH_BYTES);
	}
	g.avail_in = INPUT - g.total_in;
	g.avail_out = TINY;
	PUT(t, addr, g);
	EXPECT(t, lzma_code, 0, addr, 3);
	GET(t, addr, g);
	C64_REQUIRE(!g.avail_out && g.total_out < CAPACITY);
	g.avail_out = CAPACITY - g.total_out;
	PUT(t, addr, g);
	EXPECT(t, lzma_code, 1, addr, 3);
	GET(t, addr, g);
	C64_CHECK(g.total_in == INPUT && g.next_in == t->src + INPUT && !g.avail_in);
	C64_REQUIRE(g.total_out > 65536 && g.total_out <= CAPACITY && !g.internal);
	C64_CHECK(g.next_out == t->packed + g.total_out && g.avail_out == CAPACITY - g.total_out);
	size_t packed = g.total_out;
	EXPECT(t, lzma_end, 0, addr);
	C64_CHECK(!CALL(t, lzma_code, addr, 0));

	g = (lz_stream){.next_in = t->packed, .avail_in = packed, .next_out = t->dst, .avail_out = FIRST};
	PUT(t, addr, g);
	EXPECT(t, lzma_stream_decoder, 0, addr, UINT64_MAX, 4);
	EXPECT(t, lzma_memlimit_set, 0, addr, 1u << 27);
	EXPECT(t, lzma_memlimit_get, 1u << 27, addr);
	C64_CHECK(CALL(t, lzma_memusage, addr) && t->ctx.x[0] > 0);
	EXPECT(t, lzma_code, 4, addr, 0);
	EXPECT(t, lzma_get_check, 4, addr);
	EXPECT(t, lzma_code, 0, addr, 0);
	GET(t, addr, g);
	C64_REQUIRE(g.total_out == FIRST && !g.avail_out);
	g.avail_out = INPUT - FIRST;
	PUT(t, addr, g);
	EXPECT(t, lzma_code, 1, addr, 3);
	GET(t, addr, g);
	C64_CHECK(g.total_in == packed && !g.avail_in && !g.internal);
	C64_CHECK(g.next_out == t->dst + INPUT && g.total_out == INPUT && !g.avail_out);
	C64_CHECK(!g.allocator && !t->monitor);
	EXPECT(t, lzma_end, 0, addr);
	check_bytes(t, INPUT);
}

static void lzma_alone(fixture *t) {
	/* dict_size, lc, pb, mode, nice_len and match finder in lzma_options_lzma. */
	uint32_t options[28] = {[0] = 65536, [5] = 3, [7] = 2, [8] = 1, [9] = 32, [10] = 3};
	PUT(t, t->other, options);
	uint64_t addr = t->stream;
	lz_stream g = {.next_in = t->src, .avail_in = FIRST, .next_out = t->packed, .avail_out = CAPACITY};
	PUT(t, addr, g);
	EXPECT(t, lzma_alone_encoder, 0, addr, t->other);
	EXPECT(t, lzma_code, 1, addr, 3);
	GET(t, addr, g);
	C64_REQUIRE(g.total_out && g.total_out <= CAPACITY);
	g.next_in = t->packed;
	g.avail_in = g.total_out;
	g.next_out = t->dst;
	g.avail_out = INPUT;
	PUT(t, addr, g);
	EXPECT(t, lzma_alone_decoder, 0, addr, UINT64_MAX);
	EXPECT(t, lzma_code, 1, addr, 3);
	check_bytes(t, FIRST);
	PUT(t, addr, g);
	EXPECT(t, lzma_auto_decoder, 0, addr, UINT64_MAX, 0);
	EXPECT(t, lzma_code, 1, addr, 3);
	check_bytes(t, FIRST);
	EXPECT(t, lzma_end, 0, addr);
}

typedef struct {
	uint64_t next_in;
	uint32_t avail_in, in_lo, in_hi, pad_in;
	uint64_t next_out;
	uint32_t avail_out, out_lo, out_hi, pad_out;
	uint64_t state, bzalloc, bzfree, opaque;
} bz_stream;

static_assert(sizeof(bz_stream) == 80);

static void bz2_roundtrip(fixture *t) {
	uint64_t addr = t->stream;
	bz_stream g = {.bzalloc = t->scratch};
	PUT(t, addr, g);
	C64_CHECK(!CALL(t, BZ2_bzCompressInit, addr, 1, 0, 0) && t->ctx.x[0] == addr);
	g = (bz_stream){.bzfree = t->scratch};
	PUT(t, addr, g);
	C64_CHECK(!CALL(t, BZ2_bzDecompressInit, addr, 0, 0));
	g = (bz_stream){.next_in = t->src, .avail_in = FIRST, .next_out = t->packed,
					.avail_out = CAPACITY, .opaque = t->scratch};
	PUT(t, addr, g);
	EXPECT(t, BZ2_bzCompressInit, 0, addr, 1, 0, 0);
	C64_CHECK(!CALL(t, BZ2_bzDecompressEnd, addr));
	g.in_lo = UINT32_MAX - 9;
	PUT(t, addr, g);
	EXPECT(t, BZ2_bzCompress, 1, addr, 0);
	GET(t, addr, g);
	C64_CHECK(!g.avail_in && g.next_in == t->src + FIRST && g.in_hi == 1 && g.in_lo == FIRST - 10);
	C64_CHECK(!g.state && !g.bzalloc && !g.bzfree && g.opaque == t->scratch && !t->monitor);
	g.in_lo = FIRST;
	g.in_hi = 0;
	g.avail_in = FLUSH_BYTES;
	PUT(t, addr, g);
	EXPECT(t, BZ2_bzCompress, 1, addr, 1);
	GET(t, addr, g);
	C64_REQUIRE(!g.avail_in && g.in_lo == FIRST + FLUSH_BYTES && g.out_lo > 65536);
	uint32_t flushed = g.out_lo;
	g.avail_in = INPUT - g.in_lo;
	g.avail_out = TINY;
	PUT(t, addr, g);
	EXPECT(t, BZ2_bzCompress, 3, addr, 2);
	GET(t, addr, g);
	C64_REQUIRE(!g.avail_out && g.out_lo == flushed + TINY);
	g.avail_out = CAPACITY - g.out_lo;
	PUT(t, addr, g);
	EXPECT(t, BZ2_bzCompress, 4, addr, 2);
	GET(t, addr, g);
	C64_REQUIRE(g.out_lo > 65536 && g.out_lo <= CAPACITY && !g.out_hi && !g.state);
	C64_CHECK(!g.in_hi && g.in_lo == INPUT && !g.avail_in && g.next_in == t->src + INPUT);
	C64_CHECK(g.next_out == t->packed + g.out_lo && g.avail_out == CAPACITY - g.out_lo);
	uint32_t packed = g.out_lo;
	EXPECT(t, BZ2_bzCompressEnd, 0, addr);
	C64_CHECK(!CALL(t, BZ2_bzCompress, addr, 0));

	g = (bz_stream){.next_in = t->packed, .avail_in = packed, .next_out = t->dst, .avail_out = FIRST};
	PUT(t, addr, g);
	EXPECT(t, BZ2_bzDecompressInit, 0, addr, 0, 0);
	EXPECT(t, BZ2_bzDecompress, 0, addr);
	GET(t, addr, g);
	C64_REQUIRE(!g.avail_out && g.out_lo == FIRST && g.next_out == t->dst + FIRST);
	g.avail_out = INPUT - FIRST;
	PUT(t, addr, g);
	EXPECT(t, BZ2_bzDecompress, 4, addr);
	GET(t, addr, g);
	C64_CHECK(g.in_lo == packed && !g.in_hi && g.next_in == t->packed + packed && !g.avail_in);
	C64_CHECK(!g.avail_out && g.out_lo == INPUT && !g.out_hi && g.next_out == t->dst + INPUT);
	C64_CHECK(!g.state && !g.bzalloc && !g.bzfree && !t->monitor);
	EXPECT(t, BZ2_bzDecompressEnd, 0, addr);
	check_bytes(t, INPUT);
}

enum codec { ZSTD, LZMA, BZ2 };

static bool open_vm(fixture *t, uint64_t base, size_t size, bool direct) {
	c64_vm *vm;
	if (c64_vm_create(48, &vm) != C64_OK)
		return false;
	if (c64_vm_map(vm, (c64_guest_range){{base}, {size}}, C64_PERM_READ | C64_PERM_WRITE) != C64_OK) {
		c64_vm_destroy(vm);
		return false;
	}
	if (direct)
		c64_direct_open(vm, C64_VA_AUTO);
	t->reservation = (c64_reservation){.address = &t->monitor};
	t->frame = (c64_native_frame){.ctx = &t->ctx, .vm = vm, .bias = vm->direct.bias,
								.reservation = &t->reservation};
	/* Deliberately straddle page boundaries, including for scalar query results. */
	t->stream = base + C64_PAGE_SIZE - 8;
	t->other = base + 2 * C64_PAGE_SIZE - 8;
	t->scratch = base + 3 * C64_PAGE_SIZE - 2;
	t->src = base + 4 * C64_PAGE_SIZE;
	t->packed = t->src + CAPACITY + C64_PAGE_SIZE;
	t->dst = t->packed + CAPACITY + C64_PAGE_SIZE;
	return true;
}

static void roundtrip(fixture *t, enum codec codec, bool high) {
	uint64_t base = 0x400000 + (high ? C64_APERTURE : 0);
	C64_REQUIRE(open_vm(t, base, 0xd0000, !high));
	C64_REQUIRE(c64_vm_write(t->frame.vm, t->src, original, sizeof(original), nullptr) == C64_OK);
	void *src = c64_thunk_g2h(&t->frame, t->src, INPUT, false);
	if (high)
		C64_CHECK(!src && !c64_thunk_g2h(&t->frame, t->packed, CAPACITY, true));
	else if (t->frame.vm->direct.mapping)
		C64_CHECK(src && c64_thunk_g2h(&t->frame, t->packed, CAPACITY, true));
	switch (codec) {
	case ZSTD:
		zstd_roundtrip(t);
		zstd_legacy(t);
		break;
	case LZMA:
		lzma_roundtrip(t);
		lzma_alone(t);
		break;
	case BZ2:
		bz2_roundtrip(t);
		break;
	}
	c64_vm_destroy(t->frame.vm);
}

static void abandoned_streams(fixture *t, enum codec codec, uint64_t *first) {
	for (unsigned i = 0; i < 129; ++i) {
		uint64_t addr = t->stream + 160u * i;
		switch (codec) {
		case ZSTD:
			C64_REQUIRE(CALL(t, ZSTD_createCCtx, 0) && t->ctx.x[0]);
			if (!i)
				*first = t->ctx.x[0];
			break;
		case LZMA:
			EXPECT(t, lzma_alone_decoder, 0, addr, UINT64_MAX);
			break;
		case BZ2:
			EXPECT(t, BZ2_bzDecompressInit, 0, addr, 0, 0);
			break;
		}
	}
}

static void cleanup(fixture *t, enum codec codec) {
	fixture other = {.lib = t->lib, .handle = t->handle};
	C64_REQUIRE(open_vm(t, 0x400000, 0x8000, false));
	C64_REQUIRE(open_vm(&other, 0x400000, 0x8000, false));
	uint64_t first = 0;
	abandoned_streams(t, codec, &first);
	/* A second VM cannot end a stream from the first, even at the same VA. */
	switch (codec) {
	case ZSTD:
		C64_CHECK(!CALL(&other, ZSTD_freeCCtx, first));
		break;
	case LZMA:
		C64_CHECK(!CALL(&other, lzma_end, other.stream));
		break;
	case BZ2:
		C64_CHECK(!CALL(&other, BZ2_bzDecompressEnd, other.stream));
		break;
	}
	c64_vm_destroy(t->frame.vm);
	/* The two batches exceed the 256-slot table unless teardown reclaimed it. */
	abandoned_streams(&other, codec, &first);
	c64_vm_destroy(other.frame.vm);
}

static void test_zlib_and_crypto_bounds(const c64_host_lib_desc *libs, size_t count) {
	void *zh = c64_dlopen("libz.so.1");
	if (zh) {
		fixture t = {.handle = zh};
		for (size_t j = 0; j < count; ++j)
			if (!strcmp(libs[j].soname_prefix, "libz.so"))
				t.lib = &libs[j];
		c64_test_begin("zlib uncompress2 range validation and *64 combine aliases");
		C64_REQUIRE(t.lib && open_vm(&t, 0x400000, 0xd0000, true));
		const char sample[] = "craft64 zlib uncompress2 bounds check payload";
		unsigned long slen = (unsigned long)(sizeof(sample) - 1);
		unsigned long clen = 256;
		C64_REQUIRE(c64_vm_write(t.frame.vm, t.src, sample, slen, nullptr) == C64_OK);
		PUT(&t, t.scratch, clen);
		EXPECT(&t, compress, 0, t.packed, t.scratch, t.src, slen);
		GET(&t, t.scratch, clen);
		C64_REQUIRE(clen > 0 && clen < 256);
		unsigned long dlen = 256, in_len = clen;
		PUT(&t, t.scratch, dlen);
		PUT(&t, t.scratch + 16, in_len);
		EXPECT(&t, uncompress2, 0, t.dst, t.scratch, t.packed, t.scratch + 16);
		GET(&t, t.scratch, dlen);
		GET(&t, t.scratch + 16, in_len);
		char out[64] = {0};
		C64_REQUIRE(c64_vm_read(t.frame.vm, t.dst, out, dlen, nullptr) == C64_OK);
		C64_CHECK(dlen == slen && in_len == clen && !memcmp(out, sample, slen));
		C64_REQUIRE(CALL(&t, crc32, 0, t.src, slen));
		uint64_t full_crc = t.ctx.x[0];
		C64_REQUIRE(CALL(&t, crc32, 0, t.src, 10));
		uint64_t c1 = t.ctx.x[0];
		C64_REQUIRE(CALL(&t, crc32, 0, t.src + 10, slen - 10));
		uint64_t c2 = t.ctx.x[0];
		EXPECT(&t, crc32_combine64, full_crc, c1, c2, slen - 10);

		/* H3: custom zalloc/zfree must defer to guest zlib; stateful dict/copy/mark ops work. */
		uint64_t zbase = t.scratch + 0x100;
		uint64_t ver_g = zbase, strm1_g = zbase + 0x100, strm2_g = zbase + 0x200;
		uint64_t dict_in_g = zbase + 0x300, dict_out_g = zbase + 0x400, dlen_g = zbase + 0x500;
		uint64_t inf1_g = zbase + 0x600, inf2_g = zbase + 0x700;
		const char zver[] = "1.3.1";
		const char dict_str[] = "craft64-zlib-dict";
		C64_REQUIRE(c64_vm_write(t.frame.vm, ver_g, zver, sizeof(zver), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_write(t.frame.vm, dict_in_g, dict_str, sizeof(dict_str) - 1, nullptr) == C64_OK);
		uint8_t custom_z[112] = {0};
		uint64_t fake_zalloc = 0x12340;
		memcpy(custom_z + 64, &fake_zalloc, sizeof(fake_zalloc)); /* offsetof(z_stream, zalloc) == 64 */
		C64_REQUIRE(c64_vm_write(t.frame.vm, strm1_g, custom_z, sizeof(custom_z), nullptr) == C64_OK);
		C64_CHECK(!CALL(&t, deflateInit_, strm1_g, 6, ver_g, 112));
		memset(custom_z, 0, sizeof(custom_z));
		C64_REQUIRE(c64_vm_write(t.frame.vm, strm1_g, custom_z, sizeof(custom_z), nullptr) == C64_OK);
		EXPECT(&t, deflateInit_, 0, strm1_g, 6, ver_g, 112);
		EXPECT(&t, deflateSetDictionary, 0, strm1_g, dict_in_g, sizeof(dict_str) - 1);
		if (c64_dlsym(zh, "deflateGetDictionary")) {
			EXPECT(&t, deflateGetDictionary, 0, strm1_g, dict_out_g, dlen_g);
			unsigned got_dlen = 0;
			char got_dict[32] = {0};
			C64_REQUIRE(c64_vm_read(t.frame.vm, dlen_g, &got_dlen, sizeof(got_dlen), nullptr) == C64_OK);
			C64_CHECK(got_dlen == sizeof(dict_str) - 1);
			C64_REQUIRE(c64_vm_read(t.frame.vm, dict_out_g, got_dict, got_dlen, nullptr) == C64_OK);
			C64_CHECK(!memcmp(got_dict, dict_str, got_dlen));
		}
		if (c64_dlsym(zh, "deflateCopy")) {
			EXPECT(&t, deflateCopy, 0, strm2_g, strm1_g);
			EXPECT(&t, deflateEnd, 0, strm2_g);
		}
		if (c64_dlsym(zh, "deflateResetKeep"))
			EXPECT(&t, deflateResetKeep, 0, strm1_g);
		if (c64_dlsym(zh, "deflateTune"))
			EXPECT(&t, deflateTune, 0, strm1_g, 4, 4, 8, 4);
		EXPECT(&t, deflateEnd, 0, strm1_g);
		C64_REQUIRE(c64_vm_write(t.frame.vm, inf1_g, custom_z, sizeof(custom_z), nullptr) == C64_OK);
		EXPECT(&t, inflateInit_, 0, inf1_g, ver_g, 112);
		if (c64_dlsym(zh, "inflateResetKeep"))
			EXPECT(&t, inflateResetKeep, 0, inf1_g);
		if (c64_dlsym(zh, "inflateValidate"))
			EXPECT(&t, inflateValidate, 0, inf1_g, 1);
		if (c64_dlsym(zh, "inflateMark"))
			C64_CHECK(CALL(&t, inflateMark, inf1_g));
		if (c64_dlsym(zh, "inflateCodesUsed"))
			C64_CHECK(CALL(&t, inflateCodesUsed, inf1_g));
		if (c64_dlsym(zh, "inflateCopy")) {
			EXPECT(&t, inflateCopy, 0, inf2_g, inf1_g);
			EXPECT(&t, inflateEnd, 0, inf2_g);
		}
		EXPECT(&t, inflateEnd, 0, inf1_g);

		c64_vm_destroy(t.frame.vm);
		c64_dlclose(zh);
	}
	void *ch = c64_dlopen("libcrypto.so.3");
	if (ch) {
		fixture t = {.handle = ch};
		for (size_t j = 0; j < count; ++j)
			if (!strcmp(libs[j].soname_prefix, "libcrypto.so"))
				t.lib = &libs[j];
		c64_test_begin("libcrypto exact digest bounds at page end and MD5_Transform");
		uint64_t base = 0x400000;
		C64_REQUIRE(t.lib && open_vm(&t, base, C64_PAGE_SIZE, true));
		uint64_t tail_md = base + C64_PAGE_SIZE - 16u;
		C64_REQUIRE(c64_vm_write(t.frame.vm, base, "abc", 3, nullptr) == C64_OK);
		EXPECT(&t, MD5, tail_md, base, 3, tail_md);
		uint8_t digest[16] = {0};
		static const uint8_t want_md5[16] = {
			0x90, 0x01, 0x50, 0x98, 0x3c, 0xd2, 0x4f, 0xb0,
			0xd6, 0x96, 0x3f, 0x7d, 0x28, 0xe1, 0x7f, 0x72,
		};
		C64_REQUIRE(c64_vm_read(t.frame.vm, tail_md, digest, sizeof(digest), nullptr) == C64_OK);
		C64_CHECK(!memcmp(digest, want_md5, sizeof(want_md5)));
		if (c64_dlsym(ch, "MD5_Transform")) {
			EXPECT(&t, MD5_Init, 1, base + 64);
			uint8_t blk[64] = {0};
			C64_REQUIRE(c64_vm_write(t.frame.vm, base + 256, blk, sizeof(blk), nullptr) == C64_OK);
			C64_CHECK(CALL(&t, MD5_Transform, base + 64, base + 256));
		}
		c64_vm_destroy(t.frame.vm);
		c64_dlclose(ch);
	}
}

void c64_test_thunk_compress(void) {
	uint32_t state = 42;
	for (size_t i = 0; i < sizeof(original); ++i) {
		state = state * 1664525u + 1013904223u;
		original[i] = (uint8_t)(state >> 24);
	}
	static const char *const sonames[] = {"libzstd.so.1", "liblzma.so.5", "libbz2.so.1.0"};
	static const char *const tests[][3] = {
		{"zstd streaming", "zstd high-VA streaming", "zstd VM isolation and cleanup"},
		{"lzma streaming", "lzma high-VA streaming", "lzma VM isolation and cleanup"},
		{"bz2 streaming", "bz2 high-VA streaming", "bz2 VM isolation and cleanup"},
	};
	size_t count;
	const c64_host_lib_desc *libs = c64_cpu_lib_descs(&count);
	for (unsigned i = 0; i < C64_COUNT(sonames); ++i) {
		fixture t = {.handle = c64_dlopen(sonames[i])};
		if (!t.handle)
			continue;
		for (size_t j = 0; j < count; ++j)
			if (!strcmp(libs[j].host_names[0], sonames[i]))
				t.lib = &libs[j];
		c64_test_begin(tests[i][0]);
		C64_REQUIRE(t.lib);
		roundtrip(&t, (enum codec)i, false);
		c64_test_begin(tests[i][1]);
		roundtrip(&t, (enum codec)i, true);
		c64_test_begin(tests[i][2]);
		cleanup(&t, (enum codec)i);
		c64_dlclose(t.handle);
	}
	test_zlib_and_crypto_bounds(libs, count);
}
