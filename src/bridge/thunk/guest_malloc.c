#define _GNU_SOURCE
#include "bridge/thunk/thunk_libc_internal.h"
#include "core/host/linux/host.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum {
	C64_GM_SLAB_SHIFT = 16u,
	C64_GM_SLAB_SIZE = 1u << C64_GM_SLAB_SHIFT,
	C64_GM_HDR_SIZE = 64u,
	C64_GM_CLASSES = 32u,
	C64_GM_MAX_SMALL = 16384u,
	C64_GM_CLS_FREE = 0xfffeu,
	C64_GM_CLS_LARGE = 0xffffu,
	C64_GM_SLABS = 65536u, /* 4 GiB / 64 KiB */
	C64_GM_BITMAP_WORDS = C64_GM_SLABS / 64u,
};

static const uint64_t C64_GM_BASE = UINT64_C(0x600000000);
static const uint64_t C64_GM_SPAN = (uint64_t)C64_GM_SLABS * C64_GM_SLAB_SIZE;
static const uint64_t C64_GM_LIMIT = UINT64_C(0x600000000) + (uint64_t)C64_GM_SLABS * C64_GM_SLAB_SIZE;

static_assert((UINT64_C(0x600000000) >> 32) == C64_GM_BASE_HI32);

static const uint32_t gm_class_size[C64_GM_CLASSES] = {
	16,   32,   48,   64,   80,   96,   112,  128,
	160,  192,  224,  256,  320,  384,  448,  512,
	640,  768,  896,  1024, 1280, 1536, 1792, 2048,
	2560, 3072, 3584, 4096, 5120, 6144, 8192, 16384,
};

#define GM_RECIP(sz) ((uint32_t)((UINT64_C(0x100000000) + (uint64_t)(sz) - 1u) / (uint64_t)(sz)))
static const uint32_t gm_class_recip[C64_GM_CLASSES] = {
	GM_RECIP(16),   GM_RECIP(32),   GM_RECIP(48),   GM_RECIP(64),
	GM_RECIP(80),   GM_RECIP(96),   GM_RECIP(112),  GM_RECIP(128),
	GM_RECIP(160),  GM_RECIP(192),  GM_RECIP(224),  GM_RECIP(256),
	GM_RECIP(320),  GM_RECIP(384),  GM_RECIP(448),  GM_RECIP(512),
	GM_RECIP(640),  GM_RECIP(768),  GM_RECIP(896),  GM_RECIP(1024),
	GM_RECIP(1280), GM_RECIP(1536), GM_RECIP(1792), GM_RECIP(2048),
	GM_RECIP(2560), GM_RECIP(3072), GM_RECIP(3584), GM_RECIP(4096),
	GM_RECIP(5120), GM_RECIP(6144), GM_RECIP(8192), GM_RECIP(16384),
};
#undef GM_RECIP

static inline bool gm_offset_aligned(uint32_t d, unsigned cls) {
	uint32_t csz = gm_class_size[cls];
	uint32_t q = (uint32_t)(((uint64_t)d * gm_class_recip[cls]) >> 32);
	return q * csz == d;
}

typedef struct {
	uint64_t magic;
	uint64_t free_head;
	uint64_t next_slab;
	uint64_t prev_slab;
	uint32_t bump;
	uint32_t large_bytes;
	uint16_t size_class;
	uint16_t live_count;
	uint8_t in_partial;
	uint8_t is_virgin;
	uint16_t pad;
} c64_gm_slab;

static_assert(sizeof(c64_gm_slab) <= C64_GM_HDR_SIZE);
static_assert(offsetof(c64_gm_slab, magic) == C64_GM_SLAB_MAGIC_OFF);
static_assert(offsetof(c64_gm_slab, size_class) == C64_GM_SLAB_CLASS_OFF);

typedef struct c64_gmalloc {
	c64_gm_fast_cache fast;
	pthread_mutex_t lock;
	uint64_t magic;
	uint64_t cursor;
	uint64_t total_mapped;
	uint64_t partial[C64_GM_CLASSES];
	uint64_t free_slab_head;
	uint64_t large_avail;
	uint64_t large_avail_bytes;
	uint64_t want_grow_bytes;
	uint64_t want_large_bytes;
	uint64_t want_free_addr;
	uint64_t want_free_bytes;
	bool exhausted;
	bool large_oom;
	uint64_t slab_bits[C64_GM_BITMAP_WORDS];
} c64_gmalloc;

