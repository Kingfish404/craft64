#include "os/format/elf/elf.h"
#include "core/abi/aarch64_caps.h"
#include "core/base/endian.h"
#include "core/vm/vm.h"
#include <stdlib.h>
#include <string.h>

static uint32_t elf_sysv_hash(const char *name) {
	uint32_t h = 0;
	for (const unsigned char *s = (const unsigned char *)name; *s; ++s) {
		h = (h << 4) + *s;
		uint32_t g = h & UINT32_C(0xf0000000);
		if (g)
			h ^= g >> 24;
		h &= ~g;
	}
	return h;
}

static void build_vdso_page(uint8_t page[C64_PAGE_SIZE]) {
	memset(page, 0, C64_PAGE_SIZE);
	/* ELF64 header (ET_DYN, EM_AARCH64) */
	page[0] = 0x7f; page[1] = 'E'; page[2] = 'L'; page[3] = 'F';
	page[4] = 2; page[5] = 1; page[6] = 1;
	c64_store_le16(page + 16, 3);     /* ET_DYN */
	c64_store_le16(page + 18, 183);   /* EM_AARCH64 */
	c64_store_le32(page + 20, 1);     /* EV_CURRENT */
	c64_store_le64(page + 32, 0x40);  /* e_phoff */
	c64_store_le16(page + 52, 64);    /* e_ehsize */
	c64_store_le16(page + 54, 56);    /* e_phentsize */
	c64_store_le16(page + 56, 2);     /* e_phnum */
	/* Phdr[0]: PT_LOAD RX */
	c64_store_le32(page + 0x40 + 0, 1);
	c64_store_le32(page + 0x40 + 4, 5);
	c64_store_le64(page + 0x40 + 32, C64_PAGE_SIZE);
	c64_store_le64(page + 0x40 + 40, C64_PAGE_SIZE);
	c64_store_le64(page + 0x40 + 48, C64_PAGE_SIZE);
	/* Phdr[1]: PT_DYNAMIC R */
	c64_store_le32(page + 0x78 + 0, 2);
	c64_store_le32(page + 0x78 + 4, 4);
	c64_store_le64(page + 0x78 + 8, 0x100);
	c64_store_le64(page + 0x78 + 16, 0x100);
	c64_store_le64(page + 0x78 + 24, 0x100);
	c64_store_le64(page + 0x78 + 32, 0x100);
	c64_store_le64(page + 0x78 + 40, 0x100);
	c64_store_le64(page + 0x78 + 48, 8);
	/* .dynstr at 0x280 */
	static const char *const strs[] = {
		"linux-vdso.so.1", "LINUX_2.6.39", "__kernel_clock_gettime",
		"__kernel_gettimeofday", "__kernel_clock_getres", "__kernel_rt_sigreturn",
	};
	uint32_t stroff[6];
	uint32_t sp = 1;
	for (unsigned i = 0; i < 6; ++i) {
		size_t len = strlen(strs[i]) + 1;
		stroff[i] = sp;
		memcpy(page + 0x280 + sp, strs[i], len);
		sp += (uint32_t)len;
	}
	/* .dynamic at 0x100 */
	const uint64_t dyn[][2] = {
		{14, stroff[0]},          /* DT_SONAME */
		{4, 0x200},               /* DT_HASH */
		{5, 0x280},               /* DT_STRTAB */
		{6, 0x340},               /* DT_SYMTAB */
		{10, 0xc0},               /* DT_STRSZ */
		{11, 24},                 /* DT_SYMENT */
		{0x6ffffff0u, 0x420},     /* DT_VERSYM */
		{0x6ffffffcu, 0x440},     /* DT_VERDEF */
		{0x6ffffffdu, 2},         /* DT_VERDEFNUM */
		{0, 0},
	};
	for (unsigned i = 0; i < 10; ++i) {
		c64_store_le64(page + 0x100 + i * 16, dyn[i][0]);
		c64_store_le64(page + 0x100 + i * 16 + 8, dyn[i][1]);
	}
	/* .hash at 0x200: 1 bucket, 5 chain entries (0..4) */
	c64_store_le32(page + 0x200, 1);
	c64_store_le32(page + 0x204, 5);
	c64_store_le32(page + 0x208, 1);
	c64_store_le32(page + 0x20c, 0);
	c64_store_le32(page + 0x210, 2);
	c64_store_le32(page + 0x214, 3);
	c64_store_le32(page + 0x218, 4);
	c64_store_le32(page + 0x21c, 0);
	/* .dynsym at 0x340 */
	const uint32_t sym_val[4] = {
		C64_VDSO_CLOCK_GETTIME_OFF, C64_VDSO_GETTIMEOFDAY_OFF,
		C64_VDSO_CLOCK_GETRES_OFF, C64_VDSO_RT_SIGRETURN_OFF,
	};
	const uint32_t sym_sz[4] = {12, 12, 12, 8};
	for (unsigned i = 0; i < 4; ++i) {
		uint8_t *s = page + 0x340 + (i + 1) * 24;
		c64_store_le32(s + 0, stroff[i + 2]);
		s[4] = 0x12; /* STB_GLOBAL | STT_FUNC */
		c64_store_le16(s + 6, 1);
		c64_store_le64(s + 8, sym_val[i]);
		c64_store_le64(s + 16, sym_sz[i]);
	}
	/* .gnu.version at 0x420 */
	c64_store_le16(page + 0x420 + 0, 0);
	for (unsigned i = 1; i <= 4; ++i)
		c64_store_le16(page + 0x420 + i * 2, 2);
	/* .gnu.version_d at 0x440: Verdef[0] (base) + Verdef[1] (LINUX_2.6.39) */
	uint8_t *v0 = page + 0x440;
	c64_store_le16(v0 + 0, 1);
	c64_store_le16(v0 + 2, 1); /* VER_FLG_BASE */
	c64_store_le16(v0 + 4, 1);
	c64_store_le16(v0 + 6, 1);
	c64_store_le32(v0 + 8, elf_sysv_hash(strs[0]));
	c64_store_le32(v0 + 12, 20);
	c64_store_le32(v0 + 16, 28);
	c64_store_le32(v0 + 20, stroff[0]);
	c64_store_le32(v0 + 24, 0);
	uint8_t *v1 = page + 0x45c;
	c64_store_le16(v1 + 0, 1);
	c64_store_le16(v1 + 2, 0);
	c64_store_le16(v1 + 4, 2);
	c64_store_le16(v1 + 6, 1);
	c64_store_le32(v1 + 8, elf_sysv_hash(strs[1]));
	c64_store_le32(v1 + 12, 20);
	c64_store_le32(v1 + 16, 0);
	c64_store_le32(v1 + 20, stroff[1]);
	c64_store_le32(v1 + 24, 0);
	/* Fallback AArch64 syscall stubs */
	c64_store_le32(page + C64_VDSO_CLOCK_GETTIME_OFF + 0, 0xd2800e28u); /* mov x8, #113 */
	c64_store_le32(page + C64_VDSO_CLOCK_GETTIME_OFF + 4, 0xd4000001u); /* svc #0 */
	c64_store_le32(page + C64_VDSO_CLOCK_GETTIME_OFF + 8, 0xd65f03c0u); /* ret */
	c64_store_le32(page + C64_VDSO_GETTIMEOFDAY_OFF + 0, 0xd2801528u);  /* mov x8, #169 */
	c64_store_le32(page + C64_VDSO_GETTIMEOFDAY_OFF + 4, 0xd4000001u);  /* svc #0 */
	c64_store_le32(page + C64_VDSO_GETTIMEOFDAY_OFF + 8, 0xd65f03c0u);  /* ret */
	c64_store_le32(page + C64_VDSO_CLOCK_GETRES_OFF + 0, 0xd2800e48u);  /* mov x8, #114 */
	c64_store_le32(page + C64_VDSO_CLOCK_GETRES_OFF + 4, 0xd4000001u);  /* svc #0 */
	c64_store_le32(page + C64_VDSO_CLOCK_GETRES_OFF + 8, 0xd65f03c0u);  /* ret */
	c64_store_le32(page + C64_VDSO_RT_SIGRETURN_OFF + 0, 0xd2801168u);  /* mov x8, #139 */
	c64_store_le32(page + C64_VDSO_RT_SIGRETURN_OFF + 4, 0xd4000001u);  /* svc #0 */
}

