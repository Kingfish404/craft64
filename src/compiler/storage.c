#define _GNU_SOURCE
#include "compiler/storage.h"
#include "base/digest.h"
#include "base/format.h"
#include "host/linux/host.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

static void filename(char name[static 80], const c64_digest *id, bool bundle) {
    c64_digest_hex(id, name);
    strcpy(name + 64, bundle ? ".c64aot" : ".c64pack");
}
static bool managed(const char *name) {
    return strspn(name, "0123456789abcdef") == 64 &&
           (!strcmp(name + 64, ".c64aot") || !strcmp(name + 64, ".c64pack"));
}
/* An imported code digest alone cannot establish who validated it. A cache
   directory has one private random HMAC key. Only validated compiler output
   is signed. Standalone and worker imports still require native-code replay. */
bool c64_storage_tag(const c64_storage *s, const char *domain, const c64_digest *key,
                     const uint8_t digest[static 32], c64_digest *out) {
    uint8_t pad[64], content[64];
    memcpy(content, key->bytes, 32);
    memcpy(content + 32, digest, 32);
    c64_digest message, inner;
    if (c64_identity(domain, C64_NATIVE_ABI, (c64_byte_span){content, 64}, &message) != C64_OK)
        return false;
    c64_sha256 hash;
    for (unsigned pass = 0; pass < 2; ++pass) {
        memset(pad, pass ? 0x5c : 0x36, sizeof(pad));
        for (unsigned i = 0; i < 32; ++i)
            pad[i] ^= s->signing_key[i];
        c64_sha256_init(&hash);
        if (c64_sha256_update(&hash, (c64_byte_span){pad, sizeof(pad)}) != C64_OK ||
            c64_sha256_update(&hash, (c64_byte_span){pass ? inner.bytes : message.bytes, 32}) != C64_OK)
            return false;
        c64_sha256_final(&hash, pass ? out : &inner);
    }
    return true;
}
static bool lock_dir(int fd) {
    while (flock(fd, LOCK_EX))
        if (errno != EINTR)
            return false;
    return true;
}
static bool load_key(c64_storage *s) {
    const char *name = ".c64-key-v1";
    if (!lock_dir(s->dir))
        return false;
    int fd = openat(s->dir, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    bool ok = false;
    if (fd >= 0) {
        struct stat st;
        ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
             (st.st_mode & 0777) == 0600 && st.st_nlink == 1 && st.st_size == 32 &&
             pread(fd, s->signing_key, 32, 0) == 32;
        close(fd);
    } else if (errno == ENOENT && c64_host_entropy(s->signing_key, 32, 0) == 32) {
        char temp[80];
        snprintf(temp, sizeof(temp), ".key-%ju", (uintmax_t)getpid());
        fd = openat(s->dir, temp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (fd >= 0) {
            ok = write(fd, s->signing_key, 32) == 32 && !renameat(s->dir, temp, s->dir, name);
            close(fd);
            if (!ok)
                unlinkat(s->dir, temp, 0);
        }
    }
    flock(s->dir, LOCK_UN);
    return ok;
}
static void enforce_budget(c64_storage *s);
void c64_storage_open(c64_storage *s, const c64_run_config *cfg) {
    *s = (c64_storage){.dir = -1, .budget = cfg->cache_bytes, .stamp.tv_sec = -1};
    if (cfg->cache_mode == C64_CACHE_OFF || !s->budget)
        return;
    char path[4096];
    const char *dir = cfg->cache_directory;
    struct stat st;
    if (!dir) {
        const char *runtime =
            geteuid() == getuid() && getegid() == getgid() ? getenv("XDG_RUNTIME_DIR") : nullptr;
        bool use_runtime = runtime && runtime[0] == '/' && !lstat(runtime, &st) && S_ISDIR(st.st_mode) &&
                           st.st_uid == geteuid() && (st.st_mode & 0777) == 0700 &&
                           c64_format(path, sizeof(path), "%s/craft64-cache", runtime);
        if (!use_runtime && !c64_format(path, sizeof(path), "/tmp/craft64-cache-%ju", (uintmax_t)geteuid()))
            return;
        dir = path;
    }
    if (mkdir(dir, 0700) && errno != EEXIST)
        return;
    int fd = open(dir, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
    if (fd >= 0 && !fstat(fd, &st) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700)
        s->dir = fd;
    else if (fd >= 0)
        close(fd);
    if (s->dir >= 0 && !load_key(s))
        c64_storage_close(s);
    if (s->dir >= 0)
        enforce_budget(s);
}
void c64_storage_close(c64_storage *s) {
    if (s->dir >= 0)
        close(s->dir);
    s->dir = -1;
}
static bool owned(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 0077) && st->st_nlink == 1;
}
static bool owned_fd(const struct stat *st) {
    /* A lock-free reader may fstat an open fd after a concurrent renameat()
       replaces the entry and drops the superseded inode's link count to 0. */
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 0077) && st->st_nlink <= 1;
}
static void seal_name(char name[static 80], const c64_digest *id) {
    c64_digest_hex(id, name);
    strcpy(name + 64, ".c64seal");
}
/* Keep the directory-specific signature outside the reproducible image. The
   inode attribute is published with its data. Filesystems without attributes
   use a private detached signature under the same publication lock. */
static bool bundle_tag(int dir, int fd, const c64_digest *id, c64_digest *tag, bool publish) {
#ifdef __linux__
    const char *attribute = "user.craft64.signature";
    if (publish ? !fsetxattr(fd, attribute, tag->bytes, 32, 0)
                : fgetxattr(fd, attribute, tag->bytes, 32) == 32)
        return true;
#else
    (void)fd;
#endif
    char name[80];
    seal_name(name, id);
    if (!publish) {
        int seal = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (seal < 0)
            return false;
        struct stat st;
        bool ok =
            !fstat(seal, &st) && owned_fd(&st) && st.st_size == 32 && pread(seal, tag->bytes, 32, 0) == 32;
        close(seal);
        return ok;
    }
    char temp[80];
    snprintf(temp, sizeof(temp), ".seal-%ju", (uintmax_t)getpid());
    int seal = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (seal < 0)
        return false;
    bool ok = write(seal, tag->bytes, 32) == 32 && !renameat(dir, temp, dir, name);
    close(seal);
    if (!ok)
        unlinkat(dir, temp, 0);
    return ok;
}
bool c64_pack_exists(const c64_storage *s, const c64_block_key *key) {
    c64_digest id;
    char name[80];
    struct stat st;
    if (s->dir < 0 || !c64_pack_id(key, &id))
        return false;
    filename(name, &id, false);
    return !fstatat(s->dir, name, &st, AT_SYMLINK_NOFOLLOW) && owned(&st);
}
void c64_storage_discard_bundle(c64_storage *s, const c64_digest *id, ino_t inode) {
    if (!inode || s->dir < 0 || !lock_dir(s->dir))
        return;
    char name[80];
    filename(name, id, true);
    struct stat st;
    if (!fstatat(s->dir, name, &st, AT_SYMLINK_NOFOLLOW) && owned(&st) && st.st_ino == inode) {
        unlinkat(s->dir, name, 0);
        seal_name(name, id);
        unlinkat(s->dir, name, 0);
    }
    flock(s->dir, LOCK_UN);
}
size_t c64_storage_read_pack(const c64_storage *s, const c64_digest *id, uint8_t *buf, size_t max) {
    if (s->dir < 0 || !buf || !max)
        return 0;
    char name[80];
    filename(name, id, false);
    int fd = openat(s->dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return 0;
    size_t got = 0;
    struct stat st;
    if (!fstat(fd, &st) && owned_fd(&st) && st.st_size > 0 && (uintmax_t)st.st_size <= max) {
        size_t need = (size_t)st.st_size;
        while (got < need) {
            ssize_t n = pread(fd, buf + got, need - got, (off_t)got);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                got = 0;
                break;
            }
            got += (size_t)n;
        }
    }
    close(fd);
    return got;
}
c64_byte_span c64_storage_read(const c64_storage *s, const c64_digest *id, bool bundle, size_t max,
                               ino_t *inode) {
    c64_byte_span bytes = {0};
    if (s->dir < 0)
        return bytes;
    char name[80];
    filename(name, id, bundle);
    int fd = openat(s->dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        struct stat st;
        if (!fstat(fd, &st) && owned_fd(&st) && st.st_size > 0 && (uintmax_t)st.st_size <= max) {
            size_t n = (size_t)st.st_size;
            void *p = mmap(nullptr, n, PROT_READ, MAP_PRIVATE, fd, 0);
            if (p != MAP_FAILED) {
                c64_digest stored, computed;
                if (!bundle || (n >= 80 && bundle_tag(s->dir, fd, id, &stored, false) &&
                                c64_storage_tag(s, "bundle.tag", id, (const uint8_t *)p + 48, &computed) &&
                                !memcmp(stored.bytes, computed.bytes, 32))) {
                    bytes = (c64_byte_span){p, n};
                    if (inode)
                        *inode = st.st_ino;
                } else
                    munmap(p, n);
            }
        }
        close(fd);
    }
    return bytes;
}
void c64_storage_unmap(c64_byte_span bytes) {
    if (bytes.data)
        munmap((void *)bytes.data, bytes.size);
}
static int compare_time(struct timespec a, struct timespec b) {
    if (a.tv_sec != b.tv_sec)
        return a.tv_sec < b.tv_sec ? -1 : 1;
    return (a.tv_nsec > b.tv_nsec) - (a.tv_nsec < b.tv_nsec);
}
static struct timespec modified(const struct stat *st) {
#ifdef __APPLE__
    return st->st_mtimespec;
#else
    return st->st_mtim;
#endif
}
typedef struct {
    char name[80];
    uint64_t bytes;
    struct timespec mtime;
} cache_entry;

typedef struct {
    uint64_t magic;
    uint64_t used;
    int64_t sec;
    int64_t nsec;
} cache_usage;

static const uint64_t USAGE_MAGIC = UINT64_C(0x4336345553414731);

static int compare_entry(const void *pa, const void *pb) {
    const cache_entry *a = pa, *b = pb;
    int age = compare_time(a->mtime, b->mtime);
    return age ? age : strcmp(a->name, b->name);
}

static bool read_usage(c64_storage *s, struct timespec dir_mtime) {
    int fd = openat(s->dir, ".c64-usage", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat st;
    cache_usage u;
    bool ok = !fstat(fd, &st) && owned_fd(&st) && st.st_size == (off_t)sizeof(u) &&
              pread(fd, &u, sizeof(u), 0) == (ssize_t)sizeof(u) && u.magic == USAGE_MAGIC &&
              u.sec == (int64_t)dir_mtime.tv_sec && u.nsec == (int64_t)dir_mtime.tv_nsec;
    close(fd);
    if (ok) {
        s->used = u.used;
        s->stamp = dir_mtime;
    }
    return ok;
}

static void write_usage(c64_storage *s) {
    if (s->used < UINT64_C(1024) * 1024)
        return;
    int fd = openat(s->dir, ".c64-usage", O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    struct stat dst;
    if (!fstat(s->dir, &dst)) {
        struct timespec mt = modified(&dst);
        cache_usage u = {USAGE_MAGIC, s->used, (int64_t)mt.tv_sec, (int64_t)mt.tv_nsec};
        if (pwrite(fd, &u, sizeof(u), 0) == (ssize_t)sizeof(u))
            s->stamp = mt;
    }
    close(fd);
}

static bool scan_entries(c64_storage *s, cache_entry **out, size_t *out_count) {
    int fd = openat(s->dir, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    DIR *dir = fd < 0 ? nullptr : fdopendir(fd);
    if (!dir) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    cache_entry *items = nullptr;
    size_t count = 0, cap = 0;
    s->used = 0;
    struct dirent *ent;
    while ((ent = readdir(dir))) {
        struct stat st;
        if (!managed(ent->d_name) || fstatat(fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) || !owned(&st))
            continue;
        uint64_t bytes = (uint64_t)st.st_blocks * 512;
        if (!strcmp(ent->d_name + 64, ".c64aot")) {
            char seal[80];
            struct stat extra;
            memcpy(seal, ent->d_name, 64);
            strcpy(seal + 64, ".c64seal");
            if (!fstatat(fd, seal, &extra, AT_SYMLINK_NOFOLLOW) && owned(&extra))
                bytes += (uint64_t)extra.st_blocks * 512;
        }
        s->used += bytes;
        if (out) {
            if (count == cap) {
                size_t next = cap ? cap * 2 : 256;
                cache_entry *grown = realloc(items, next * sizeof(*grown));
                if (!grown) {
                    free(items);
                    closedir(dir);
                    return false;
                }
                items = grown;
                cap = next;
            }
            cache_entry *e = &items[count++];
            strcpy(e->name, ent->d_name);
            e->bytes = bytes;
            e->mtime = modified(&st);
        }
    }
    closedir(dir);
    if (out) {
        *out = items;
        *out_count = count;
    }
    return true;
}

static bool prune(c64_storage *s) {
    cache_entry *items = nullptr;
    size_t count = 0;
    if (!scan_entries(s, &items, &count))
        return false;
    if (s->used > s->budget && count) {
        /* Evict down to 75% on large desktop caches so subsequent writes do not
           immediately re-scan tens of thousands of entries. Keep exact budget
           semantics for small budgets used by tests. */
        uint64_t target = s->budget >= (UINT64_C(16) << 20) ? s->budget - s->budget / 4 : s->budget;
        qsort(items, count, sizeof(*items), compare_entry);
        for (size_t i = 0; i < count && s->used > target; ++i) {
            if (unlinkat(s->dir, items[i].name, 0) && errno != ENOENT) {
                free(items);
                return false;
            }
            if (!strcmp(items[i].name + 64, ".c64aot")) {
                strcpy(items[i].name + 64, ".c64seal");
                unlinkat(s->dir, items[i].name, 0);
            }
            s->used = s->used >= items[i].bytes ? s->used - items[i].bytes : 0;
        }
    }
    free(items);
    return s->used <= s->budget;
}

static void enforce_budget(c64_storage *s) {
    if (lock_dir(s->dir)) {
        struct stat st;
        bool known = !fstat(s->dir, &st) && read_usage(s, modified(&st));
        if (!known || s->used > s->budget) {
            prune(s);
            write_usage(s);
        }
        flock(s->dir, LOCK_UN);
    }
}

bool c64_storage_write(c64_storage *s, const c64_digest *id, bool bundle, c64_byte_span bytes) {
    if (s->dir < 0 || !bytes.size || bytes.size > s->budget || !lock_dir(s->dir))
        return false;
    static _Atomic unsigned sequence;
    char name[80], temp[80];
    filename(name, id, bundle);
    snprintf(temp, sizeof(temp), ".tmp-%ju-%u", (uintmax_t)getpid(), atomic_fetch_add(&sequence, 1));
    struct stat st;
    bool ok = !fstat(s->dir, &st);
    if (ok) {
        struct timespec mt = modified(&st);
        if (s->stamp.tv_sec < 0 || compare_time(s->stamp, mt)) {
            if (!read_usage(s, mt))
                ok = scan_entries(s, nullptr, nullptr);
        }
    }
    int fd = ok ? openat(s->dir, temp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600) : -1;
    ok = fd >= 0;
    size_t pos = 0;
    while (ok && pos < bytes.size) {
        ssize_t n = write(fd, bytes.data + pos, bytes.size - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            ok = false;
        else
            pos += (size_t)n;
    }
    uint64_t old = 0, added = 0;
    if (ok && !fstatat(s->dir, name, &st, AT_SYMLINK_NOFOLLOW)) {
        ok = owned(&st);
        old = (uint64_t)st.st_blocks * 512;
    }
    if (ok && bundle) {
        c64_digest tag;
        ok = bytes.size >= 80 && c64_storage_tag(s, "bundle.tag", id, bytes.data + 48, &tag) &&
             bundle_tag(s->dir, fd, id, &tag, true);
    }
    if (ok && !fstat(fd, &st))
        added = st.st_blocks ? (uint64_t)st.st_blocks * 512 : (uint64_t)st.st_size;
    if (bundle)
        added += 4096;
    ok = ok && added && added <= s->budget && !renameat(s->dir, temp, s->dir, name);
    if (fd >= 0) {
        close(fd);
        if (!ok)
            unlinkat(s->dir, temp, 0);
    }
    if (ok) {
        s->used = (s->used >= old ? s->used - old : 0) + added;
        if (s->used > s->budget)
            ok = prune(s);
    }
    write_usage(s);
    flock(s->dir, LOCK_UN);
    return ok;
}