static_assert(offsetof(c64_gmalloc, fast) == 0);

static inline unsigned gm_size_to_class(uint64_t sz) {
	if (sz <= 16u)
		return 0u;
	if (sz <= 128u)
		return (unsigned)((sz - 1u) >> 4);
	if (sz <= 256u)
		return 8u + (unsigned)((sz - 129u) >> 5);
	if (sz <= 512u)
		return 12u + (unsigned)((sz - 257u) >> 6);
	if (sz <= 1024u)
		return 16u + (unsigned)((sz - 513u) >> 7);
	if (sz <= 2048u)
		return 20u + (unsigned)((sz - 1025u) >> 8);
	if (sz <= 4096u)
		return 24u + (unsigned)((sz - 2049u) >> 9);
	if (sz <= 5120u)
		return 28u;
	if (sz <= 6144u)
		return 29u;
	if (sz <= 8192u)
		return 30u;
	return 31u;
}

static inline bool gm_vm_eligible(const c64_vm *vm) {
	return vm && !vm->remote && vm->direct.mapping && vm->direct.bias == 0 &&
		!vm->custom_malloc && vm->anon_alloc != nullptr &&
		c64_vm_aperture(vm) >= C64_GM_LIMIT;
}

[[gnu::noinline]] static c64_gmalloc *gm_ensure_slow(c64_vm *vm) {
	if (!gm_vm_eligible(vm))
		return nullptr;
	c64_gmalloc *gm = __atomic_load_n(&vm->gmalloc, __ATOMIC_ACQUIRE);
	if (gm)
		return gm;
	c64_gmalloc *fresh = calloc(1, sizeof(*fresh));
	if (!fresh)
		return nullptr;
	pthread_mutex_init(&fresh->lock, nullptr);
	uint64_t m = 0;
	if (c64_host_entropy((uint8_t *)&m, sizeof(m), 0) != (int64_t)sizeof(m) || !m)
		m = (uint64_t)(uintptr_t)fresh ^ UINT64_C(0x9e3779b97f4a7c15);
	fresh->magic = m;
	fresh->fast.magic = m;
	fresh->fast.slab_bits = fresh->slab_bits;
	fresh->cursor = C64_GM_BASE;
	void *expected = nullptr;
	if (!__atomic_compare_exchange_n(&vm->gmalloc, &expected, fresh, false,
									__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		pthread_mutex_destroy(&fresh->lock);
		free(fresh);
		return (c64_gmalloc *)expected;
	}
	return fresh;
}

void c64_gmalloc_prepare(c64_vm *vm) {
	(void)gm_ensure_slow(vm);
}

static inline uint64_t gm_owned_slab_va(const c64_gmalloc *gm, uint64_t addr) {
	if (addr < C64_GM_BASE)
		return 0;
	uint64_t off = addr - C64_GM_BASE;
	if (off >= C64_GM_SPAN)
		return 0;
	uint64_t idx = off >> C64_GM_SLAB_SHIFT;
	uint64_t word = __atomic_load_n(&gm->slab_bits[idx >> 6], __ATOMIC_ACQUIRE);
	if (!(word & (UINT64_C(1) << (idx & 63u))))
		return 0;
	return addr & ~(uint64_t)(C64_GM_SLAB_SIZE - 1u);
}

static inline void gm_push_partial(c64_gmalloc *gm, unsigned cls, uint64_t sva, c64_gm_slab *s) {
	uint64_t head = gm->partial[cls];
	s->prev_slab = 0;
	s->next_slab = head;
	s->in_partial = 1u;
	if (head)
		((c64_gm_slab *)(uintptr_t)head)->prev_slab = sva;
	gm->partial[cls] = sva;
}

static inline void gm_unlink_partial(c64_gmalloc *gm, unsigned cls, c64_gm_slab *s) {
	if (!s->in_partial)
		return;
	uint64_t prev = s->prev_slab;
	uint64_t next = s->next_slab;
	if (prev)
		((c64_gm_slab *)(uintptr_t)prev)->next_slab = next;
	else
		gm->partial[cls] = next;
	if (next)
		((c64_gm_slab *)(uintptr_t)next)->prev_slab = prev;
	s->prev_slab = 0;
	s->next_slab = 0;
	s->in_partial = 0;
}

static inline uint64_t gm_cache_pop(c64_gm_fast_cache *cache, unsigned cls) {
	uint64_t fp = cache->head[cls];
	if (!fp)
		return 0;
	cache->head[cls] = *(const uint64_t *)(uintptr_t)fp;
	if (cache->count[cls])
		--cache->count[cls];
	return fp;
}

static inline void gm_refill_cache_from_slab(c64_gm_fast_cache *cache, unsigned cls, uint64_t sva,
											c64_gm_slab *s, uint32_t csz) {
	unsigned half = C64_GM_FAST_CAP / 2u;
	unsigned cur = cache->count[cls];
	if (cur >= half)
		return;
	unsigned want = cls < 8u ? 128u : 64u;
	if (want > half - cur)
		want = half - cur;
	uint64_t head = cache->head[cls];
	unsigned added = 0;
	while (added < want && s->free_head) {
		uint64_t q = s->free_head;
		s->free_head = *(const uint64_t *)(uintptr_t)q;
		*(uint64_t *)(uintptr_t)q = head;
		head = q;
		++added;
	}
	uint32_t bump = s->bump;
	while (added < want && bump + csz <= C64_GM_SLAB_SIZE) {
		uint64_t q = sva + bump;
		bump += csz;
		*(uint64_t *)(uintptr_t)q = head;
		head = q;
		++added;
	}
	if (added) {
		s->bump = bump;
		s->live_count = (uint16_t)(s->live_count + added);
		cache->head[cls] = head;
		cache->count[cls] = (uint16_t)(cur + added);
	}
}

/* Returns: 0 = fallback to guest glibc, 2 = need grow exit, >= C64_GM_BASE = allocated pointer. */
[[gnu::always_inline]] static inline uint64_t gm_alloc_small_fast(c64_vm *vm, c64_gmalloc *gm,
																c64_gm_fast_cache *cache,
																uint64_t size, bool zero) {
	if (__builtin_expect(size > C64_GM_MAX_SMALL || gm->exhausted, 0))
		return 0;
	unsigned cls = gm_size_to_class(size);
	if (cache && cls < C64_GM_FAST_CLASSES && cache->head[cls]) {
		uint64_t fp = gm_cache_pop(cache, cls);
		if (zero)
			memset((void *)(uintptr_t)fp, 0, size);
		return fp;
	}
	uint32_t csz = gm_class_size[cls];
	uint64_t sva = gm->partial[cls];
	c64_gm_slab *s;
	if (__builtin_expect(sva != 0, 1)) {
		s = (c64_gm_slab *)(uintptr_t)sva;
	} else {
		sva = gm->free_slab_head;
		if (__builtin_expect(!sva, 0)) {
			uint64_t mapped = gm->total_mapped;
			uint64_t grow = mapped < (UINT64_C(1) << 20) ? UINT64_C(262144)
							: mapped < (UINT64_C(4) << 20) ? (UINT64_C(1) << 20)
							: mapped < (UINT64_C(32) << 20) ? (UINT64_C(4) << 20)
							: (UINT64_C(8) << 20);
			if (grow > gm->want_grow_bytes)
				gm->want_grow_bytes = grow;
			__atomic_store_n(&vm->gmalloc_grow_pending, true, __ATOMIC_RELEASE);
			return 2;
		}
		s = (c64_gm_slab *)(uintptr_t)sva;
		gm->free_slab_head = s->next_slab;
		__atomic_store_n(&s->size_class, (uint16_t)cls, __ATOMIC_RELEASE);
		s->live_count = 0;
		s->free_head = 0;
		s->bump = C64_GM_HDR_SIZE;
		gm_push_partial(gm, cls, sva, s);
	}
	uint64_t p = s->free_head;
	bool from_virgin = false;
	if (p) {
		s->free_head = *(const uint64_t *)(uintptr_t)p;
	} else {
		p = sva + s->bump;
		s->bump += csz;
		from_virgin = s->is_virgin != 0;
	}
	++s->live_count;
	if (cache && cls < C64_GM_FAST_CLASSES && (!zero || !s->is_virgin))
		gm_refill_cache_from_slab(cache, cls, sva, s, csz);
	if (__builtin_expect(!s->free_head && s->bump + csz > C64_GM_SLAB_SIZE, 0))
		gm_unlink_partial(gm, cls, s);
	if (zero && !from_virgin)
		memset((void *)(uintptr_t)p, 0, size);
	return p;
}

[[gnu::noinline]] static uint64_t gm_free_large_slow(c64_vm *vm, c64_gmalloc *gm, uint64_t sva,
													c64_gm_slab *s, uint64_t p) {
	if (p != sva + C64_GM_HDR_SIZE)
		return 0;
	uint64_t lbytes = s->large_bytes;
	if (lbytes <= (UINT64_C(4) << 20)) {
		for (uint64_t off = 0; off < lbytes; off += C64_GM_SLAB_SIZE) {
			uint64_t cva = sva + off;
			c64_gm_slab *cs = (c64_gm_slab *)(uintptr_t)cva;
			cs->magic = gm->magic;
			__atomic_store_n(&cs->size_class, C64_GM_CLS_FREE, __ATOMIC_RELEASE);
			cs->live_count = 0;
			cs->in_partial = 0;
			cs->is_virgin = 0;
			cs->free_head = 0;
			cs->bump = C64_GM_HDR_SIZE;
			cs->prev_slab = 0;
			cs->next_slab = gm->free_slab_head;
			gm->free_slab_head = cva;
		}
		return 1;
	}
	if (vm->anon_free) {
		if (gm->want_free_bytes) {
			__atomic_store_n(&vm->gmalloc_grow_pending, true, __ATOMIC_RELEASE);
			return 2;
		}
		uint64_t start_idx = (sva - C64_GM_BASE) >> C64_GM_SLAB_SHIFT;
		uint64_t nslabs = lbytes >> C64_GM_SLAB_SHIFT;
		for (uint64_t k = 0; k < nslabs; ++k) {
			uint64_t idx = start_idx + k;
			__atomic_fetch_and(&gm->slab_bits[idx >> 6], ~(UINT64_C(1) << (idx & 63u)),
							__ATOMIC_RELEASE);
		}
		s->magic = 0;
		gm->want_free_addr = sva;
		gm->want_free_bytes = lbytes;
		__atomic_store_n(&vm->gmalloc_grow_pending, true, __ATOMIC_RELEASE);
		return 1;
	}
	return 1;
}

[[gnu::always_inline]] static inline uint64_t gm_free_fast(c64_vm *vm, c64_gmalloc *gm,
															uint64_t p, unsigned *cls_out) {
	if (cls_out)
		*cls_out = C64_GM_CLASSES;
	if (!p)
		return 1;
	uint64_t sva = gm_owned_slab_va(gm, p);
	if (__builtin_expect(!sva, 0))
		return 0;
	c64_gm_slab *s = (c64_gm_slab *)(uintptr_t)sva;
	if (__builtin_expect(s->magic != gm->magic, 0))
		return 0;
	uint16_t cls = s->size_class;
	if (__builtin_expect(cls >= C64_GM_CLASSES, 0)) {
		if (cls == C64_GM_CLS_LARGE)
			return gm_free_large_slow(vm, gm, sva, s, p);
		return 0;
	}
	uint64_t rel = p - sva;
	if (__builtin_expect(rel < C64_GM_HDR_SIZE ||
						!gm_offset_aligned((uint32_t)(rel - C64_GM_HDR_SIZE), cls),
						0))
		return 0;
	if (cls_out)
		*cls_out = cls;
	*(uint64_t *)(uintptr_t)p = s->free_head;
	s->free_head = p;
	if (s->live_count)
		--s->live_count;
	if (__builtin_expect(s->live_count == 0u, 0)) {
		if (gm->partial[cls] != sva || s->next_slab != 0) {
			gm_unlink_partial(gm, cls, s);
			__atomic_store_n(&s->size_class, C64_GM_CLS_FREE, __ATOMIC_RELEASE);
			s->is_virgin = 0;
			s->free_head = 0;
			s->bump = C64_GM_HDR_SIZE;
			s->next_slab = gm->free_slab_head;
			gm->free_slab_head = sva;
		} else {
			s->is_virgin = 0;
			s->free_head = 0;
			s->bump = C64_GM_HDR_SIZE;
		}
	} else if (__builtin_expect(!s->in_partial, 0)) {
		gm_push_partial(gm, cls, sva, s);
	}
	return 1;
}

static void gm_drain_cache_class(c64_vm *vm, c64_gmalloc *gm, c64_gm_fast_cache *cache,
								unsigned cls, unsigned limit) {
	(void)vm;
	uint64_t head = cache->head[cls];
	unsigned count = cache->count[cls];
	unsigned n = 0;
	while (n < limit && head) {
		uint64_t q = head;
		head = *(const uint64_t *)(uintptr_t)q;
		++n;
		uint64_t sva = q & ~(uint64_t)(C64_GM_SLAB_SIZE - 1u);
		c64_gm_slab *s = (c64_gm_slab *)(uintptr_t)sva;
		*(uint64_t *)(uintptr_t)q = s->free_head;
		s->free_head = q;
		if (s->live_count)
			--s->live_count;
		if (__builtin_expect(s->live_count == 0u, 0)) {
			if (gm->partial[cls] != sva || s->next_slab != 0) {
				gm_unlink_partial(gm, cls, s);
				__atomic_store_n(&s->size_class, C64_GM_CLS_FREE, __ATOMIC_RELEASE);
				s->is_virgin = 0;
				s->free_head = 0;
				s->bump = C64_GM_HDR_SIZE;
				s->next_slab = gm->free_slab_head;
				gm->free_slab_head = sva;
			} else {
				s->is_virgin = 0;
				s->free_head = 0;
				s->bump = C64_GM_HDR_SIZE;
			}
		} else if (__builtin_expect(!s->in_partial, 0)) {
			gm_push_partial(gm, cls, sva, s);
		}
	}
	cache->head[cls] = head;
	cache->count[cls] = (uint16_t)(count > n ? count - n : 0u);
}

[[gnu::noinline]] static uint64_t gm_realloc_slow(c64_native_frame *f, c64_vm *vm, c64_gmalloc *gm,
												c64_gm_fast_cache *cache, uint64_t p,
												uint64_t new_sz) {
	if (!p) {
		uint64_t r = gm_alloc_small_fast(vm, gm, cache, new_sz, false);
		if (r >= C64_GM_BASE) {
			f->thunk_ret = r;
			return 1;
		}
		return r;
	}
	uint64_t sva = gm_owned_slab_va(gm, p);
	if (!sva)
		return 0;
	c64_gm_slab *s = (c64_gm_slab *)(uintptr_t)sva;
	if (s->magic != gm->magic)
		return 0;
	if (new_sz == 0) {
		(void)gm_free_fast(vm, gm, p, nullptr);
		f->thunk_ret = 0;
		return 1;
	}
	uint64_t old_cap = 0;
	if (s->size_class == C64_GM_CLS_LARGE) {
		if (p != sva + C64_GM_HDR_SIZE)
			return 0;
		old_cap = (uint64_t)s->large_bytes - C64_GM_HDR_SIZE;
		if (new_sz <= old_cap && new_sz >= old_cap / 2u) {
			f->thunk_ret = p;
			return 1;
		}
	} else if (s->size_class < C64_GM_CLASSES) {
		old_cap = gm_class_size[s->size_class];
		if (new_sz <= old_cap && (new_sz >= old_cap / 2u || old_cap <= 32u)) {
			f->thunk_ret = p;
			return 1;
		}
	} else {
		return 0;
	}
	uint64_t dst = 0;
	if (new_sz <= C64_GM_MAX_SMALL) {
		uint64_t r = gm_alloc_small_fast(vm, gm, cache, new_sz, false);
		if (r < C64_GM_BASE)
			return r;
		dst = r;
	} else {
		uint64_t need = (new_sz + C64_GM_HDR_SIZE + C64_GM_SLAB_SIZE - 1u) &
						~(uint64_t)(C64_GM_SLAB_SIZE - 1u);
		if (need < new_sz) {
			f->thunk_ret = 0;
			return 1;
		}
		if (gm->large_avail && gm->large_avail_bytes >= need) {
			uint64_t lva = gm->large_avail;
			uint64_t lbytes = gm->large_avail_bytes;
			gm->large_avail = 0;
			gm->large_avail_bytes = 0;
			c64_gm_slab *ls = (c64_gm_slab *)(uintptr_t)lva;
			ls->magic = gm->magic;
			__atomic_store_n(&ls->size_class, C64_GM_CLS_LARGE, __ATOMIC_RELEASE);
			ls->large_bytes = (uint32_t)lbytes;
			ls->live_count = 1;
			ls->in_partial = 0;
			dst = lva + C64_GM_HDR_SIZE;
		} else if (gm->large_oom || need > UINT32_MAX) {
			gm->large_oom = false;
			f->thunk_ret = 0;
			return 1;
		} else {
			if (need > gm->want_large_bytes)
				gm->want_large_bytes = need;
			__atomic_store_n(&vm->gmalloc_grow_pending, true, __ATOMIC_RELEASE);
			return 2;
		}
	}
	uint64_t copy_n = old_cap < new_sz ? old_cap : new_sz;
	memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)p, (size_t)copy_n);
	(void)gm_free_fast(vm, gm, p, nullptr);
	f->thunk_ret = dst;
	return 1;
}