/* Pointer words are written in their final order, while each string vector
	grows down from the top of the stack in reverse order. */
static c64_status strings(uint8_t *page, uint64_t args_bottom, size_t *cursor,
							const c64_byte_span *v, size_t count, uint8_t *pointers) {
	while (count) {
		c64_byte_span s = v[--count];
		if (s.size >= C64_STACK_STR_MAX || s.size >= *cursor)
			return C64_ERR_CAPACITY;
		if (s.size && (!s.data || memchr(s.data, 0, s.size)))
			return C64_ERR_ARGUMENT;
		*cursor -= s.size + 1;
		if (s.size)
			memcpy(page + *cursor, s.data, s.size);
		c64_store_le64(pointers + 8 * count, args_bottom + *cursor);
	}
	return C64_OK;
}

c64_status c64_elf_stack(c64_vm *vm, const c64_image_info *image, const c64_byte_span *args,
						size_t argc, const c64_byte_span *env, size_t envc,
						const uint8_t random[16], uint64_t *sp, uint64_t *random_address) {
	if (!vm || !image || !args || !argc || (envc && !env) || !random || !sp || !random_address)
		return C64_ERR_ARGUMENT;
	if (argc > C64_STACK_ARGS_MAX / 8 || envc > C64_STACK_ARGS_MAX / 8 ||
		argc + envc + 43 > C64_STACK_ARGS_MAX / 8)
		return C64_ERR_CAPACITY;
	size_t words = 43 + argc + envc;
	size_t execfn_len = (image->execfn && image->execfn[0]) ? strlen(image->execfn) : 0;
	if (execfn_len >= C64_STACK_STR_MAX)
		return C64_ERR_CAPACITY;
	size_t str_bytes = 24 + (execfn_len ? execfn_len + 1 : 0);
	for (size_t i = 0; i < argc; ++i) {
		if (args[i].size >= C64_STACK_STR_MAX || args[i].size + 1 > C64_STACK_ARGS_MAX - str_bytes)
			return C64_ERR_CAPACITY;
		str_bytes += args[i].size + 1;
	}
	for (size_t i = 0; i < envc; ++i) {
		if (env[i].size >= C64_STACK_STR_MAX || env[i].size + 1 > C64_STACK_ARGS_MAX - str_bytes)
			return C64_ERR_CAPACITY;
		str_bytes += env[i].size + 1;
	}
	size_t vec_bytes = words * 8;
	if (vec_bytes + 16 > C64_STACK_ARGS_MAX - str_bytes)
		return C64_ERR_CAPACITY;
	size_t need = str_bytes + vec_bytes + 16;
	size_t args_cap = need <= C64_STACK_ARGS ? C64_STACK_ARGS
											: ((need + C64_PAGE_SIZE - 1) & ~(size_t)(C64_PAGE_SIZE - 1));
	uint64_t args_bottom = C64_STACK_TOP - args_cap;
	uint8_t *stack = calloc(1, args_cap), *vec = calloc(words, 8);
	c64_status st = C64_ERR_NOMEM;
	c64_vm *staged = nullptr;
	if (!stack || !vec)
		goto done;
	size_t pos = args_cap;
	c64_store_le64(vec, argc);
	st = strings(stack, args_bottom, &pos, args, argc, vec + 8);
	if (st == C64_OK)
		st = strings(stack, args_bottom, &pos, env, envc, vec + 8 * (argc + 2));
	if (st != C64_OK)
		goto done;
	uint64_t execfn_ptr = c64_load_le64(vec + 8);
	if (execfn_len) {
		if (pos < execfn_len + 1) {
			st = C64_ERR_CAPACITY;
			goto done;
		}
		pos -= execfn_len + 1;
		memcpy(stack + pos, image->execfn, execfn_len);
		execfn_ptr = args_bottom + pos;
	}
	if (pos < 24 + words * 8 + 15) {
		st = C64_ERR_CAPACITY;
		goto done;
	}
	pos -= 8;
	memcpy(stack + pos, "aarch64", 8);
	uint64_t platform = args_bottom + pos;
	pos -= 16;
	memcpy(stack + pos, random, 16);
	uint64_t random_ptr = args_bottom + pos;
	c64_aarch64_caps caps = c64_aarch64_caps_resolve(image->desktop_hwcap || image->vdso != 0);
	uint64_t uid = image->use_creds ? image->uid : 0;
	uint64_t euid = image->use_creds ? image->euid : 0;
	uint64_t gid = image->use_creds ? image->gid : 0;
	uint64_t egid = image->use_creds ? image->egid : 0;
	uint64_t secure = image->use_creds && (uid != euid || gid != egid) ? 1u : 0u;
	const uint64_t aux[] = {3,  image->phdr,
							4,  56,
							5,  image->phnum,
							6,  C64_PAGE_SIZE,
							7,  image->base,
							8,  0,
							9,  image->entry,
							11, uid,
							12, euid,
							13, gid,
							14, egid,
							16, caps.hwcap,
							17, 100,
							23, secure,
							25, random_ptr,
							26, caps.hwcap2,
							15, platform,
							31, execfn_ptr,
							33, image->vdso,
							0,  0};
	static_assert(sizeof(aux) == 40 * 8);
	for (size_t i = 0; i < 40; ++i)
		c64_store_le64(vec + 8 * (argc + envc + 3 + i), aux[i]);
	pos = (pos - words * 8) & ~(size_t)15;
	memcpy(stack + pos, vec, words * 8);
	unsigned stack_perm = C64_PERM_READ | C64_PERM_WRITE | (image->stack_exec ? C64_PERM_EXEC : 0u);
	uint64_t args_page = (args_bottom + pos) & ~UINT64_C(4095);
	uint64_t stack_bottom = C64_STACK_TOP - (image->sparse_stack ? C64_STACK_INITIAL : C64_STACK_SIZE);
	if (args_page < stack_bottom)
		stack_bottom = args_page;
	bool direct_ok = !vm->direct.mapping && !vm->threaded;
	if (direct_ok) {
		uint64_t s_lo = stack_bottom / C64_PAGE_SIZE;
		uint64_t s_hi = C64_STACK_TOP / C64_PAGE_SIZE;
		uint64_t v_pg = image->vdso ? image->vdso / C64_PAGE_SIZE : UINT64_MAX;
		for (size_t i = vm->count; i-- > 0;) {
			uint64_t n = vm->pages[i]->number;
			if ((n >= s_lo && n < s_hi) || n == v_pg) {
				direct_ok = false;
				break;
			}
			if (n < s_lo && n < v_pg)
				break;
		}
	}
	c64_vm *target_vm = vm;
	if (!direct_ok) {
		st = c64_vm_create(48, &staged);
		target_vm = staged;
	} else {
		st = C64_OK;
	}
	if (st == C64_OK) {
		if (args_page > stack_bottom)
			st = c64_vm_map_zero_slim(target_vm,
										(c64_guest_range){{stack_bottom}, {args_page - stack_bottom}},
										stack_perm);
		if (st == C64_OK)
			st = c64_vm_map(target_vm, (c64_guest_range){{args_page}, {C64_STACK_TOP - args_page}},
							stack_perm);
		if (st == C64_OK) {
			/* Mark the initial stack as a private anonymous mapping so musl's
				pthread_getattr_np() mremap() stack-extent probe succeeds. */
			uint64_t s_lo = stack_bottom / C64_PAGE_SIZE;
			uint64_t s_hi = C64_STACK_TOP / C64_PAGE_SIZE;
			for (size_t i = target_vm->count; i-- > 0;) {
				uint64_t n = target_vm->pages[i]->number;
				if (n < s_lo)
					break;
				if (n < s_hi)
					target_vm->pages[i]->anon_id = 1;
			}
		}
	}
	if (st == C64_OK)
		st = c64_vm_write(target_vm, args_bottom + pos, stack + pos, args_cap - pos, nullptr);
	if (st == C64_OK && image->vdso) {
		uint8_t vdso_page[C64_PAGE_SIZE];
		build_vdso_page(vdso_page);
		st = c64_vm_map(target_vm, (c64_guest_range){{image->vdso}, {C64_PAGE_SIZE}},
						C64_PERM_READ | C64_PERM_WRITE);
		if (st == C64_OK)
			st = c64_vm_write(target_vm, image->vdso, vdso_page, sizeof(vdso_page), nullptr);
		if (st == C64_OK) {
			st = c64_vm_protect(target_vm, (c64_guest_range){{image->vdso}, {C64_PAGE_SIZE}},
								C64_PERM_READ | C64_PERM_EXEC);
			c64_page *vp = st == C64_OK ? c64_translate_page(target_vm, image->vdso / C64_PAGE_SIZE)
										: nullptr;
			if (vp)
				vp->static_code = true;
		}
	}
	if (st == C64_OK && staged)
		st = c64_vm_install(vm, staged, false);
	if (st == C64_OK) {
		*sp = args_bottom + pos;
		*random_address = random_ptr;
	}
done:
	c64_vm_destroy(staged);
	free(vec);
	free(stack);
	return st;
}
