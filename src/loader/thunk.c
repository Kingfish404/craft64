#define _GNU_SOURCE
#include "craft64/thunk.h"
#include "executor/executor.h"
#include "jit/rv64/rv64.h"
#include "loader/host_thunk.h"
#include "vm/vm.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

static_assert(sizeof(wchar_t) == 4);

static bool matches(const c64_thunk *entry, const char *soname, const char *symbol, const char *version) {
    return !strcmp(entry->soname, soname) && !strcmp(entry->symbol, symbol) &&
           (entry->version == version || (entry->version && version && !strcmp(entry->version, version)));
}

c64_status c64_thunk_validate(const c64_thunk_table *table) {
    if (!table || (table->count && !table->entries))
        return C64_ERR_ARGUMENT;
    for (size_t i = 0; i < table->count; ++i) {
        const c64_thunk *entry = &table->entries[i];
        if (!entry->soname || !*entry->soname || !entry->symbol || !*entry->symbol || !entry->invoke ||
            (entry->version && !*entry->version))
            return C64_ERR_ARGUMENT;
        for (size_t j = 0; j < i; ++j)
            if (matches(&table->entries[j], entry->soname, entry->symbol, entry->version))
                return C64_ERR_ARGUMENT;
    }
    return C64_OK;
}

c64_status c64_thunk_resolve(const c64_thunk_table *table, const char *soname, const char *symbol,
                             const char *version, uint64_t *selector) {
    if (!selector)
        return C64_ERR_ARGUMENT;
    *selector = 0;
    if (!table || (table->count && !table->entries) || !soname || !symbol)
        return C64_ERR_ARGUMENT;
    for (size_t i = 0; i < table->count; ++i)
        if (matches(&table->entries[i], soname, symbol, version)) {
            *selector = i + 1;
            return C64_OK;
        }
    return C64_ERR_NOT_FOUND;
}

c64_status c64_thunk_read(c64_vm *vm, uint64_t address, void *out, size_t size) {
    return vm ? c64_exec_read(vm, address, out, size, nullptr) : C64_ERR_ARGUMENT;
}

c64_status c64_thunk_write(c64_vm *vm, uint64_t address, const void *data, size_t size) {
    return vm ? c64_exec_write(vm, address, data, size, nullptr) : C64_ERR_ARGUMENT;
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static bool pread_full(int fd, void *buf, size_t len, uint64_t off) {
    uint8_t *dst = buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, dst + done, len - done, (off_t)(off + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        done += (size_t)n;
    }
    return true;
}

typedef struct {
    const char *name;
    uint16_t kind;
} sym_kind_map;

static const sym_kind_map libc_syms[] = {
    {"memcpy", C64_LIBC_MEMCPY},
    {"memmove", C64_LIBC_MEMMOVE},
    {"memset", C64_LIBC_MEMSET},
    {"memcmp", C64_LIBC_MEMCMP},
    {"bcmp", C64_LIBC_BCMP},
    {"strlen", C64_LIBC_STRLEN},
    {"strnlen", C64_LIBC_STRNLEN},
    {"strcmp", C64_LIBC_STRCMP},
    {"strncmp", C64_LIBC_STRNCMP},
    {"strchr", C64_LIBC_STRCHR},
    {"strchrnul", C64_LIBC_STRCHRNUL},
    {"strrchr", C64_LIBC_STRRCHR},
    {"memchr", C64_LIBC_MEMCHR},
    {"memrchr", C64_LIBC_MEMRCHR},
    {"rawmemchr", C64_LIBC_RAWMEMCHR},
    {"strcpy", C64_LIBC_STRCPY},
    {"stpcpy", C64_LIBC_STPCPY},
    {"strncpy", C64_LIBC_STRNCPY},
    {"strcat", C64_LIBC_STRCAT},
    {"strncat", C64_LIBC_STRNCAT},
    {"strstr", C64_LIBC_STRSTR},
    {"memmem", C64_LIBC_MEMMEM},
    {"strspn", C64_LIBC_STRSPN},
    {"strcspn", C64_LIBC_STRCSPN},
    {"strpbrk", C64_LIBC_STRPBRK},
    {"__memcpy_chk", C64_LIBC_MEMCPY_CHK},
    {"__memmove_chk", C64_LIBC_MEMMOVE_CHK},
    {"__memset_chk", C64_LIBC_MEMSET_CHK},
    {"__strcpy_chk", C64_LIBC_STRCPY_CHK},
    {"__stpcpy_chk", C64_LIBC_STPCPY_CHK},
    {"__strncpy_chk", C64_LIBC_STRNCPY_CHK},
    {"__strcat_chk", C64_LIBC_STRCAT_CHK},
    {"__strncat_chk", C64_LIBC_STRNCAT_CHK},
    {"bzero", C64_LIBC_BZERO},
    {"explicit_bzero", C64_LIBC_BZERO},
    {"wmemcpy", C64_LIBC_WMEMCPY},
    {"wmemmove", C64_LIBC_WMEMMOVE},
    {"wmemset", C64_LIBC_WMEMSET},
    {"wmemcmp", C64_LIBC_WMEMCMP},
    {"wcslen", C64_LIBC_WCSLEN},
    {"strcasecmp", C64_LIBC_STRCASECMP},
    {"strncasecmp", C64_LIBC_STRNCASECMP},
    {"clock_gettime", C64_LIBC_CLOCK_GETTIME},
    {"__clock_gettime", C64_LIBC_CLOCK_GETTIME},
    {"gettimeofday", C64_LIBC_GETTIMEOFDAY},
    {"clock_getres", C64_LIBC_CLOCK_GETRES},
};

static const sym_kind_map libm_syms[] = {
    {"sin", C64_LIBM_SIN},             {"cos", C64_LIBM_COS},
    {"tan", C64_LIBM_TAN},             {"asin", C64_LIBM_ASIN},
    {"acos", C64_LIBM_ACOS},           {"atan", C64_LIBM_ATAN},
    {"sinh", C64_LIBM_SINH},           {"cosh", C64_LIBM_COSH},
    {"tanh", C64_LIBM_TANH},           {"asinh", C64_LIBM_ASINH},
    {"acosh", C64_LIBM_ACOSH},         {"atanh", C64_LIBM_ATANH},
    {"exp", C64_LIBM_EXP},             {"exp2", C64_LIBM_EXP2},
    {"expm1", C64_LIBM_EXPM1},         {"log", C64_LIBM_LOG},
    {"log2", C64_LIBM_LOG2},           {"log10", C64_LIBM_LOG10},
    {"log1p", C64_LIBM_LOG1P},         {"cbrt", C64_LIBM_CBRT},
    {"erf", C64_LIBM_ERF},             {"erfc", C64_LIBM_ERFC},
    {"tgamma", C64_LIBM_TGAMMA},       {"floor", C64_LIBM_FLOOR},
    {"ceil", C64_LIBM_CEIL},           {"trunc", C64_LIBM_TRUNC},
    {"round", C64_LIBM_ROUND},         {"rint", C64_LIBM_RINT},
    {"nearbyint", C64_LIBM_NEARBYINT}, {"atan2", C64_LIBM_ATAN2},
    {"pow", C64_LIBM_POW},             {"hypot", C64_LIBM_HYPOT},
    {"fmod", C64_LIBM_FMOD},           {"remainder", C64_LIBM_REMAINDER},
    {"copysign", C64_LIBM_COPYSIGN},   {"fma", C64_LIBM_FMA},
    {"ldexp", C64_LIBM_LDEXP},         {"scalbn", C64_LIBM_SCALBN},
    {"sinf", C64_LIBM_SINF},           {"cosf", C64_LIBM_COSF},
    {"tanf", C64_LIBM_TANF},           {"asinf", C64_LIBM_ASINF},
    {"acosf", C64_LIBM_ACOSF},         {"atanf", C64_LIBM_ATANF},
    {"sinhf", C64_LIBM_SINHF},         {"coshf", C64_LIBM_COSHF},
    {"tanhf", C64_LIBM_TANHF},         {"asinhf", C64_LIBM_ASINHF},
    {"acoshf", C64_LIBM_ACOSHF},       {"atanhf", C64_LIBM_ATANHF},
    {"expf", C64_LIBM_EXPF},           {"exp2f", C64_LIBM_EXP2F},
    {"expm1f", C64_LIBM_EXPM1F},       {"logf", C64_LIBM_LOGF},
    {"log2f", C64_LIBM_LOG2F},         {"log10f", C64_LIBM_LOG10F},
    {"log1pf", C64_LIBM_LOG1PF},       {"cbrtf", C64_LIBM_CBRTF},
    {"erff", C64_LIBM_ERFF},           {"erfcf", C64_LIBM_ERFCF},
    {"tgammaf", C64_LIBM_TGAMMAF},     {"floorf", C64_LIBM_FLOORF},
    {"ceilf", C64_LIBM_CEILF},         {"truncf", C64_LIBM_TRUNCF},
    {"roundf", C64_LIBM_ROUNDF},       {"rintf", C64_LIBM_RINTF},
    {"nearbyintf", C64_LIBM_NEARBYINTF}, {"atan2f", C64_LIBM_ATAN2F},
    {"powf", C64_LIBM_POWF},           {"hypotf", C64_LIBM_HYPOTF},
    {"fmodf", C64_LIBM_FMODF},         {"remainderf", C64_LIBM_REMAINDERF},
    {"copysignf", C64_LIBM_COPYSIGNF}, {"fmaf", C64_LIBM_FMAF},
    {"ldexpf", C64_LIBM_LDEXPF},       {"scalbnf", C64_LIBM_SCALBNF},
    {"sincos", C64_LIBC_SINCOS},       {"sincosf", C64_LIBC_SINCOSF},
};

typedef struct {
    const sym_kind_map *slots[256];
    uint64_t first_char_mask[4];
} sym_hash_table;

static uint32_t sym_name_hash(const char *s) {
    uint32_t h = UINT32_C(2166136261);
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= *p;
        h *= UINT32_C(16777619);
    }
    return h;
}