void c64_gmalloc_grow(c64_vm *vm) {
	if (!vm || !vm->anon_alloc)
		return;
	c64_gmalloc *gm = __atomic_load_n(&vm->gmalloc, __ATOMIC_ACQUIRE);
	if (!gm) {
		__atomic_store_n(&vm->gmalloc_grow_pending, false, __ATOMIC_RELEASE);
		return;
	}
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	if (threaded)
		pthread_mutex_lock(&gm->lock);
	uint64_t wgrow = gm->want_grow_bytes;
	uint64_t wlarge = gm->want_large_bytes;
	uint64_t wfree_a = gm->want_free_addr;
	uint64_t wfree_b = gm->want_free_bytes;
	uint64_t hint = gm->cursor;
	gm->want_grow_bytes = 0;
	gm->want_large_bytes = 0;
	gm->want_free_addr = 0;
	gm->want_free_bytes = 0;
	__atomic_store_n(&vm->gmalloc_grow_pending, false, __ATOMIC_RELEASE);
	if (threaded)
		pthread_mutex_unlock(&gm->lock);

	if (wfree_b && vm->anon_free)
		vm->anon_free(vm->anon_ctx, wfree_a, (size_t)wfree_b);

	uint64_t grow_va = 0, large_va = 0;
	if (wgrow) {
		grow_va = vm->anon_alloc(vm->anon_ctx, hint, C64_GM_LIMIT, (size_t)wgrow);
		if (grow_va)
			hint = grow_va + wgrow;
	}
	if (wlarge) {
		large_va = vm->anon_alloc(vm->anon_ctx, hint, C64_GM_LIMIT, (size_t)wlarge);
		if (large_va)
			hint = large_va + wlarge;
	}

	if (threaded)
		pthread_mutex_lock(&gm->lock);
	if (wgrow) {
		if (grow_va && grow_va >= C64_GM_BASE && grow_va + wgrow <= C64_GM_LIMIT) {
			uint64_t nslabs = wgrow >> C64_GM_SLAB_SHIFT;
			uint64_t base_idx = (grow_va - C64_GM_BASE) >> C64_GM_SLAB_SHIFT;
			for (uint64_t k = 0; k < nslabs; ++k) {
				uint64_t idx = base_idx + k;
				uint64_t sva = grow_va + (k << C64_GM_SLAB_SHIFT);
				c64_gm_slab *s = (c64_gm_slab *)(uintptr_t)sva;
				s->magic = gm->magic;
				__atomic_store_n(&s->size_class, C64_GM_CLS_FREE, __ATOMIC_RELEASE);
				s->is_virgin = 1u;
				s->next_slab = gm->free_slab_head;
				gm->free_slab_head = sva;
				__atomic_fetch_or(&gm->slab_bits[idx >> 6], UINT64_C(1) << (idx & 63u),
								__ATOMIC_RELEASE);
			}
			if (grow_va + wgrow > gm->cursor)
				gm->cursor = grow_va + wgrow;
			gm->total_mapped += wgrow;
		} else {
			gm->exhausted = true;
		}
	}
	if (wlarge) {
		if (large_va && large_va >= C64_GM_BASE && large_va + wlarge <= C64_GM_LIMIT) {
			uint64_t nslabs = wlarge >> C64_GM_SLAB_SHIFT;
			uint64_t base_idx = (large_va - C64_GM_BASE) >> C64_GM_SLAB_SHIFT;
			for (uint64_t k = 0; k < nslabs; ++k) {
				uint64_t idx = base_idx + k;
				__atomic_fetch_or(&gm->slab_bits[idx >> 6], UINT64_C(1) << (idx & 63u),
								__ATOMIC_RELEASE);
			}
			if (large_va + wlarge > gm->cursor)
				gm->cursor = large_va + wlarge;
			gm->total_mapped += wlarge;
			if (!gm->large_avail) {
				gm->large_avail = large_va;
				gm->large_avail_bytes = wlarge;
			}
		} else {
			gm->large_oom = true;
		}
	}
	if (threaded)
		pthread_mutex_unlock(&gm->lock);
}

