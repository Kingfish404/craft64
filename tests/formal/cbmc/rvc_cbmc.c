#include "check.h"
/* Include the planner to check its private rvc_needs_align4 predicate too. */
#include "compile/target/rv64/rvc.c"

#ifdef __CPROVER__
enum { LIMIT = 4 };
#else
enum { LIMIT = 130 };
#endif

static bool bit(const uint64_t *bits, unsigned i) {
	return bits && ((bits[i / 64] >> (i % 64)) & 1u);
}

static void check_plan(const uint32_t *words, uint32_t n, const uint64_t *pin,
						const uint64_t *align) {
	uint16_t compressed[LIMIT], offsets[LIMIT + 1];
	uint8_t code[4 * LIMIT];
	assert(n <= LIMIT);
	/* End each writable span at the physical array boundary, including
		the sentinel offset. A write past a short plan is out of bounds. */
	uint16_t *comp = compressed + (LIMIT - n);
	uint16_t *map = offsets + (LIMIT - n);
	uint32_t bytes = rv_rvc_plan(words, n, pin, align, comp, map);
	assert(map[0] == 0 && map[n] == bytes);
	assert((bytes & 3u) == 0 && bytes <= 4 * n);
	uint32_t cursor = 0;
	for (uint32_t i = 0; i < n; ++i) {
		uint16_t candidate = rv_try_compress(words[i]);
		if (candidate)
			assert((words[i] & 3u) == 3 && (candidate & 3u) != 3);
		assert(comp[i] == 0 || comp[i] == candidate);
		if (bit(pin, i))
			assert(comp[i] == 0);
		if (bit(align, i) || rvc_needs_align4(words[i]))
			assert((map[i] & 3u) == 0);
		assert(map[i] == cursor && map[i] < map[i + 1]);
		cursor += comp[i] ? 2u : 4u;
	}
	assert(bytes == ((cursor + 3u) & ~3u));
	uint8_t *out = code + (sizeof(code) - bytes);
	rv_rvc_emit(words, 0, n, comp, map, out);
	for (uint32_t i = 0; i < n; ++i) {
		if (comp[i]) {
			uint16_t half;
			memcpy(&half, out + map[i], sizeof(half));
			assert(half == comp[i]);
		} else {
			uint32_t word;
			memcpy(&word, out + map[i], sizeof(word));
			assert(word == words[i]);
		}
	}
	if (cursor < bytes) {
		uint16_t pad;
		memcpy(&pad, out + cursor, sizeof(pad));
		assert(pad == 1);
	}
}

#ifdef __CPROVER__
int main(void) {
	uint32_t words[LIMIT];
	uint32_t n = nondet_u32();
	__CPROVER_assume(n <= LIMIT);
	for (unsigned i = 0; i < LIMIT; ++i)
		words[i] = nondet_u32();
	uint64_t pin = nondet_u64(), align = nondet_u64();
	check_plan(words + (LIMIT - n), n, nondet_bool() ? &pin : NULL, nondet_bool() ? &align : NULL);
	return 0;
}
#else
int main(void) {
	/* All triples of compressible, ordinary, vector and vector-memory
		words, with every independent pin and alignment bitmap. */
	static const uint32_t kinds[] = {
		0x13, 0x00150513, RV_JAL, RV_VECTOR, 0x77, RV_FLOAD, 0x5027, 0x00013087
	};
	uint32_t words[LIMIT];
	assert(rv_try_compress(0x13) == 1);
	check_plan(words, 0, NULL, NULL);
	for (unsigned triple = 0; triple < 512; ++triple) {
		for (unsigned i = 0; i < 3; ++i)
			words[i] = kinds[(triple >> (3 * i)) & 7u];
		for (uint64_t pin = 0; pin < 8; ++pin)
			for (uint64_t align = 0; align < 8; ++align)
				check_plan(words, 3, &pin, &align);
	}
	/* Force a rollback spanning a bitmap boundary, then exercise every
		length and both optional bitmaps on a mixture of arbitrary words. */
	for (unsigned i = 0; i < LIMIT; ++i)
		words[i] = RV_JAL;
	words[62] = RV_IMM;
	words[65] = RV_VECTOR;
	check_plan(words, LIMIT, NULL, NULL);
	uint64_t pin[] = {UINT64_C(1) << 63, 1, 2};
	uint64_t align[] = {0, 3, 1};
	uint32_t state = 1;
	for (unsigned n = 1; n <= LIMIT; ++n) {
		for (unsigned i = 0; i < n; ++i) {
			state = state * 1664525u + 1013904223u;
			words[i] = i % 3 ? kinds[state & 7u] : state;
		}
		check_plan(words, n, pin, align);
		check_plan(words, n, NULL, align);
		check_plan(words, n, pin, NULL);
		check_plan(words, n, NULL, NULL);
	}
	puts("RVC passed 32768 masked triples and lengths 0..130");
	return 0;
}
#endif