static void sym_hash_build(sym_hash_table *ht, const sym_kind_map *tbl, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)tbl[i].name[0];
        ht->first_char_mask[c >> 6] |= UINT64_C(1) << (c & 63u);
        uint32_t idx = sym_name_hash(tbl[i].name) & 255u;
        while (ht->slots[idx])
            idx = (idx + 1u) & 255u;
        ht->slots[idx] = &tbl[i];
    }
}

static pthread_once_t sym_hash_once = PTHREAD_ONCE_INIT;
static sym_hash_table libc_sym_ht, libm_sym_ht;

static void init_sym_hashes(void) {
    sym_hash_build(&libc_sym_ht, libc_syms, sizeof(libc_syms) / sizeof(*libc_syms));
    sym_hash_build(&libm_sym_ht, libm_syms, sizeof(libm_syms) / sizeof(*libm_syms));
}

static uint16_t lookup_sym_hash(const sym_hash_table *ht, const char *name) {
    unsigned char c = (unsigned char)name[0];
    if (!(ht->first_char_mask[c >> 6] & (UINT64_C(1) << (c & 63u))))
        return C64_LIBC_NONE;
    uint32_t idx = sym_name_hash(name) & 255u;
    while (ht->slots[idx]) {
        if (!strcmp(ht->slots[idx]->name, name))
            return ht->slots[idx]->kind;
        idx = (idx + 1u) & 255u;
    }
    return C64_LIBC_NONE;
}

static pthread_mutex_t thunk_lock = PTHREAD_MUTEX_INITIALIZER;

static inline void thunk_bloom_add(c64_vm *vm, uint64_t pc, bool is_ifunc) {
    uint64_t h1 = (pc >> 2) ^ (pc >> 14) ^ (pc >> 26);
    uint64_t h2 = (pc >> 5) ^ (pc >> 17) ^ (pc >> 29);
    unsigned t1 = (unsigned)(h1 & 511u), t2 = (unsigned)(h2 & 511u);
    __atomic_fetch_or(&vm->thunk_bloom[t1 >> 6], UINT64_C(1) << (t1 & 63u), __ATOMIC_RELEASE);
    __atomic_fetch_or(&vm->thunk_bloom[t2 >> 6], UINT64_C(1) << (t2 & 63u), __ATOMIC_RELEASE);
    if (is_ifunc) {
        unsigned i1 = (unsigned)(h1 & 255u), i2 = (unsigned)(h2 & 255u);
        __atomic_fetch_or(&vm->ifunc_bloom[i1 >> 6], UINT64_C(1) << (i1 & 63u), __ATOMIC_RELEASE);
        __atomic_fetch_or(&vm->ifunc_bloom[i2 >> 6], UINT64_C(1) << (i2 & 63u), __ATOMIC_RELEASE);
    }
}

static inline bool thunk_bloom_maybe(const c64_vm *vm, uint64_t pc) {
    uint64_t h1 = (pc >> 2) ^ (pc >> 14) ^ (pc >> 26);
    uint64_t h2 = (pc >> 5) ^ (pc >> 17) ^ (pc >> 29);
    unsigned t1 = (unsigned)(h1 & 511u), t2 = (unsigned)(h2 & 511u);
    return ((__atomic_load_n(&vm->thunk_bloom[t1 >> 6], __ATOMIC_RELAXED) >> (t1 & 63u)) & 1u) &&
           ((__atomic_load_n(&vm->thunk_bloom[t2 >> 6], __ATOMIC_RELAXED) >> (t2 & 63u)) & 1u);
}