void c64_gmalloc_drain(c64_vm *vm, c64_gm_fast_cache *cache) {
	if (!vm || !cache)
		return;
	c64_gmalloc *gm = __atomic_load_n(&vm->gmalloc, __ATOMIC_ACQUIRE);
	if (!gm || cache->magic != gm->magic) {
		memset(cache, 0, sizeof(*cache));
		return;
	}
	bool any = false;
	for (unsigned cls = 0; cls < C64_GM_FAST_CLASSES; ++cls) {
		if (cache->head[cls]) {
			any = true;
			break;
		}
	}
	if (!any) {
		memset(cache, 0, sizeof(*cache));
		return;
	}
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	if (threaded)
		pthread_mutex_lock(&gm->lock);
	for (unsigned cls = 0; cls < C64_GM_FAST_CLASSES; ++cls) {
		if (cache->head[cls])
			gm_drain_cache_class(vm, gm, cache, cls, UINT32_MAX);
	}
	if (threaded)
		pthread_mutex_unlock(&gm->lock);
	memset(cache, 0, sizeof(*cache));
}

void c64_gmalloc_destroy(c64_vm *vm) {
	if (!vm)
		return;
	c64_gmalloc *gm = __atomic_exchange_n(&vm->gmalloc, nullptr, __ATOMIC_ACQ_REL);
	if (!gm)
		return;
	pthread_mutex_destroy(&gm->lock);
	free(gm);
}