static unsigned slot_lower_bound(const c64_libc_slot *slots, unsigned count, uint64_t pc) {
    unsigned lo = 0, hi = count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (slots[mid].pc < pc)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static void register_slot(c64_vm *vm, uint64_t pc, uint16_t kind, bool is_ifunc) {
    unsigned count = vm->libc_thunk_count;
    unsigned pos = slot_lower_bound(vm->libc_thunks, count, pc);
    if (pos < count && vm->libc_thunks[pos].pc == pc) {
        if (!vm->libc_thunks[pos].is_ifunc || !is_ifunc) {
            bool was_ifunc = vm->libc_thunks[pos].is_ifunc;
            vm->libc_thunks[pos].kind = kind;
            vm->libc_thunks[pos].is_ifunc = is_ifunc;
            if (was_ifunc != is_ifunc) {
                if (is_ifunc) {
                    thunk_bloom_add(vm, pc, true);
                    __atomic_fetch_add(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
                } else
                    __atomic_fetch_sub(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
            }
        }
        return;
    }
    if (count == vm->libc_thunk_cap) {
        unsigned next_cap = vm->libc_thunk_cap ? vm->libc_thunk_cap * 2 : 128;
        c64_libc_slot *grown = realloc(vm->libc_thunks, (size_t)next_cap * sizeof(*grown));
        if (!grown)
            return;
        vm->libc_thunks = grown;
        vm->libc_thunk_cap = next_cap;
    }
    if (pos < count)
        memmove(vm->libc_thunks + pos + 1, vm->libc_thunks + pos,
                (size_t)(count - pos) * sizeof(*vm->libc_thunks));
    vm->libc_thunks[pos] = (c64_libc_slot){.pc = pc, .kind = kind, .is_ifunc = is_ifunc};
    thunk_bloom_add(vm, pc, is_ifunc);
    if (is_ifunc)
        __atomic_fetch_add(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&vm->libc_thunk_count, count + 1, __ATOMIC_RELEASE);
}

void c64_vm_register_thunk_pc(c64_vm *vm, uint64_t pc, uint16_t kind, bool is_ifunc) {
    if (!vm || !pc || !kind)
        return;
    pthread_mutex_lock(&thunk_lock);
    register_slot(vm, pc, kind, is_ifunc);
    pthread_mutex_unlock(&thunk_lock);
}

typedef struct {
    bool valid;
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime;
    uint64_t map_off;
    uint64_t bias_sub; /* load_bias = map_addr - bias_sub */
    unsigned count;
    struct {
        uint64_t st_value;
        uint16_t kind;
        bool is_ifunc;
    } syms[256];
} libc_elf_cache_entry;

static libc_elf_cache_entry libc_elf_cache[4];
static unsigned libc_elf_cache_next;

void c64_vm_register_libc_elf(c64_vm *vm, int fd, uint64_t map_addr, uint64_t map_off,
                              uint64_t map_size) {
    if (!vm || fd < 0 || !map_size)
        return;
    struct stat st;
    bool have_stat = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    if (have_stat) {
        pthread_mutex_lock(&thunk_lock);
        for (unsigned ci = 0; ci < 4; ++ci) {
            const libc_elf_cache_entry *ce = &libc_elf_cache[ci];
            if (ce->valid && ce->dev == st.st_dev && ce->ino == st.st_ino &&
                ce->size == st.st_size && ce->mtime.tv_sec == st.st_mtim.tv_sec &&
                ce->mtime.tv_nsec == st.st_mtim.tv_nsec && ce->map_off == map_off) {
                uint64_t load_bias = map_addr - ce->bias_sub;
                for (unsigned si = 0; si < ce->count; ++si) {
                    uint64_t pc = load_bias + ce->syms[si].st_value;
                    if (pc >= map_addr && pc < map_addr + map_size)
                        register_slot(vm, pc, ce->syms[si].kind, ce->syms[si].is_ifunc);
                }
                pthread_mutex_unlock(&thunk_lock);
                return;
            }
        }
        pthread_mutex_unlock(&thunk_lock);
    }
    uint8_t eh[64];
    if (!pread_full(fd, eh, sizeof(eh), 0))
        return;
    if (eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' || eh[4] != 2 || eh[5] != 1)
        return;
    if (rd16(eh + 16) != 3 || rd16(eh + 18) != 183) /* ET_DYN, EM_AARCH64 */
        return;
    uint64_t phoff = rd64(eh + 32), shoff = rd64(eh + 40);
    unsigned phent = rd16(eh + 54), phnum = rd16(eh + 56);
    unsigned shent = rd16(eh + 58), shnum = rd16(eh + 60);
    if (!phoff || !shoff || phent < 56 || phnum == 0 || phnum > 64 || shent < 64 || shnum == 0 ||
        shnum > 256)
        return;
    uint8_t phbuf[64 * 64];
    if ((size_t)phent * phnum > sizeof(phbuf) || !pread_full(fd, phbuf, (size_t)phent * phnum, phoff))
        return;
    bool found_load = false;
    uint64_t load_bias = 0, dyn_off = 0, dyn_sz = 0;
    for (unsigned i = 0; i < phnum; ++i) {
        const uint8_t *ph = phbuf + (size_t)i * phent;
        uint32_t ptype = rd32(ph), pflags = rd32(ph + 4);
        uint64_t poff = rd64(ph + 8), pvaddr = rd64(ph + 16), pfilesz = rd64(ph + 32);
        if (ptype == 1 && (pflags & 1u) && map_off >= poff && map_off < poff + pfilesz) {
            load_bias = map_addr - (pvaddr + (map_off - poff));
            found_load = true;
        } else if (ptype == 2) {
            dyn_off = poff;
            dyn_sz = pfilesz;
        }
    }
    if (!found_load || !dyn_off || !dyn_sz || dyn_sz > 65536)
        return;
    size_t sht_bytes = (size_t)shent * shnum;
    uint8_t *shbuf = malloc(sht_bytes);
    if (!shbuf)
        return;
    if (!pread_full(fd, shbuf, sht_bytes, shoff)) {
        free(shbuf);
        return;
    }
    uint64_t sym_off = 0, sym_sz = 0, sym_ent = 0, str_off = 0, str_sz = 0;
    for (unsigned i = 0; i < shnum; ++i) {
        const uint8_t *sh = shbuf + (size_t)i * shent;
        if (rd32(sh + 4) == 11) { /* SHT_DYNSYM */
            uint32_t link = rd32(sh + 40);
            sym_off = rd64(sh + 24);
            sym_sz = rd64(sh + 32);
            sym_ent = rd64(sh + 56);
            if (link < shnum) {
                const uint8_t *lsh = shbuf + (size_t)link * shent;
                if (rd32(lsh + 4) == 3) { /* SHT_STRTAB */
                    str_off = rd64(lsh + 24);
                    str_sz = rd64(lsh + 32);
                }
            }
            break;
        }
    }
    free(shbuf);
    if (!sym_off || !sym_sz || sym_ent < 24 || sym_sz > 4u * 1024u * 1024u || !str_off || !str_sz ||
        str_sz > 8u * 1024u * 1024u)
        return;
    uint8_t *dynbuf = malloc((size_t)dyn_sz);
    if (!dynbuf)
        return;
    char soname[64] = {0};
    bool is_libc = false, is_libm = false;
    if (pread_full(fd, dynbuf, (size_t)dyn_sz, dyn_off)) {
        for (uint64_t off = 0; off + 16 <= dyn_sz; off += 16) {
            uint64_t tag = rd64(dynbuf + off), val = rd64(dynbuf + off + 8);
            if (!tag)
                break;
            if (tag == 14 && val < str_sz) { /* DT_SONAME */
                size_t want = str_sz - val < sizeof(soname) - 1 ? (size_t)(str_sz - val)
                                                                : sizeof(soname) - 1;
                if (pread_full(fd, soname, want, str_off + val)) {
                    is_libc = !strncmp(soname, "libc.so", 7) || !strncmp(soname, "libc-", 5);
                    is_libm = !strncmp(soname, "libm.so", 7) || !strncmp(soname, "libm-", 5);
                }
                break;
            }
        }
    }
    free(dynbuf);
    if (!is_libc && !is_libm && !c64_host_thunk_matches_soname(soname))
        return;
    uint8_t *symbuf = malloc((size_t)sym_sz);
    char *strbuf = malloc((size_t)str_sz + 1);
    if (!symbuf || !strbuf) {
        free(symbuf);
        free(strbuf);
        return;
    }
    if (pread_full(fd, symbuf, (size_t)sym_sz, sym_off) &&
        pread_full(fd, strbuf, (size_t)str_sz, str_off)) {
        strbuf[str_sz] = '\0';
        if (is_libc || is_libm) {
            pthread_once(&sym_hash_once, init_sym_hashes);
            const sym_hash_table *ht = is_libc ? &libc_sym_ht : &libm_sym_ht;
            libc_elf_cache_entry cached = {
                .valid = have_stat,
                .dev = have_stat ? st.st_dev : 0,
                .ino = have_stat ? st.st_ino : 0,
                .size = have_stat ? st.st_size : 0,
                .mtime = have_stat ? st.st_mtim : (struct timespec){0},
                .map_off = map_off,
                .bias_sub = map_addr - load_bias,
            };
            bool cache_ok = have_stat;
            pthread_mutex_lock(&thunk_lock);
            for (uint64_t off = 0; off + sym_ent <= sym_sz; off += sym_ent) {
                const uint8_t *s = symbuf + off;
                uint32_t st_name = rd32(s);
                uint8_t st_info = s[4];
                uint16_t st_shndx = rd16(s + 6);
                uint64_t st_value = rd64(s + 8);
                unsigned type = st_info & 15u;
                if (!st_shndx || !st_value || st_name >= str_sz || (type != 2u && type != 10u))
                    continue;
                uint16_t kind = lookup_sym_hash(ht, strbuf + st_name);
                if (!kind)
                    continue;
                uint64_t pc = load_bias + st_value;
                if (pc >= map_addr && pc < map_addr + map_size) {
                    register_slot(vm, pc, kind, type == 10u);
                    if (cache_ok) {
                        if (cached.count < 256u) {
                            cached.syms[cached.count].st_value = st_value;
                            cached.syms[cached.count].kind = kind;
                            cached.syms[cached.count].is_ifunc = type == 10u;
                            ++cached.count;
                        } else {
                            cache_ok = false;
                        }
                    }
                }
            }
            if (cache_ok) {
                libc_elf_cache[libc_elf_cache_next & 3u] = cached;
                ++libc_elf_cache_next;
            }
            pthread_mutex_unlock(&thunk_lock);
        } else {
            (void)c64_host_thunk_register_elf(vm, soname, load_bias, map_addr, map_size, symbuf,
                                              sym_sz, sym_ent, strbuf, str_sz);
        }
    }
    free(symbuf);
    free(strbuf);
}

void c64_vm_unregister_libc_range(c64_vm *vm, uint64_t start, uint64_t size) {
    if (!vm || !size || !__atomic_load_n(&vm->libc_thunk_count, __ATOMIC_ACQUIRE))
        return;
    pthread_mutex_lock(&thunk_lock);
    uint64_t end = start + size;
    unsigned dst = 0, ifuncs = 0;
    for (unsigned i = 0; i < vm->libc_thunk_count; ++i) {
        uint64_t pc = vm->libc_thunks[i].pc;
        if (pc >= start && pc < end)
            continue;
        if (vm->libc_thunks[i].is_ifunc)
            ++ifuncs;
        vm->libc_thunks[dst++] = vm->libc_thunks[i];
    }
    __atomic_store_n(&vm->pending_ifuncs, ifuncs, __ATOMIC_RELEASE);
    __atomic_store_n(&vm->libc_thunk_count, dst, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&thunk_lock);
}

uint16_t c64_vm_lookup_libc_thunk(const c64_vm *vm, uint64_t pc, bool *is_ifunc) {
    if (is_ifunc)
        *is_ifunc = false;
    if (!vm || !__atomic_load_n(&vm->libc_thunk_count, __ATOMIC_ACQUIRE) ||
        !thunk_bloom_maybe(vm, pc))
        return C64_LIBC_NONE;
    pthread_mutex_lock(&thunk_lock);
    uint16_t result = C64_LIBC_NONE;
    unsigned pos = slot_lower_bound(vm->libc_thunks, vm->libc_thunk_count, pc);
    if (pos < vm->libc_thunk_count && vm->libc_thunks[pos].pc == pc) {
        if (is_ifunc)
            *is_ifunc = vm->libc_thunks[pos].is_ifunc;
        result = vm->libc_thunks[pos].kind;
    }
    pthread_mutex_unlock(&thunk_lock);
    return result;
}

void c64_vm_resolve_libc_ifunc(c64_vm *vm, uint64_t resolver_pc, uint64_t impl_pc) {
    if (!vm)
        return;
    pthread_mutex_lock(&thunk_lock);
    uint16_t kind = C64_LIBC_NONE;
    unsigned pos = slot_lower_bound(vm->libc_thunks, vm->libc_thunk_count, resolver_pc);
    if (pos < vm->libc_thunk_count && vm->libc_thunks[pos].pc == resolver_pc &&
        vm->libc_thunks[pos].is_ifunc) {
        kind = vm->libc_thunks[pos].kind;
        vm->libc_thunks[pos].is_ifunc = false;
        vm->libc_thunks[pos].kind = C64_LIBC_NONE;
        __atomic_fetch_sub(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
    }
    if (kind && impl_pc && impl_pc != resolver_pc) {
        register_slot(vm, impl_pc, kind, false);
        c64_vm_bump_code_epoch(vm, impl_pc / C64_PAGE_SIZE, impl_pc / C64_PAGE_SIZE);
    }
    pthread_mutex_unlock(&thunk_lock);
}

static bool pages_readable(const uint8_t *perm, uint64_t addr, uint64_t n) {
    if (!n)
        return true;
    if (addr >= C64_APERTURE || n > C64_APERTURE - addr)
        return false;
    uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
    for (uint64_t p = first; p <= last; ++p)
        if (!(perm[p] & C64_PERM_READ))
            return false;
    return true;
}

static bool pages_writable(const uint8_t *perm, uint64_t addr, uint64_t n) {
    if (!n)
        return true;
    if (addr >= C64_APERTURE || n > C64_APERTURE - addr)
        return false;
    uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
    for (uint64_t p = first; p <= last; ++p)
        if ((perm[p] & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) !=
            (C64_PERM_READ | C64_PERM_WRITE))
            return false;
    return true;
}

typedef struct {
    uint8_t *host;
    size_t first_idx;
} thunk_range;

static bool validate_range(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
                           uint64_t n, bool write, thunk_range *out) {
    out->host = nullptr;
    out->first_idx = 0;
    if (!n)
        return true;
    if (n - 1 > UINT64_MAX - addr)
        return false;
    if (addr < C64_APERTURE && n <= C64_APERTURE - addr) {
        if (write ? !pages_writable(perm, addr, n) : !pages_readable(perm, addr, n))
            return false;
        out->host = (uint8_t *)(bias + addr);
        return true;
    }
    uint64_t first_num = addr >> 12, last_num = (addr + n - 1) >> 12;
    uint64_t count64 = last_num - first_num + 1;
    if (count64 > vm->count)
        return false;
    size_t count = (size_t)count64;
    size_t idx = c64_page_position(vm, first_num);
    if (idx + count > vm->count)
        return false;
    uint8_t *base = nullptr;
    bool contiguous = true;
    for (size_t i = 0; i < count; ++i) {
        c64_page *p = vm->pages[idx + i];
        if (p->number != first_num + i)
            return false;
        if (write) {
            if ((p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE ||
                c64_page_aliased(p))
                return false;
        } else if (!(p->permissions & C64_PERM_READ)) {
            return false;
        }
        uint8_t *data = c64_page_data(vm, p);
        if (!i)
            base = data;
        else if (contiguous && data != base + i * C64_PAGE_SIZE)
            contiguous = false;
    }
    out->first_idx = idx;
    if (contiguous)
        out->host = base + (addr & (C64_PAGE_SIZE - 1));
    return true;
}

static inline const uint8_t *readable_page_ptr(c64_vm *vm, const uint8_t *perm, uintptr_t bias,
                                               uint64_t addr) {
    if (addr < C64_APERTURE)
        return (perm[addr >> 12] & C64_PERM_READ) ? (const uint8_t *)(bias + addr) : nullptr;
    c64_page *p = c64_translate_page(vm, addr >> 12);
    if (!p || !(p->permissions & C64_PERM_READ))
        return nullptr;
    return c64_page_data(vm, p) + (addr & (C64_PAGE_SIZE - 1));
}

static bool guest_cstr_len(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
                           uint64_t *len_out) {
    uint64_t cur = addr;
    for (;;) {
        const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
        if (!p)
            return false;
        size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
        const uint8_t *z = memchr(p, 0, chunk);
        if (z) {
            *len_out = (cur - addr) + (uint64_t)(size_t)(z - p);
            return true;
        }
        if ((uint64_t)chunk > UINT64_MAX - cur)
            return false;
        cur += chunk;
    }
}

static inline double read_dreg(const c64_guest_context *c, unsigned reg) {
    double v;
    memcpy(&v, &c->v[reg], sizeof(v));
    return v;
}

static inline void write_dreg(c64_guest_context *c, unsigned reg, double v) {
    uint64_t bits[2] = {0, 0};
    memcpy(&bits[0], &v, sizeof(v));
    memcpy(&c->v[reg], bits, sizeof(bits));
}

static inline float read_sreg(const c64_guest_context *c, unsigned reg) {
    float v;
    memcpy(&v, &c->v[reg], sizeof(v));
    return v;
}

static inline void write_sreg(c64_guest_context *c, unsigned reg, float v) {
    uint64_t bits[2] = {0, 0};
    memcpy(&bits[0], &v, sizeof(v));
    memcpy(&c->v[reg], bits, sizeof(bits));
}

static uint64_t dispatch_libm(c64_guest_context *c, uint64_t x0, c64_libc_kind kind) {
    if (kind <= C64_LIBM_SCALBN) {
        double a = read_dreg(c, 0), b = 0.0, d = 0.0, r = 0.0;
        if (!isfinite(a))
            return 0;
        if (kind >= C64_LIBM_ATAN2 && kind <= C64_LIBM_FMA) {
            b = read_dreg(c, 1);
            if (!isfinite(b))
                return 0;
        }
        if (kind == C64_LIBM_FMA) {
            d = read_dreg(c, 2);
            if (!isfinite(d))
                return 0;
        }
        switch (kind) {
        case C64_LIBM_SIN: r = sin(a); break;
        case C64_LIBM_COS: r = cos(a); break;
        case C64_LIBM_TAN: r = tan(a); break;
        case C64_LIBM_ASIN: r = asin(a); break;
        case C64_LIBM_ACOS: r = acos(a); break;
        case C64_LIBM_ATAN: r = atan(a); break;
        case C64_LIBM_SINH: r = sinh(a); break;
        case C64_LIBM_COSH: r = cosh(a); break;
        case C64_LIBM_TANH: r = tanh(a); break;
        case C64_LIBM_ASINH: r = asinh(a); break;
        case C64_LIBM_ACOSH: r = acosh(a); break;
        case C64_LIBM_ATANH: r = atanh(a); break;
        case C64_LIBM_EXP: r = exp(a); break;
        case C64_LIBM_EXP2: r = exp2(a); break;
        case C64_LIBM_EXPM1: r = expm1(a); break;
        case C64_LIBM_LOG: r = log(a); break;
        case C64_LIBM_LOG2: r = log2(a); break;
        case C64_LIBM_LOG10: r = log10(a); break;
        case C64_LIBM_LOG1P: r = log1p(a); break;
        case C64_LIBM_CBRT: r = cbrt(a); break;
        case C64_LIBM_ERF: r = erf(a); break;
        case C64_LIBM_ERFC: r = erfc(a); break;
        case C64_LIBM_TGAMMA: r = tgamma(a); break;
        case C64_LIBM_FLOOR: r = floor(a); break;
        case C64_LIBM_CEIL: r = ceil(a); break;
        case C64_LIBM_TRUNC: r = trunc(a); break;
        case C64_LIBM_ROUND: r = round(a); break;
        case C64_LIBM_RINT: r = rint(a); break;
        case C64_LIBM_NEARBYINT: r = nearbyint(a); break;
        case C64_LIBM_ATAN2: r = atan2(a, b); break;
        case C64_LIBM_POW: r = pow(a, b); break;
        case C64_LIBM_HYPOT: r = hypot(a, b); break;
        case C64_LIBM_FMOD: r = fmod(a, b); break;
        case C64_LIBM_REMAINDER: r = remainder(a, b); break;
        case C64_LIBM_COPYSIGN: r = copysign(a, b); break;
        case C64_LIBM_FMA: r = fma(a, b, d); break;
        case C64_LIBM_LDEXP: r = ldexp(a, (int)(int32_t)x0); break;
        case C64_LIBM_SCALBN: r = scalbn(a, (int)(int32_t)x0); break;
        default: return 0;
        }
        if (!isfinite(r))
            return 0;
        write_dreg(c, 0, r);
        return 1;
    }
    float a = read_sreg(c, 0), b = 0.0f, d = 0.0f, r = 0.0f;
    if (!isfinite(a))
        return 0;
    if (kind >= C64_LIBM_ATAN2F && kind <= C64_LIBM_FMAF) {
        b = read_sreg(c, 1);
        if (!isfinite(b))
            return 0;
    }
    if (kind == C64_LIBM_FMAF) {
        d = read_sreg(c, 2);
        if (!isfinite(d))
            return 0;
    }
    switch (kind) {
    case C64_LIBM_SINF: r = sinf(a); break;
    case C64_LIBM_COSF: r = cosf(a); break;
    case C64_LIBM_TANF: r = tanf(a); break;
    case C64_LIBM_ASINF: r = asinf(a); break;
    case C64_LIBM_ACOSF: r = acosf(a); break;
    case C64_LIBM_ATANF: r = atanf(a); break;
    case C64_LIBM_SINHF: r = sinhf(a); break;
    case C64_LIBM_COSHF: r = coshf(a); break;
    case C64_LIBM_TANHF: r = tanhf(a); break;
    case C64_LIBM_ASINHF: r = asinhf(a); break;
    case C64_LIBM_ACOSHF: r = acoshf(a); break;
    case C64_LIBM_ATANHF: r = atanhf(a); break;
    case C64_LIBM_EXPF: r = expf(a); break;
    case C64_LIBM_EXP2F: r = exp2f(a); break;
    case C64_LIBM_EXPM1F: r = expm1f(a); break;
    case C64_LIBM_LOGF: r = logf(a); break;
    case C64_LIBM_LOG2F: r = log2f(a); break;
    case C64_LIBM_LOG10F: r = log10f(a); break;
    case C64_LIBM_LOG1PF: r = log1pf(a); break;
    case C64_LIBM_CBRTF: r = cbrtf(a); break;
    case C64_LIBM_ERFF: r = erff(a); break;
    case C64_LIBM_ERFCF: r = erfcf(a); break;
    case C64_LIBM_TGAMMAF: r = tgammaf(a); break;
    case C64_LIBM_FLOORF: r = floorf(a); break;
    case C64_LIBM_CEILF: r = ceilf(a); break;
    case C64_LIBM_TRUNCF: r = truncf(a); break;
    case C64_LIBM_ROUNDF: r = roundf(a); break;
    case C64_LIBM_RINTF: r = rintf(a); break;
    case C64_LIBM_NEARBYINTF: r = nearbyintf(a); break;
    case C64_LIBM_ATAN2F: r = atan2f(a, b); break;
    case C64_LIBM_POWF: r = powf(a, b); break;
    case C64_LIBM_HYPOTF: r = hypotf(a, b); break;
    case C64_LIBM_FMODF: r = fmodf(a, b); break;
    case C64_LIBM_REMAINDERF: r = remainderf(a, b); break;
    case C64_LIBM_COPYSIGNF: r = copysignf(a, b); break;
    case C64_LIBM_FMAF: r = fmaf(a, b, d); break;
    case C64_LIBM_LDEXPF: r = ldexpf(a, (int)(int32_t)x0); break;
    case C64_LIBM_SCALBNF: r = scalbnf(a, (int)(int32_t)x0); break;
    default: return 0;
    }
    if (!isfinite(r))
        return 0;
    write_sreg(c, 0, r);
    return 1;
}

const c64_libm_fn *c64_native_libm_table(void) {
    static const c64_libm_fn table[] = {
        [C64_LIBM_SIN - C64_LIBM_FIRST] = (c64_libm_fn)sin,
        [C64_LIBM_COS - C64_LIBM_FIRST] = (c64_libm_fn)cos,
        [C64_LIBM_TAN - C64_LIBM_FIRST] = (c64_libm_fn)tan,
        [C64_LIBM_ASIN - C64_LIBM_FIRST] = (c64_libm_fn)asin,
        [C64_LIBM_ACOS - C64_LIBM_FIRST] = (c64_libm_fn)acos,
        [C64_LIBM_ATAN - C64_LIBM_FIRST] = (c64_libm_fn)atan,
        [C64_LIBM_SINH - C64_LIBM_FIRST] = (c64_libm_fn)sinh,
        [C64_LIBM_COSH - C64_LIBM_FIRST] = (c64_libm_fn)cosh,
        [C64_LIBM_TANH - C64_LIBM_FIRST] = (c64_libm_fn)tanh,
        [C64_LIBM_ASINH - C64_LIBM_FIRST] = (c64_libm_fn)asinh,
        [C64_LIBM_ACOSH - C64_LIBM_FIRST] = (c64_libm_fn)acosh,
        [C64_LIBM_ATANH - C64_LIBM_FIRST] = (c64_libm_fn)atanh,
        [C64_LIBM_EXP - C64_LIBM_FIRST] = (c64_libm_fn)exp,
        [C64_LIBM_EXP2 - C64_LIBM_FIRST] = (c64_libm_fn)exp2,
        [C64_LIBM_EXPM1 - C64_LIBM_FIRST] = (c64_libm_fn)expm1,
        [C64_LIBM_LOG - C64_LIBM_FIRST] = (c64_libm_fn)log,
        [C64_LIBM_LOG2 - C64_LIBM_FIRST] = (c64_libm_fn)log2,
        [C64_LIBM_LOG10 - C64_LIBM_FIRST] = (c64_libm_fn)log10,
        [C64_LIBM_LOG1P - C64_LIBM_FIRST] = (c64_libm_fn)log1p,
        [C64_LIBM_CBRT - C64_LIBM_FIRST] = (c64_libm_fn)cbrt,
        [C64_LIBM_ERF - C64_LIBM_FIRST] = (c64_libm_fn)erf,
        [C64_LIBM_ERFC - C64_LIBM_FIRST] = (c64_libm_fn)erfc,
        [C64_LIBM_TGAMMA - C64_LIBM_FIRST] = (c64_libm_fn)tgamma,
        [C64_LIBM_FLOOR - C64_LIBM_FIRST] = (c64_libm_fn)floor,
        [C64_LIBM_CEIL - C64_LIBM_FIRST] = (c64_libm_fn)ceil,
        [C64_LIBM_TRUNC - C64_LIBM_FIRST] = (c64_libm_fn)trunc,
        [C64_LIBM_ROUND - C64_LIBM_FIRST] = (c64_libm_fn)round,
        [C64_LIBM_RINT - C64_LIBM_FIRST] = (c64_libm_fn)rint,
        [C64_LIBM_NEARBYINT - C64_LIBM_FIRST] = (c64_libm_fn)nearbyint,
        [C64_LIBM_ATAN2 - C64_LIBM_FIRST] = (c64_libm_fn)atan2,
        [C64_LIBM_POW - C64_LIBM_FIRST] = (c64_libm_fn)pow,
        [C64_LIBM_HYPOT - C64_LIBM_FIRST] = (c64_libm_fn)hypot,
        [C64_LIBM_FMOD - C64_LIBM_FIRST] = (c64_libm_fn)fmod,
        [C64_LIBM_REMAINDER - C64_LIBM_FIRST] = (c64_libm_fn)remainder,
        [C64_LIBM_COPYSIGN - C64_LIBM_FIRST] = (c64_libm_fn)copysign,
        [C64_LIBM_FMA - C64_LIBM_FIRST] = (c64_libm_fn)fma,
        [C64_LIBM_LDEXP - C64_LIBM_FIRST] = (c64_libm_fn)ldexp,
        [C64_LIBM_SCALBN - C64_LIBM_FIRST] = (c64_libm_fn)scalbn,
        [C64_LIBM_SINF - C64_LIBM_FIRST] = (c64_libm_fn)sinf,
        [C64_LIBM_COSF - C64_LIBM_FIRST] = (c64_libm_fn)cosf,
        [C64_LIBM_TANF - C64_LIBM_FIRST] = (c64_libm_fn)tanf,
        [C64_LIBM_ASINF - C64_LIBM_FIRST] = (c64_libm_fn)asinf,
        [C64_LIBM_ACOSF - C64_LIBM_FIRST] = (c64_libm_fn)acosf,
        [C64_LIBM_ATANF - C64_LIBM_FIRST] = (c64_libm_fn)atanf,
        [C64_LIBM_SINHF - C64_LIBM_FIRST] = (c64_libm_fn)sinhf,
        [C64_LIBM_COSHF - C64_LIBM_FIRST] = (c64_libm_fn)coshf,
        [C64_LIBM_TANHF - C64_LIBM_FIRST] = (c64_libm_fn)tanhf,
        [C64_LIBM_ASINHF - C64_LIBM_FIRST] = (c64_libm_fn)asinhf,
        [C64_LIBM_ACOSHF - C64_LIBM_FIRST] = (c64_libm_fn)acoshf,
        [C64_LIBM_ATANHF - C64_LIBM_FIRST] = (c64_libm_fn)atanhf,
        [C64_LIBM_EXPF - C64_LIBM_FIRST] = (c64_libm_fn)expf,
        [C64_LIBM_EXP2F - C64_LIBM_FIRST] = (c64_libm_fn)exp2f,
        [C64_LIBM_EXPM1F - C64_LIBM_FIRST] = (c64_libm_fn)expm1f,
        [C64_LIBM_LOGF - C64_LIBM_FIRST] = (c64_libm_fn)logf,
        [C64_LIBM_LOG2F - C64_LIBM_FIRST] = (c64_libm_fn)log2f,
        [C64_LIBM_LOG10F - C64_LIBM_FIRST] = (c64_libm_fn)log10f,
        [C64_LIBM_LOG1PF - C64_LIBM_FIRST] = (c64_libm_fn)log1pf,
        [C64_LIBM_CBRTF - C64_LIBM_FIRST] = (c64_libm_fn)cbrtf,
        [C64_LIBM_ERFF - C64_LIBM_FIRST] = (c64_libm_fn)erff,
        [C64_LIBM_ERFCF - C64_LIBM_FIRST] = (c64_libm_fn)erfcf,
        [C64_LIBM_TGAMMAF - C64_LIBM_FIRST] = (c64_libm_fn)tgammaf,
        [C64_LIBM_FLOORF - C64_LIBM_FIRST] = (c64_libm_fn)floorf,
        [C64_LIBM_CEILF - C64_LIBM_FIRST] = (c64_libm_fn)ceilf,
        [C64_LIBM_TRUNCF - C64_LIBM_FIRST] = (c64_libm_fn)truncf,
        [C64_LIBM_ROUNDF - C64_LIBM_FIRST] = (c64_libm_fn)roundf,
        [C64_LIBM_RINTF - C64_LIBM_FIRST] = (c64_libm_fn)rintf,
        [C64_LIBM_NEARBYINTF - C64_LIBM_FIRST] = (c64_libm_fn)nearbyintf,
        [C64_LIBM_ATAN2F - C64_LIBM_FIRST] = (c64_libm_fn)atan2f,
        [C64_LIBM_POWF - C64_LIBM_FIRST] = (c64_libm_fn)powf,
        [C64_LIBM_HYPOTF - C64_LIBM_FIRST] = (c64_libm_fn)hypotf,
        [C64_LIBM_FMODF - C64_LIBM_FIRST] = (c64_libm_fn)fmodf,
        [C64_LIBM_REMAINDERF - C64_LIBM_FIRST] = (c64_libm_fn)remainderf,
        [C64_LIBM_COPYSIGNF - C64_LIBM_FIRST] = (c64_libm_fn)copysignf,
        [C64_LIBM_FMAF - C64_LIBM_FIRST] = (c64_libm_fn)fmaf,
        [C64_LIBM_LDEXPF - C64_LIBM_FIRST] = (c64_libm_fn)ldexpf,
        [C64_LIBM_SCALBNF - C64_LIBM_FIRST] = (c64_libm_fn)scalbnf,
    };
    static_assert(sizeof(table) / sizeof(*table) == C64_LIBM_LAST - C64_LIBM_FIRST + 1);
    return table;
}

uint64_t c64_native_libc_thunk(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
                               uint64_t kind) {
    if (kind >= C64_THUNK_HOST_BASE)
        return c64_host_thunk_dispatch(f, (uint16_t)kind);
    if (kind >= C64_LIBM_FIRST && kind <= C64_LIBM_LAST)
        return dispatch_libm(f->ctx, x0, (c64_libc_kind)kind);
    c64_vm *vm = f->vm;
    const uint8_t *perm = vm->direct.permissions;
    if (!perm)
        return 0;
    uintptr_t bias = f->bias;
    switch ((c64_libc_kind)kind) {
    case C64_LIBC_MEMCPY_CHK:
    case C64_LIBC_MEMMOVE_CHK:
        if (x2 > f->ctx->x[3])
            return 0;
        kind = (c64_libc_kind)kind == C64_LIBC_MEMCPY_CHK ? C64_LIBC_MEMCPY : C64_LIBC_MEMMOVE;
        [[fallthrough]];
    case C64_LIBC_MEMCPY:
    case C64_LIBC_MEMMOVE: {
        thunk_range dst, src;
        if (!validate_range(vm, perm, bias, x0, x2, true, &dst) ||
            !validate_range(vm, perm, bias, x1, x2, false, &src))
            return 0;
        if (x2) {
            if (dst.host && src.host) {
                if ((c64_libc_kind)kind == C64_LIBC_MEMCPY &&
                    (dst.host + x2 <= src.host || src.host + x2 <= dst.host))
                    memcpy(dst.host, src.host, (size_t)x2);
                else
                    memmove(dst.host, src.host, (size_t)x2);
            } else {
                if (x0 < x1 + x2 && x1 < x0 + x2)
                    return 0;
                uint64_t rem = x2;
                size_t di = dst.first_idx, si = src.first_idx;
                size_t doff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
                size_t soff = (size_t)(x1 & (C64_PAGE_SIZE - 1));
                uint8_t *dp = dst.host;
                const uint8_t *sp = src.host;
                while (rem) {
                    size_t dc = dp ? (size_t)rem : C64_PAGE_SIZE - doff;
                    size_t sc = sp ? (size_t)rem : C64_PAGE_SIZE - soff;
                    size_t chunk = dc < sc ? dc : sc;
                    if ((uint64_t)chunk > rem)
                        chunk = (size_t)rem;
                    uint8_t *dcur = dp ? dp : c64_page_data(vm, vm->pages[di]) + doff;
                    const uint8_t *scur = sp ? sp : c64_page_data(vm, vm->pages[si]) + soff;
                    memcpy(dcur, scur, chunk);
                    rem -= chunk;
                    if (dp) {
                        dp += chunk;
                    } else {
                        doff += chunk;
                        if (doff == C64_PAGE_SIZE) {
                            doff = 0;
                            ++di;
                        }
                    }
                    if (sp) {
                        sp += chunk;
                    } else {
                        soff += chunk;
                        if (soff == C64_PAGE_SIZE) {
                            soff = 0;
                            ++si;
                        }
                    }
                }
            }
            if (f->reservation)
                c64_reservation_clear((c64_reservation *)f->reservation);
        }
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_MEMSET_CHK:
        if (x2 > f->ctx->x[3])
            return 0;
        [[fallthrough]];
    case C64_LIBC_MEMSET: {
        thunk_range dst;
        if (!validate_range(vm, perm, bias, x0, x2, true, &dst))
            return 0;
        if (x2) {
            int byte = (int)(x1 & 0xffu);
            if (dst.host) {
                memset(dst.host, byte, (size_t)x2);
            } else {
                uint64_t rem = x2;
                size_t di = dst.first_idx;
                size_t doff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
                while (rem) {
                    size_t chunk = C64_PAGE_SIZE - doff;
                    if ((uint64_t)chunk > rem)
                        chunk = (size_t)rem;
                    memset(c64_page_data(vm, vm->pages[di]) + doff, byte, chunk);
                    rem -= chunk;
                    doff = 0;
                    ++di;
                }
            }
            if (f->reservation)
                c64_reservation_clear((c64_reservation *)f->reservation);
        }
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_MEMCMP:
    case C64_LIBC_BCMP: {
        thunk_range a, b;
        if (!validate_range(vm, perm, bias, x0, x2, false, &a) ||
            !validate_range(vm, perm, bias, x1, x2, false, &b))
            return 0;
        int r = 0;
        if (x2) {
            if (a.host && b.host) {
                r = memcmp(a.host, b.host, (size_t)x2);
            } else {
                uint64_t rem = x2;
                size_t ai = a.first_idx, bi = b.first_idx;
                size_t aoff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
                size_t boff = (size_t)(x1 & (C64_PAGE_SIZE - 1));
                const uint8_t *ap = a.host, *bp = b.host;
                while (rem) {
                    size_t ac = ap ? (size_t)rem : C64_PAGE_SIZE - aoff;
                    size_t bc = bp ? (size_t)rem : C64_PAGE_SIZE - boff;
                    size_t chunk = ac < bc ? ac : bc;
                    if ((uint64_t)chunk > rem)
                        chunk = (size_t)rem;
                    const uint8_t *acur = ap ? ap : c64_page_data(vm, vm->pages[ai]) + aoff;
                    const uint8_t *bcur = bp ? bp : c64_page_data(vm, vm->pages[bi]) + boff;
                    r = memcmp(acur, bcur, chunk);
                    if (r)
                        break;
                    rem -= chunk;
                    if (ap) {
                        ap += chunk;
                    } else {
                        aoff += chunk;
                        if (aoff == C64_PAGE_SIZE) {
                            aoff = 0;
                            ++ai;
                        }
                    }
                    if (bp) {
                        bp += chunk;
                    } else {
                        boff += chunk;
                        if (boff == C64_PAGE_SIZE) {
                            boff = 0;
                            ++bi;
                        }
                    }
                }
            }
        }
        f->thunk_ret = (uint64_t)(int64_t)r;
        return 1;
    }
    case C64_LIBC_STRLEN: {
        uint64_t cur = x0;
        for (;;) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            const uint8_t *z = memchr(p, 0, chunk);
            if (z) {
                f->thunk_ret = (cur - x0) + (uint64_t)(size_t)(z - p);
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
        }
    }
    case C64_LIBC_STRNLEN: {
        uint64_t cur = x0, rem = x1;
        while (rem) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            if ((uint64_t)chunk > rem)
                chunk = (size_t)rem;
            const uint8_t *z = memchr(p, 0, chunk);
            if (z) {
                f->thunk_ret = (cur - x0) + (uint64_t)(size_t)(z - p);
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
            rem -= chunk;
        }
        f->thunk_ret = x1;
        return 1;
    }
    case C64_LIBC_STRCMP: {
        uint64_t p1 = x0, p2 = x1;
        for (;;) {
            const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
            const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
            if (!b)
                return 0;
            size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
            size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
            size_t chunk = c1 < c2 ? c1 : c2;
            const uint8_t *z = memchr(a, 0, chunk);
            size_t len = z ? (size_t)(z - a) + 1 : chunk;
            int r = memcmp(a, b, len);
            if (r || z) {
                f->thunk_ret = (uint64_t)(int64_t)r;
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
                return 0;
            p1 += chunk;
            p2 += chunk;
        }
    }
    case C64_LIBC_STRNCMP: {
        uint64_t p1 = x0, p2 = x1, rem = x2;
        while (rem) {
            const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
            const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
            if (!b)
                return 0;
            size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
            size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
            size_t chunk = c1 < c2 ? c1 : c2;
            if ((uint64_t)chunk > rem)
                chunk = (size_t)rem;
            const uint8_t *z = memchr(a, 0, chunk);
            size_t len = z ? (size_t)(z - a) + 1 : chunk;
            int r = memcmp(a, b, len);
            if (r || z) {
                f->thunk_ret = (uint64_t)(int64_t)r;
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
                return 0;
            p1 += chunk;
            p2 += chunk;
            rem -= chunk;
        }
        f->thunk_ret = 0;
        return 1;
    }
    case C64_LIBC_STRCHR: {
        uint64_t cur = x0;
        int ch = (int)(x1 & 0xffu);
        for (;;) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            const uint8_t *z = memchr(p, 0, chunk);
            size_t search = z ? (size_t)(z - p) + 1 : chunk;
            const uint8_t *hit = memchr(p, ch, search);
            if (hit) {
                f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
                return 1;
            }
            if (z) {
                f->thunk_ret = 0;
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
        }
    }
    case C64_LIBC_MEMCHR: {
        uint64_t cur = x0, rem = x2;
        int ch = (int)(x1 & 0xffu);
        while (rem) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            if ((uint64_t)chunk > rem)
                chunk = (size_t)rem;
            const uint8_t *hit = memchr(p, ch, chunk);
            if (hit) {
                f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
            rem -= chunk;
        }
        f->thunk_ret = 0;
        return 1;
    }
    case C64_LIBC_STRCHRNUL: {
        uint64_t cur = x0;
        int ch = (int)(x1 & 0xffu);
        for (;;) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            const uint8_t *z = memchr(p, 0, chunk);
            size_t search = z ? (size_t)(z - p) + 1 : chunk;
            const uint8_t *hit = memchr(p, ch, search);
            if (hit) {
                f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
                return 1;
            }
            if (z) {
                f->thunk_ret = cur + (uint64_t)(size_t)(z - p);
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
        }
    }
    case C64_LIBC_STRRCHR: {
        uint64_t len = 0;
        if (!guest_cstr_len(vm, perm, bias, x0, &len))
            return 0;
        thunk_range src;
        if (!validate_range(vm, perm, bias, x0, len + 1, false, &src) || !src.host)
            return 0;
        int ch = (int)(x1 & 0xffu);
        const uint8_t *hit = memrchr(src.host, ch, (size_t)(len + 1));
        f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - src.host) : 0;
        return 1;
    }
    case C64_LIBC_MEMRCHR: {
        thunk_range src;
        if (!validate_range(vm, perm, bias, x0, x2, false, &src))
            return 0;
        if (!x2) {
            f->thunk_ret = 0;
            return 1;
        }
        if (!src.host)
            return 0;
        const uint8_t *hit = memrchr(src.host, (int)(x1 & 0xffu), (size_t)x2);
        f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - src.host) : 0;
        return 1;
    }
    case C64_LIBC_RAWMEMCHR: {
        uint64_t cur = x0;
        int ch = (int)(x1 & 0xffu);
        for (;;) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            const uint8_t *hit = memchr(p, ch, chunk);
            if (hit) {
                f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
                return 1;
            }
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
        }
    }
    case C64_LIBC_STRCPY_CHK:
    case C64_LIBC_STPCPY_CHK:
    case C64_LIBC_STRCPY:
    case C64_LIBC_STPCPY: {
        uint64_t len = 0;
        if (!guest_cstr_len(vm, perm, bias, x1, &len))
            return 0;
        if ((kind == C64_LIBC_STRCPY_CHK || kind == C64_LIBC_STPCPY_CHK) && len + 1 > x2)
            return 0;
        thunk_range dst, src;
        if (!validate_range(vm, perm, bias, x0, len + 1, true, &dst) || !dst.host ||
            !validate_range(vm, perm, bias, x1, len + 1, false, &src) || !src.host)
            return 0;
        memmove(dst.host, src.host, (size_t)(len + 1));
        if (f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = (kind == C64_LIBC_STPCPY || kind == C64_LIBC_STPCPY_CHK) ? x0 + len : x0;
        return 1;
    }
    case C64_LIBC_STRNCPY_CHK:
        if (x2 > f->ctx->x[3])
            return 0;
        [[fallthrough]];
    case C64_LIBC_STRNCPY: {
        thunk_range dst;
        if (!validate_range(vm, perm, bias, x0, x2, true, &dst))
            return 0;
        if (!x2) {
            f->thunk_ret = x0;
            return 1;
        }
        if (!dst.host)
            return 0;
        uint64_t cur = x1, rem = x2, slen = 0;
        while (rem) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            if ((uint64_t)chunk > rem)
                chunk = (size_t)rem;
            const uint8_t *z = memchr(p, 0, chunk);
            if (z) {
                slen += (uint64_t)(size_t)(z - p);
                break;
            }
            slen += chunk;
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
            rem -= chunk;
        }
        thunk_range src;
        if (!validate_range(vm, perm, bias, x1, slen, false, &src) || (slen && !src.host))
            return 0;
        if (slen)
            memmove(dst.host, src.host, (size_t)slen);
        if (slen < x2)
            memset(dst.host + slen, 0, (size_t)(x2 - slen));
        if (f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_STRCAT_CHK:
    case C64_LIBC_STRCAT: {
        uint64_t dlen = 0, slen = 0;
        if (!guest_cstr_len(vm, perm, bias, x0, &dlen) ||
            !guest_cstr_len(vm, perm, bias, x1, &slen))
            return 0;
        if (kind == C64_LIBC_STRCAT_CHK && (dlen > UINT64_MAX - slen - 1 || dlen + slen + 1 > x2))
            return 0;
        thunk_range dst, src;
        if (!validate_range(vm, perm, bias, x0 + dlen, slen + 1, true, &dst) || !dst.host ||
            !validate_range(vm, perm, bias, x1, slen + 1, false, &src) || !src.host)
            return 0;
        memmove(dst.host, src.host, (size_t)(slen + 1));
        if (f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_STRNCAT_CHK:
    case C64_LIBC_STRNCAT: {
        uint64_t dlen = 0;
        if (!guest_cstr_len(vm, perm, bias, x0, &dlen))
            return 0;
        uint64_t cur = x1, rem = x2, slen = 0;
        while (rem) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            if ((uint64_t)chunk > rem)
                chunk = (size_t)rem;
            const uint8_t *z = memchr(p, 0, chunk);
            if (z) {
                slen += (uint64_t)(size_t)(z - p);
                break;
            }
            slen += chunk;
            if ((uint64_t)chunk > UINT64_MAX - cur)
                return 0;
            cur += chunk;
            rem -= chunk;
        }
        if (kind == C64_LIBC_STRNCAT_CHK &&
            (dlen > UINT64_MAX - slen - 1 || dlen + slen + 1 > f->ctx->x[3]))
            return 0;
        thunk_range dst, src;
        if (!validate_range(vm, perm, bias, x0 + dlen, slen + 1, true, &dst) || !dst.host ||
            !validate_range(vm, perm, bias, x1, slen, false, &src) || (slen && !src.host))
            return 0;
        if (slen)
            memmove(dst.host, src.host, (size_t)slen);
        dst.host[slen] = 0;
        if (f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_STRSTR: {
        uint64_t hlen = 0, nlen = 0;
        if (!guest_cstr_len(vm, perm, bias, x1, &nlen))
            return 0;
        if (!nlen) {
            f->thunk_ret = x0;
            return 1;
        }
        if (!guest_cstr_len(vm, perm, bias, x0, &hlen))
            return 0;
        thunk_range hay, ndl;
        if (!validate_range(vm, perm, bias, x0, hlen + 1, false, &hay) || !hay.host ||
            !validate_range(vm, perm, bias, x1, nlen + 1, false, &ndl) || !ndl.host)
            return 0;
        const uint8_t *hit = memmem(hay.host, (size_t)hlen, ndl.host, (size_t)nlen);
        f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - hay.host) : 0;
        return 1;
    }
    case C64_LIBC_MEMMEM: {
        uint64_t nlen = f->ctx->x[3];
        if (!nlen) {
            f->thunk_ret = x0;
            return 1;
        }
        if (x1 < nlen) {
            f->thunk_ret = 0;
            return 1;
        }
        thunk_range hay, ndl;
        if (!validate_range(vm, perm, bias, x0, x1, false, &hay) || !hay.host ||
            !validate_range(vm, perm, bias, x2, nlen, false, &ndl) || !ndl.host)
            return 0;
        const uint8_t *hit = memmem(hay.host, (size_t)x1, ndl.host, (size_t)nlen);
        f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - hay.host) : 0;
        return 1;
    }
    case C64_LIBC_STRSPN:
    case C64_LIBC_STRCSPN:
    case C64_LIBC_STRPBRK: {
        uint64_t slen = 0, alen = 0;
        if (!guest_cstr_len(vm, perm, bias, x0, &slen) ||
            !guest_cstr_len(vm, perm, bias, x1, &alen))
            return 0;
        thunk_range s, a;
        if (!validate_range(vm, perm, bias, x0, slen + 1, false, &s) || !s.host ||
            !validate_range(vm, perm, bias, x1, alen + 1, false, &a) || !a.host)
            return 0;
        if (kind == C64_LIBC_STRSPN)
            f->thunk_ret = (uint64_t)strspn((const char *)s.host, (const char *)a.host);
        else if (kind == C64_LIBC_STRCSPN)
            f->thunk_ret = (uint64_t)strcspn((const char *)s.host, (const char *)a.host);
        else {
            const char *hit = strpbrk((const char *)s.host, (const char *)a.host);
            f->thunk_ret = hit ? x0 + (uint64_t)(size_t)((const uint8_t *)hit - s.host) : 0;
        }
        return 1;
    }
    case C64_LIBC_CLOCK_GETTIME: {
        if (!vm->wall_clock || !x1)
            return 0;
        uint8_t *dst = nullptr;
        if (x1 < C64_APERTURE - sizeof(struct timespec) &&
            (x1 >> 12) == ((x1 + sizeof(struct timespec) - 1) >> 12) &&
            (perm[x1 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE) {
            dst = (uint8_t *)(bias + x1);
        } else {
            thunk_range ts;
            if (!validate_range(vm, perm, bias, x1, sizeof(struct timespec), true, &ts) || !ts.host)
                return 0;
            dst = ts.host;
        }
        if (((uintptr_t)dst & (_Alignof(struct timespec) - 1)) == 0) {
            if (clock_gettime((clockid_t)(int32_t)x0, (struct timespec *)(void *)dst) != 0)
                return 0;
        } else {
            struct timespec now;
            if (clock_gettime((clockid_t)(int32_t)x0, &now) != 0)
                return 0;
            memcpy(dst, &now, sizeof(now));
        }
        if (f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = 0;
        return 1;
    }
    case C64_LIBC_CLOCK_GETRES: {
        if (!vm->wall_clock)
            return 0;
        struct timespec res;
        if (clock_getres((clockid_t)(int32_t)x0, &res) != 0)
            return 0;
        if (x1) {
            thunk_range ts;
            if (!validate_range(vm, perm, bias, x1, sizeof(struct timespec), true, &ts) || !ts.host)
                return 0;
            memcpy(ts.host, &res, sizeof(res));
            if (f->reservation)
                c64_reservation_clear((c64_reservation *)f->reservation);
        }
        f->thunk_ret = 0;
        return 1;
    }
    case C64_LIBC_GETTIMEOFDAY: {
        if (!vm->wall_clock)
            return 0;
        struct timeval tv;
        struct timezone tz;
        if (gettimeofday(&tv, &tz) != 0)
            return 0;
        thunk_range rtv = {0}, rtz = {0};
        if (x0 && (!validate_range(vm, perm, bias, x0, sizeof(tv), true, &rtv) || !rtv.host))
            return 0;
        if (x1 && (!validate_range(vm, perm, bias, x1, sizeof(tz), true, &rtz) || !rtz.host))
            return 0;
        if (x0)
            memcpy(rtv.host, &tv, sizeof(tv));
        if (x1)
            memcpy(rtz.host, &tz, sizeof(tz));
        if ((x0 || x1) && f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = 0;
        return 1;
    }
    case C64_LIBC_BZERO: {
        thunk_range dst;
        if (!validate_range(vm, perm, bias, x0, x1, true, &dst))
            return 0;
        if (x1) {
            if (!dst.host)
                return 0;
            memset(dst.host, 0, (size_t)x1);
            if (f->reservation)
                c64_reservation_clear((c64_reservation *)f->reservation);
        }
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_WMEMCPY:
    case C64_LIBC_WMEMMOVE: {
        if (x2 > UINT64_MAX / 4u)
            return 0;
        uint64_t bytes = x2 * 4u;
        thunk_range dst, src;
        if (!validate_range(vm, perm, bias, x0, bytes, true, &dst) ||
            !validate_range(vm, perm, bias, x1, bytes, false, &src))
            return 0;
        if (bytes) {
            if (!dst.host || !src.host)
                return 0;
            if ((c64_libc_kind)kind == C64_LIBC_WMEMCPY &&
                (dst.host + bytes <= src.host || src.host + bytes <= dst.host))
                memcpy(dst.host, src.host, (size_t)bytes);
            else
                memmove(dst.host, src.host, (size_t)bytes);
            if (f->reservation)
                c64_reservation_clear((c64_reservation *)f->reservation);
        }
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_WMEMSET: {
        if (x2 > UINT64_MAX / 4u)
            return 0;
        uint64_t bytes = x2 * 4u;
        thunk_range dst;
        if (!validate_range(vm, perm, bias, x0, bytes, true, &dst))
            return 0;
        if (bytes) {
            if (!dst.host || ((uintptr_t)dst.host & 3u) != 0)
                return 0;
            wmemset((wchar_t *)(void *)dst.host, (wchar_t)(uint32_t)x1, (size_t)x2);
            if (f->reservation)
                c64_reservation_clear((c64_reservation *)f->reservation);
        }
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_WMEMCMP: {
        if (x2 > UINT64_MAX / 4u)
            return 0;
        uint64_t bytes = x2 * 4u;
        thunk_range a, b;
        if (!validate_range(vm, perm, bias, x0, bytes, false, &a) ||
            !validate_range(vm, perm, bias, x1, bytes, false, &b))
            return 0;
        int r = 0;
        if (bytes) {
            if (!a.host || !b.host || ((uintptr_t)a.host & 3u) != 0 ||
                ((uintptr_t)b.host & 3u) != 0)
                return 0;
            r = wmemcmp((const wchar_t *)(const void *)a.host,
                        (const wchar_t *)(const void *)b.host, (size_t)x2);
        }
        f->thunk_ret = (uint64_t)(int64_t)r;
        return 1;
    }
    case C64_LIBC_WCSLEN: {
        if (x0 & 3u)
            return 0;
        uint64_t cur = x0, total = 0;
        for (;;) {
            const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
            if (!p)
                return 0;
            size_t chunk_bytes = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
            size_t nw = chunk_bytes / 4u;
            const uint32_t *wp = (const uint32_t *)(const void *)p;
            for (size_t i = 0; i < nw; ++i) {
                if (!wp[i]) {
                    f->thunk_ret = total + i;
                    return 1;
                }
            }
            total += nw;
            if ((uint64_t)chunk_bytes > UINT64_MAX - cur)
                return 0;
            cur += chunk_bytes;
        }
    }
    case C64_LIBC_STRCASECMP:
    case C64_LIBC_STRNCASECMP: {
        uint64_t p1 = x0, p2 = x1, rem = kind == C64_LIBC_STRNCASECMP ? x2 : UINT64_MAX;
        while (rem) {
            const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
            const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
            if (!b)
                return 0;
            size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
            size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
            size_t chunk = c1 < c2 ? c1 : c2;
            if ((uint64_t)chunk > rem)
                chunk = (size_t)rem;
            for (size_t i = 0; i < chunk; ++i) {
                unsigned char ca = a[i], cb = b[i];
                if ((ca | cb) >= 0x80u)
                    return 0; /* Defer non-ASCII bytes to guest locale. */
                if (ca >= 'A' && ca <= 'Z')
                    ca = (unsigned char)(ca + ('a' - 'A'));
                if (cb >= 'A' && cb <= 'Z')
                    cb = (unsigned char)(cb + ('a' - 'A'));
                if (ca != cb || !ca) {
                    f->thunk_ret = (uint64_t)(int64_t)((int)ca - (int)cb);
                    return 1;
                }
            }
            if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
                return 0;
            p1 += chunk;
            p2 += chunk;
            rem -= chunk;
        }
        f->thunk_ret = 0;
        return 1;
    }
    case C64_LIBC_SINCOS: {
        double a = read_dreg(f->ctx, 0);
        if (!isfinite(a) || !x0 || !x1)
            return 0;
        thunk_range rs, rc;
        if (!validate_range(vm, perm, bias, x0, sizeof(double), true, &rs) || !rs.host ||
            !validate_range(vm, perm, bias, x1, sizeof(double), true, &rc) || !rc.host)
            return 0;
        double sv = sin(a), cv = cos(a);
        if (!isfinite(sv) || !isfinite(cv))
            return 0;
        memcpy(rs.host, &sv, sizeof(sv));
        memcpy(rc.host, &cv, sizeof(cv));
        if (f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = x0;
        return 1;
    }
    case C64_LIBC_SINCOSF: {
        float a = read_sreg(f->ctx, 0);
        if (!isfinite(a) || !x0 || !x1)
            return 0;
        thunk_range rs, rc;
        if (!validate_range(vm, perm, bias, x0, sizeof(float), true, &rs) || !rs.host ||
            !validate_range(vm, perm, bias, x1, sizeof(float), true, &rc) || !rc.host)
            return 0;
        float sv = sinf(a), cv = cosf(a);
        if (!isfinite(sv) || !isfinite(cv))
            return 0;
        memcpy(rs.host, &sv, sizeof(sv));
        memcpy(rc.host, &cv, sizeof(cv));
        if (f->reservation)
            c64_reservation_clear((c64_reservation *)f->reservation);
        f->thunk_ret = x0;
        return 1;
    }
    default:
        return 0;
    }
}