void c64_gmalloc_clone(const c64_vm *src, c64_vm *dst) {
	if (!src || !dst)
		return;
	const c64_gmalloc *sgm = __atomic_load_n(&src->gmalloc, __ATOMIC_ACQUIRE);
	if (!sgm)
		return;
	c64_gmalloc *dgm = malloc(sizeof(*dgm));
	if (!dgm)
		return;
	memcpy(dgm, sgm, sizeof(*dgm));
	dgm->fast.slab_bits = dgm->slab_bits;
	pthread_mutex_init(&dgm->lock, nullptr);
	__atomic_store_n(&dst->gmalloc, dgm, __ATOMIC_RELEASE);
}

[[gnu::noinline]] static uint64_t gm_calloc_unlocked(c64_native_frame *f, c64_vm *vm,
													c64_gmalloc *gm, c64_gm_fast_cache *cache,
													uint64_t x0, uint64_t x1) {
	if (!x0 || !x1) {
		uint64_t r = gm_alloc_small_fast(vm, gm, cache, 0, true);
		if (r >= C64_GM_BASE) {
			f->thunk_ret = r;
			return 1;
		}
		return r;
	}
	if (x1 <= C64_GM_MAX_SMALL / x0) {
		uint64_t r = gm_alloc_small_fast(vm, gm, cache, x0 * x1, true);
		if (r >= C64_GM_BASE) {
			f->thunk_ret = r;
			return 1;
		}
		return r;
	}
	return 0;
}

static inline uint64_t gm_dispatch_unlocked(c64_native_frame *f, c64_vm *vm, c64_gmalloc *gm,
											c64_gm_fast_cache *cache, uint64_t x0, uint64_t x1,
											uint64_t x2, uint64_t kind) {
	switch (kind) {
	case C64_LIBC_MALLOC: {
		uint64_t r = gm_alloc_small_fast(vm, gm, cache, x0, false);
		if (__builtin_expect(r >= C64_GM_BASE, 1)) {
			f->thunk_ret = r;
			return 1;
		}
		return r;
	}
	case C64_LIBC_OP_NEW:
	case C64_LIBC_OP_NEW_NOTHROW: {
		uint64_t r = gm_alloc_small_fast(vm, gm, cache, x0 ? x0 : 1u, false);
		if (__builtin_expect(r >= C64_GM_BASE, 1)) {
			f->thunk_ret = r;
			return 1;
		}
		return r;
	}
	case C64_LIBC_FREE: {
		unsigned freed_cls = C64_GM_CLASSES;
		uint64_t r = gm_free_fast(vm, gm, x0, &freed_cls);
		if (__builtin_expect(r == 1, 1)) {
			if (cache && freed_cls < C64_GM_FAST_CLASSES &&
				cache->count[freed_cls] >= C64_GM_FAST_CAP)
				gm_drain_cache_class(vm, gm, cache, freed_cls, C64_GM_FAST_CAP / 2u);
			f->thunk_ret = 0;
		}
		return r;
	}
	case C64_LIBC_CALLOC:
		return gm_calloc_unlocked(f, vm, gm, cache, x0, x1);
	case C64_LIBC_REALLOC:
		return gm_realloc_slow(f, vm, gm, cache, x0, x1);
	case C64_LIBC_REALLOCARRAY:
		if (!x1 || !x2)
			return gm_realloc_slow(f, vm, gm, cache, x0, 0);
		if (x2 <= UINT64_MAX / x1)
			return gm_realloc_slow(f, vm, gm, cache, x0, x1 * x2);
		return 0;
	case C64_LIBC_MALLOC_USABLE_SIZE: {
		if (!x0) {
			f->thunk_ret = 0;
			return 1;
		}
		uint64_t sva = gm_owned_slab_va(gm, x0);
		if (sva) {
			const c64_gm_slab *s = (const c64_gm_slab *)(uintptr_t)sva;
			if (s->magic == gm->magic) {
				if (s->size_class == C64_GM_CLS_LARGE && x0 == sva + C64_GM_HDR_SIZE) {
					f->thunk_ret = (uint64_t)s->large_bytes - C64_GM_HDR_SIZE;
					return 1;
				}
				if (s->size_class < C64_GM_CLASSES) {
					f->thunk_ret = gm_class_size[s->size_class];
					return 1;
				}
			}
		}
		return 0;
	}
	default:
		return 0;
	}
}

[[gnu::noinline]] static uint64_t gm_dispatch_threaded(c64_native_frame *f, c64_vm *vm,
													c64_gmalloc *gm, c64_gm_fast_cache *cache,
													uint64_t x0, uint64_t x1, uint64_t x2,
													uint64_t kind) {
	pthread_mutex_lock(&gm->lock);
	uint64_t ret = gm_dispatch_unlocked(f, vm, gm, cache, x0, x1, x2, kind);
	pthread_mutex_unlock(&gm->lock);
	return ret;
}

[[gnu::noinline]] static uint64_t gm_ensure_and_dispatch(c64_native_frame *f, c64_vm *vm,
														uint64_t x0, uint64_t x1, uint64_t x2,
														uint64_t kind) {
	c64_gmalloc *gm = gm_ensure_slow(vm);
	if (!gm || f->bias != 0)
		return 0;
	c64_gm_fast_cache *cache = (c64_gm_fast_cache *)(uintptr_t)f->slots[RV_GM_FAST_SLOT];
	if (cache && cache->magic != gm->magic)
		cache = nullptr;
	if (__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE))
		return gm_dispatch_threaded(f, vm, gm, cache, x0, x1, x2, kind);
	return gm_dispatch_unlocked(f, vm, gm, cache, x0, x1, x2, kind);
}

[[gnu::noinline]] uint64_t c64_thunk_dispatch_gmalloc(c64_native_frame *f, c64_vm *vm,
													uint64_t x0, uint64_t x1, uint64_t x2,
													uint64_t kind) {
	c64_gmalloc *gm = __atomic_load_n(&vm->gmalloc, __ATOMIC_ACQUIRE);
	if (__builtin_expect(!gm, 0))
		return gm_ensure_and_dispatch(f, vm, x0, x1, x2, kind);
	if (__builtin_expect(f->bias != 0, 0))
		return 0;
	c64_gm_fast_cache *cache = (c64_gm_fast_cache *)(uintptr_t)f->slots[RV_GM_FAST_SLOT];
	if (cache) {
		if (kind == C64_LIBC_CALLOC) {
			uint64_t sz = (!x0 || !x1) ? 0u : (x1 <= C64_GM_FAST_MAX / x0 ? x0 * x1 : C64_GM_FAST_MAX + 1u);
			if (sz <= C64_GM_FAST_MAX) {
				unsigned cls = gm_size_to_class(sz);
				if (cache->head[cls]) {
					uint64_t fp = gm_cache_pop(cache, cls);
					if (sz)
						memset((void *)(uintptr_t)fp, 0, sz);
					f->thunk_ret = fp;
					return 1;
				}
			}
		} else if ((kind == C64_LIBC_MALLOC || kind == C64_LIBC_OP_NEW ||
					kind == C64_LIBC_OP_NEW_NOTHROW) && x0 <= C64_GM_FAST_MAX) {
			unsigned cls = gm_size_to_class(x0);
			if (cache->head[cls]) {
				f->thunk_ret = gm_cache_pop(cache, cls);
				return 1;
			}
		}
	}
	if (__builtin_expect(__atomic_load_n(&vm->threaded, __ATOMIC_RELAXED), 0))
		return gm_dispatch_threaded(f, vm, gm, cache, x0, x1, x2, kind);
	return gm_dispatch_unlocked(f, vm, gm, cache, x0, x1, x2, kind);
}
