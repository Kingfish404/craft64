#define _POSIX_C_SOURCE 200809L
#include "cli/binfmt_cmd.h"
#include "core/base/endian.h"
#include "core/base/format.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

/* Little-endian ELF64, ET_EXEC (2) or ET_DYN (3), EM_AARCH64 (0x00b7).
	Byte 7 (EI_OSABI) uses mask 0xfc (matches SYSV 0x00 and GNU/Linux 0x03) so ELF_MASK
	contains zero \x00 bytes and accidental NUL unescaping fails closed in the kernel. */
static const char k_elf_magic[] =
	"\\x7fELF\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\xb7\\x00";
static const char k_elf_mask[] =
	"\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfc\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff";
static const char k_elf_expect_magic[] = "7f454c460201010000000000000000000200b700";
static const char k_elf_expect_mask[] = "fffffffffffffffcfffffffffffffffffeffffff";
static const char k_elf_legacy_mask[] = "ffffffffffffff00fffffffffffffffffeffffff";

/* Little-endian Mach-O 64-bit (MH_MAGIC_64 = 0xfeedfacf), CPU_TYPE_ARM64 (0x0100000c). */
static const char k_macho_magic[] = "\\xcf\\xfa\\xed\\xfe\\x0c\\x00\\x00\\x01";
static const char k_macho_mask[] = "\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff";
static const char k_macho_expect_magic[] = "cffaedfe0c000001";
static const char k_macho_expect_mask[] = "ffffffffffffffff";

typedef enum {
	BF_TARGET_ELF = 0,
	BF_TARGET_DARWIN = 1,
	BF_TARGET_ALL = 2,
} bf_target;

typedef struct {
	char name[128];
	bool name_explicit;
	char darwin_name[128];
	char flags[16];
	bool flags_explicit;
	char interpreter[4096];
	bool is_static;
	bool systemd;
	bool disable_competing;
	bool container_check;
	bf_target target;
	char binfmt_dir[4096];
	char systemd_dir[4096];
	const char *self_exe;
} bf_opts;

typedef struct {
	char state[64];
	char interpreter[4096];
	char flags[32];
	char offset[32];
	char magic[128];
	char mask[128];
} bf_entry_info;

static void bf_usage(FILE *out) {
	fputs(
		"Usage: craft64 binfmt <command> [options]\n"
		"\n"
		"Commands:\n"
		"  print        Print the kernel binfmt_misc registration string\n"
		"  systemd-conf Print a systemd-binfmt(8) drop-in configuration\n"
		"  status       Inspect current binfmt_misc registration state\n"
		"  register     Register craft64 in /proc/sys/fs/binfmt_misc (requires root)\n"
		"  reload       Re-register craft64 to refresh an F-pinned binary inode (requires root)\n"
		"  unregister   Remove craft64 from /proc/sys/fs/binfmt_misc (requires root)\n"
		"  verify       Execute an AArch64 ELF directly to verify kernel dispatch\n"
		"\n"
		"Options:\n"
		"  --interpreter PATH   Absolute path to craft64 (or craft64-static for containers/chroots)\n"
		"  --static             Prefer craft64-static and verify no PT_INTERP (for OCI containers)\n"
		"  --container          With status: strictly verify container readiness (enabled, F flag, static)\n"
		"  --darwin             Target optional ARM64 Mach-O entry (craft64-macho-arm64)\n"
		"  --all                Target both AArch64 ELF and optional ARM64 Mach-O entries\n"
		"  --flags FLAGS        Subset of POCF (default: POCF)\n"
		"  --name NAME          Registration entry name (default: craft64-aarch64)\n"
		"  --systemd            Also install or remove /etc/binfmt.d/zz-<name>.conf\n"
		"  --disable-competing  Disable competing AArch64 handlers (e.g. qemu-aarch64)\n"
		"  --help               Show this help\n",
		out);
}

static bool copy_str(char *dst, size_t cap, const char *src) {
	if (src == nullptr)
		return false;
	size_t len = strlen(src);
	if (len >= cap)
		return false;
	memcpy(dst, src, len + 1u);
	return true;
}

static void str_tolower_inplace(char *s) {
	for (; *s != '\0'; ++s)
		*s = (char)tolower((unsigned char)*s);
}

static bool write_text_file(const char *path, const char *text) {
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return false;
	size_t len = strlen(text);
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, text + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return false;
		}
		off += (size_t)n;
	}
	return close(fd) == 0;
}

static bool write_proc_file(const char *path, const char *text) {
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return false;
	size_t len = strlen(text);
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, text + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return false;
		}
		off += (size_t)n;
	}
	return close(fd) == 0;
}

static bool read_first_line(const char *path, char *out, size_t cap) {
	FILE *f = fopen(path, "r");
	if (f == nullptr)
		return false;
	bool ok = fgets(out, (int)cap, f) != nullptr;
	fclose(f);
	if (!ok)
		return false;
	size_t len = strlen(out);
	while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r'))
		out[--len] = '\0';
	return true;
}

static bool mkdir_p(const char *dir) {
	char tmp[4096];
	if (!copy_str(tmp, sizeof(tmp), dir))
		return false;
	size_t len = strlen(tmp);
	if (len == 0)
		return false;
	while (len > 1 && tmp[len - 1] == '/')
		tmp[--len] = '\0';
	for (char *p = tmp + 1; *p != '\0'; ++p) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
				return false;
			*p = '/';
		}
	}
	return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static bool is_regular_file(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool is_directory(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Returns 0 if ELF64 binary has PT_INTERP (dynamically linked), 1 if static ELF64, 2 otherwise. */
static int check_elf_linkage(const char *path) {
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 2;
	uint8_t hdr[64];
	ssize_t n = pread(fd, hdr, sizeof(hdr), 0);
	if (n < (ssize_t)sizeof(hdr)) {
		close(fd);
		return 2;
	}
	if (hdr[0] != 0x7fu || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F' ||
		hdr[4] != 2u || hdr[5] != 1u) {
		close(fd);
		return 2;
	}
	uint64_t phoff = c64_load_le64(hdr + 32);
	uint16_t phentsize = c64_load_le16(hdr + 54);
	uint16_t phnum = c64_load_le16(hdr + 56);
	if (phentsize < 56u) {
		close(fd);
		return 2;
	}
	uint16_t limit = phnum < 64u ? phnum : 64u;
	for (uint16_t i = 0; i < limit; ++i) {
		uint64_t off = phoff + (uint64_t)i * (uint64_t)phentsize;
		if (off > (uint64_t)INT64_MAX)
			break;
		uint8_t ptype_buf[4];
		ssize_t rn = pread(fd, ptype_buf, sizeof(ptype_buf), (off_t)off);
		if (rn < (ssize_t)sizeof(ptype_buf))
			break;
		if (c64_load_le32(ptype_buf) == 3u) {
			close(fd);
			return 0;
		}
	}
	close(fd);
	return 1;
}

static bool parse_entry_file(const char *path, bf_entry_info *info) {
	memset(info, 0, sizeof(*info));
	FILE *f = fopen(path, "r");
	if (f == nullptr)
		return false;
	char line[4200];
	bool first = true;
	while (fgets(line, sizeof(line), f) != nullptr) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';
		if (first) {
			(void)copy_str(info->state, sizeof(info->state), line);
			first = false;
			continue;
		}
		if (strncmp(line, "interpreter ", 12) == 0 && info->interpreter[0] == '\0') {
			const char *v = line + 12;
			while (*v == ' ' || *v == '\t')
				++v;
			(void)copy_str(info->interpreter, sizeof(info->interpreter), v);
		} else if (strncmp(line, "flags:", 6) == 0 && info->flags[0] == '\0') {
			const char *v = line + 6;
			while (*v == ' ' || *v == '\t')
				++v;
			size_t k = 0;
			while (v[k] != '\0' && v[k] != ' ' && v[k] != '\t' && k + 1u < sizeof(info->flags)) {
				info->flags[k] = v[k];
				++k;
			}
			info->flags[k] = '\0';
		} else if (strncmp(line, "offset ", 7) == 0 && info->offset[0] == '\0') {
			const char *v = line + 7;
			while (*v == ' ' || *v == '\t')
				++v;
			(void)copy_str(info->offset, sizeof(info->offset), v);
		} else if (strncmp(line, "magic ", 6) == 0 && info->magic[0] == '\0') {
			const char *v = line + 6;
			while (*v == ' ' || *v == '\t')
				++v;
			(void)copy_str(info->magic, sizeof(info->magic), v);
			str_tolower_inplace(info->magic);
		} else if (strncmp(line, "mask ", 5) == 0 && info->mask[0] == '\0') {
			const char *v = line + 5;
			while (*v == ' ' || *v == '\t')
				++v;
			(void)copy_str(info->mask, sizeof(info->mask), v);
			str_tolower_inplace(info->mask);
		}
	}
	fclose(f);
	return !first;
}

static bool is_competing_aarch64_magic(const char *magic) {
	if (strlen(magic) != 40u)
		return false;
	if (strncmp(magic, "7f454c46020101", 14) != 0)
		return false;
	if (strcmp(magic + 36, "b700") != 0)
		return false;
	for (size_t i = 14; i < 36; ++i) {
		if (!isxdigit((unsigned char)magic[i]))
			return false;
	}
	return true;
}

static bool validate_name(const char *name) {
	if (name == nullptr || name[0] == '\0')
		return false;
	if (strcmp(name, "register") == 0 || strcmp(name, "status") == 0)
		return false;
	return strchr(name, '/') == nullptr && strchr(name, ':') == nullptr;
}

static void normalize_target_name(bf_opts *o) {
	if (o->target == BF_TARGET_DARWIN && !o->name_explicit)
		(void)copy_str(o->name, sizeof(o->name), o->darwin_name);
}

static void resolve_default_interpreter(const bf_opts *o, char *out, size_t cap) {
	char self_dir[4096];
	self_dir[0] = '\0';
	if (o->self_exe != nullptr && o->self_exe[0] != '\0') {
		const char *slash = strrchr(o->self_exe, '/');
		if (slash != nullptr) {
			size_t dlen = slash == o->self_exe ? 1u : (size_t)(slash - o->self_exe);
			if (dlen < sizeof(self_dir)) {
				memcpy(self_dir, o->self_exe, dlen);
				self_dir[dlen] = '\0';
			}
		}
	}
	if (o->is_static) {
		const char *cands[3] = {nullptr, "/usr/bin/craft64-static", "/usr/local/bin/craft64-static"};
		char sibling[4096];
		if (self_dir[0] != '\0' && c64_format(sibling, sizeof(sibling), "%s/craft64-static", self_dir))
			cands[0] = sibling;
		for (size_t i = 0; i < 3u; ++i) {
			if (cands[i] != nullptr && access(cands[i], X_OK) == 0 && copy_str(out, cap, cands[i]))
				return;
		}
		(void)copy_str(out, cap, "/usr/bin/craft64-static");
		return;
	}
	const char *cands[6] = {
		nullptr,
		"/usr/bin/craft64",
		"/usr/local/bin/craft64",
		nullptr,
		"/usr/bin/craft64-static",
		"/usr/local/bin/craft64-static",
	};
	char sib_dyn[4096];
	char sib_sta[4096];
	if (self_dir[0] != '\0' && c64_format(sib_dyn, sizeof(sib_dyn), "%s/craft64", self_dir))
		cands[0] = sib_dyn;
	if (self_dir[0] != '\0' && c64_format(sib_sta, sizeof(sib_sta), "%s/craft64-static", self_dir))
		cands[3] = sib_sta;
	for (size_t i = 0; i < 6u; ++i) {
		if (cands[i] != nullptr && access(cands[i], X_OK) == 0 && copy_str(out, cap, cands[i]))
			return;
	}
	(void)copy_str(out, cap, "/usr/bin/craft64");
}

static bool validate_options(bf_opts *o) {
	normalize_target_name(o);
	if (!validate_name(o->name)) {
		fprintf(stderr, "craft64 binfmt: invalid registration name: %s\n", o->name);
		return false;
	}
	if (!validate_name(o->darwin_name)) {
		fprintf(stderr, "craft64 binfmt: invalid registration name: %s\n", o->darwin_name);
		return false;
	}
	for (const char *p = o->flags; *p != '\0'; ++p) {
		if (*p != 'P' && *p != 'O' && *p != 'C' && *p != 'F') {
			fprintf(stderr, "craft64 binfmt: invalid binfmt_misc flags '%s' (allowed: P, O, C, F)\n",
					o->flags);
			return false;
		}
	}
	if (o->interpreter[0] == '\0')
		resolve_default_interpreter(o, o->interpreter, sizeof(o->interpreter));
	if (o->interpreter[0] != '/') {
		fprintf(stderr, "craft64 binfmt: interpreter must be an absolute path: %s\n", o->interpreter);
		return false;
	}
	if (strchr(o->interpreter, ':') != nullptr) {
		fprintf(stderr, "craft64 binfmt: interpreter path must not contain ':' : %s\n", o->interpreter);
		return false;
	}
	return true;
}

static bool format_reg_line(const bf_opts *o, const char *entry_name, bool is_darwin, char *out,
							size_t cap) {
	return c64_format(out, cap, ":%s:M:0:%s:%s:%s:%s", entry_name,
					is_darwin ? k_macho_magic : k_elf_magic,
					is_darwin ? k_macho_mask : k_elf_mask, o->interpreter, o->flags);
}

static bool format_systemd_conf(const bf_opts *o, const char *entry_name, bool is_darwin, char *out,
								size_t cap) {
	char reg[4600];
	if (!format_reg_line(o, entry_name, is_darwin, reg, sizeof(reg)))
		return false;
	const char *desc = is_darwin ? "little-endian ARM64 Mach-O" : "little-endian AArch64 ELFs";
	return c64_format(out, cap,
					"# Register craft64 as the Linux binfmt_misc handler for %s.\n"
					"# Flags: P (preserve argv[0]), O (open binary FD), C (credentials), F (fix-binary).\n"
					"%s\n",
					desc, reg);
}

static void warn_deleted_procs(const char *interp_path) {
	if (interp_path == nullptr || interp_path[0] == '\0')
		return;
	DIR *d = opendir("/proc");
	if (d == nullptr)
		return;
	char expect[4120];
	if (!c64_format(expect, sizeof(expect), "%s (deleted)", interp_path)) {
		closedir(d);
		return;
	}
	char stale[1024];
	stale[0] = '\0';
	size_t stale_len = 0;
	struct dirent *ent = nullptr;
	while ((ent = readdir(d)) != nullptr) {
		if (!isdigit((unsigned char)ent->d_name[0]))
			continue;
		bool all_digits = true;
		for (const char *p = ent->d_name; *p != '\0'; ++p) {
			if (!isdigit((unsigned char)*p)) {
				all_digits = false;
				break;
			}
		}
		if (!all_digits)
			continue;
		char link_path[128];
		if (!c64_format(link_path, sizeof(link_path), "/proc/%s/exe", ent->d_name))
			continue;
		char target[4120];
		ssize_t n = readlink(link_path, target, sizeof(target) - 1u);
		if (n <= 0 || (size_t)n >= sizeof(target))
			continue;
		target[n] = '\0';
		if (strcmp(target, expect) != 0)
			continue;
		size_t plen = strlen(ent->d_name);
		size_t need = plen + (stale_len > 0 ? 1u : 0u);
		if (stale_len + need + 1u < sizeof(stale)) {
			if (stale_len > 0)
				stale[stale_len++] = ',';
			memcpy(stale + stale_len, ent->d_name, plen);
			stale_len += plen;
			stale[stale_len] = '\0';
		}
	}
	closedir(d);
	if (stale_len > 0) {
		fprintf(stderr,
				"warning: stale (deleted) interpreter processes still running (%s); "
				"restart containers/apps: pid=%s\n",
				interp_path, stale);
	}
}

static bool verify_kernel_entry(const char *binfmt_dir, const char *entry_name, bool is_darwin,
								bool strict, const char *expect_interp) {
	char entry_file[4200];
	if (!c64_format(entry_file, sizeof(entry_file), "%s/%s", binfmt_dir, entry_name) ||
		!is_regular_file(entry_file)) {
		fprintf(stderr, "craft64 binfmt: verification failed: %s does not exist after registration\n",
				entry_file);
		return false;
	}
	bf_entry_info info;
	if (!parse_entry_file(entry_file, &info)) {
		fprintf(stderr, "craft64 binfmt: verification failed: unable to read %s\n", entry_file);
		return false;
	}
	const char *expect_magic = is_darwin ? k_macho_expect_magic : k_elf_expect_magic;
	const char *expect_mask = is_darwin ? k_macho_expect_mask : k_elf_expect_mask;
	const char *legacy_mask = is_darwin ? nullptr : k_elf_legacy_mask;

	if (strict && strcmp(info.state, "enabled") != 0) {
		fprintf(stderr, "craft64 binfmt: verification failed: %s state is \"%s\" (expected \"enabled\")\n",
				entry_name, info.state);
		return false;
	}
	if (expect_interp != nullptr && expect_interp[0] != '\0' &&
		strcmp(info.interpreter, expect_interp) != 0) {
		fprintf(stderr,
				"craft64 binfmt: verification failed: %s interpreter is \"%s\" (expected \"%s\")\n",
				entry_name, info.interpreter, expect_interp);
		return false;
	}
	if (strcmp(info.offset, "0") != 0) {
		fprintf(stderr, "craft64 binfmt: DANGER: %s offset is \"%s\" (expected \"0\")\n", entry_name,
				info.offset);
		return false;
	}
	if (strcmp(info.magic, expect_magic) != 0) {
		fprintf(stderr,
				"craft64 binfmt: DANGER: %s magic mismatch (got \"%s\", expected \"%s\"); "
				"unregister immediately with: printf -- \"-1\\n\" > %s\n",
				entry_name, info.magic, expect_magic, entry_file);
		return false;
	}
	if (strcmp(info.mask, expect_mask) == 0)
		return true;
	if (!strict && legacy_mask != nullptr && strcmp(info.mask, legacy_mask) == 0) {
		fprintf(stderr,
				"warning: entry %s uses legacy mask (%s); run \"sudo craft64 binfmt reload\" "
				"to upgrade to fail-closed mask\n",
				entry_name, info.mask);
		return true;
	}
	fprintf(stderr,
			"craft64 binfmt: DANGER: %s mask mismatch (got \"%s\", expected \"%s\"); "
			"unregister immediately with: printf -- \"-1\\n\" > %s\n",
			entry_name, info.mask, expect_mask, entry_file);
	return false;
}

static bool ensure_root(const bf_opts *o) {
	bool need_root = strcmp(o->binfmt_dir, "/proc/sys/fs/binfmt_misc") == 0;
	if (o->systemd && strcmp(o->systemd_dir, "/etc/binfmt.d") == 0)
		need_root = true;
	if (need_root && geteuid() != 0) {
		fprintf(stderr, "craft64 binfmt: root privileges required (re-run with sudo)\n");
		return false;
	}
	return true;
}

static void scan_competing_handlers(const bf_opts *o, const char *skip_name, bool disable) {
	DIR *d = opendir(o->binfmt_dir);
	if (d == nullptr)
		return;
	struct dirent *ent = nullptr;
	while ((ent = readdir(d)) != nullptr) {
		const char *base = ent->d_name;
		if (base[0] == '.' || strcmp(base, "register") == 0 || strcmp(base, "status") == 0 ||
			strcmp(base, skip_name) == 0 || strcmp(base, o->darwin_name) == 0)
			continue;
		char path[4200];
		if (!c64_format(path, sizeof(path), "%s/%s", o->binfmt_dir, base) || !is_regular_file(path))
			continue;
		bf_entry_info info;
		if (!parse_entry_file(path, &info))
			continue;
		if (strcmp(info.state, "enabled") != 0 || !is_competing_aarch64_magic(info.magic))
			continue;
		if (!disable) {
			fprintf(stderr, "warning: competing AArch64 handler active: %s\n", base);
			continue;
		}
		if (write_proc_file(path, "0\n")) {
			printf("craft64 binfmt: disabled competing handler %s\n", base);
			if (o->systemd && mkdir_p(o->systemd_dir)) {
				char mask_path[4200];
				if (c64_format(mask_path, sizeof(mask_path), "%s/%s.conf", o->systemd_dir, base)) {
					(void)unlink(mask_path);
					if (symlink("/dev/null", mask_path) == 0)
						printf("craft64 binfmt: masked %s -> /dev/null\n", mask_path);
				}
			}
		}
	}
	closedir(d);
}

static bool status_one_entry(const bf_opts *o, const char *entry_name, bool is_darwin) {
	char entry_file[4200];
	if (!c64_format(entry_file, sizeof(entry_file), "%s/%s", o->binfmt_dir, entry_name))
		return false;
	bool ok = true;
	if (is_regular_file(entry_file)) {
		printf("entry %s: registered\n", entry_name);
		FILE *f = fopen(entry_file, "r");
		if (f != nullptr) {
			char line[4200];
			while (fgets(line, sizeof(line), f) != nullptr)
				printf("  %s", line);
			fclose(f);
		}
		if (!verify_kernel_entry(o->binfmt_dir, entry_name, is_darwin, false, nullptr))
			ok = false;
		bf_entry_info info;
		if (parse_entry_file(entry_file, &info) && info.interpreter[0] != '\0') {
			if (access(info.interpreter, X_OK) == 0) {
				int lrc = check_elf_linkage(info.interpreter);
				if (lrc == 0)
					printf("  linkage: dynamic (host-only; register craft64-static for OCI containers)\n");
				else if (lrc == 1)
					printf("  linkage: static (container-ready)\n");
			}
			warn_deleted_procs(info.interpreter);
		}
	} else {
		printf("entry %s: not registered\n", entry_name);
		return false;
	}
	if (!is_darwin)
		scan_competing_handlers(o, entry_name, false);
	return ok;
}

static bool check_container_ready_impl(const char *binfmt_dir, const char *entry_name, bool is_darwin,
										bool quiet) {
	char status_file[4200];
	char entry_file[4200];
	if (!c64_format(status_file, sizeof(status_file), "%s/status", binfmt_dir) ||
		!c64_format(entry_file, sizeof(entry_file), "%s/%s", binfmt_dir, entry_name))
		return false;
	char global_state[64];
	global_state[0] = '\0';
	(void)read_first_line(status_file, global_state, sizeof(global_state));
	if (strcmp(global_state, "enabled") != 0) {
		if (!quiet) {
			fprintf(stderr,
					"craft64 binfmt: container check failed: binfmt_misc global status is \"%s\" "
					"(expected \"enabled\")\n",
					global_state);
		}
		return false;
	}
	if (!is_regular_file(entry_file)) {
		if (!quiet) {
			fprintf(stderr, "craft64 binfmt: container check failed: entry %s is not registered\n",
					entry_name);
		}
		return false;
	}
	bf_entry_info info;
	if (!parse_entry_file(entry_file, &info) || strcmp(info.state, "enabled") != 0) {
		if (!quiet) {
			fprintf(stderr, "craft64 binfmt: container check failed: entry %s is disabled\n",
					entry_name);
		}
		return false;
	}
	if (!verify_kernel_entry(binfmt_dir, entry_name, is_darwin, false, nullptr))
		return false;
	if (strchr(info.flags, 'F') == nullptr) {
		if (!quiet) {
			fprintf(stderr,
					"craft64 binfmt: container check failed: entry %s flags \"%s\" missing F "
					"(fix-binary)\n",
					entry_name, info.flags);
		}
		return false;
	}
	if (info.interpreter[0] == '\0' || access(info.interpreter, X_OK) != 0) {
		if (!quiet) {
			fprintf(stderr,
					"craft64 binfmt: container check failed: interpreter \"%s\" is missing or not "
					"executable\n",
					info.interpreter);
		}
		return false;
	}
	int lrc = check_elf_linkage(info.interpreter);
	if (lrc == 0) {
		if (!quiet) {
			fprintf(stderr,
					"craft64 binfmt: container check failed: interpreter %s is dynamically linked "
					"(PT_INTERP present); register craft64-static\n",
					info.interpreter);
		}
		return false;
	}
	if (lrc != 1) {
		if (!quiet) {
			fprintf(stderr,
					"craft64 binfmt: container check failed: interpreter %s is not a valid static "
					"ELF binary\n",
					info.interpreter);
		}
		return false;
	}
	return true;
}

bool c64_cli_binfmt_container_ready(void) {
	const char *dir = getenv("CRAFT64_BINFMT_PROC");
	if (dir == nullptr || dir[0] == '\0')
		dir = "/proc/sys/fs/binfmt_misc";
	return check_container_ready_impl(dir, "craft64-aarch64", false, true);
}

static bool register_one_entry(const bf_opts *o, const char *entry_name, bool is_darwin) {
	char reg_line[4600];
	char reg_with_nl[4604];
	char entry_file[4200];
	char register_file[4200];
	if (!format_reg_line(o, entry_name, is_darwin, reg_line, sizeof(reg_line)) ||
		!c64_format(reg_with_nl, sizeof(reg_with_nl), "%s\n", reg_line) ||
		!c64_format(entry_file, sizeof(entry_file), "%s/%s", o->binfmt_dir, entry_name) ||
		!c64_format(register_file, sizeof(register_file), "%s/register", o->binfmt_dir)) {
		fprintf(stderr, "craft64 binfmt: registration path or buffer overflow\n");
		return false;
	}
	if (is_regular_file(entry_file))
		(void)write_proc_file(entry_file, "-1\n");
	if (!write_proc_file(register_file, reg_with_nl)) {
		fprintf(stderr, "craft64 binfmt: failed to write %s: %s\n", register_file, strerror(errno));
		return false;
	}
	if (!verify_kernel_entry(o->binfmt_dir, entry_name, is_darwin, true, o->interpreter)) {
		if (access(entry_file, W_OK) == 0)
			(void)write_proc_file(entry_file, "-1\n");
		fprintf(stderr, "craft64 binfmt: rolled back invalid kernel binfmt_misc entry %s\n",
				entry_name);
		return false;
	}
	if (o->systemd) {
		if (!mkdir_p(o->systemd_dir)) {
			fprintf(stderr, "craft64 binfmt: failed to create %s: %s\n", o->systemd_dir,
					strerror(errno));
			return false;
		}
		char old_conf[4200];
		char tmp_conf[4260];
		char dst_conf[4200];
		char conf_text[5000];
		if (!c64_format(old_conf, sizeof(old_conf), "%s/%s.conf", o->systemd_dir, entry_name) ||
			!c64_format(tmp_conf, sizeof(tmp_conf), "%s/.zz-%s.conf.tmp.%" PRIuMAX, o->systemd_dir,
						entry_name, (uintmax_t)getpid()) ||
			!c64_format(dst_conf, sizeof(dst_conf), "%s/zz-%s.conf", o->systemd_dir, entry_name) ||
			!format_systemd_conf(o, entry_name, is_darwin, conf_text, sizeof(conf_text))) {
			fprintf(stderr, "craft64 binfmt: systemd config path overflow\n");
			return false;
		}
		(void)unlink(old_conf);
		if (!write_text_file(tmp_conf, conf_text) || chmod(tmp_conf, 0644) != 0 ||
			rename(tmp_conf, dst_conf) != 0) {
			(void)unlink(tmp_conf);
			fprintf(stderr, "craft64 binfmt: failed to install %s: %s\n", dst_conf, strerror(errno));
			return false;
		}
	}
	printf("craft64 binfmt: registered %s -> %s (flags=%s)\n", entry_name, o->interpreter, o->flags);
	return true;
}

static bool unregister_one_entry(const bf_opts *o, const char *entry_name) {
	char entry_file[4200];
	if (!c64_format(entry_file, sizeof(entry_file), "%s/%s", o->binfmt_dir, entry_name))
		return false;
	if (is_regular_file(entry_file)) {
		if (!write_proc_file(entry_file, "-1\n")) {
			fprintf(stderr, "craft64 binfmt: failed to unregister %s: %s\n", entry_name,
					strerror(errno));
			return false;
		}
		printf("craft64 binfmt: unregistered %s\n", entry_name);
	} else {
		printf("craft64 binfmt: %s was not registered\n", entry_name);
	}
	if (o->systemd) {
		char f1[4200];
		char f2[4200];
		if (c64_format(f1, sizeof(f1), "%s/zz-%s.conf", o->systemd_dir, entry_name) &&
			is_regular_file(f1) && unlink(f1) == 0)
			printf("craft64 binfmt: removed %s\n", f1);
		if (c64_format(f2, sizeof(f2), "%s/%s.conf", o->systemd_dir, entry_name) &&
			is_regular_file(f2) && unlink(f2) == 0)
			printf("craft64 binfmt: removed %s\n", f2);
	}
	return true;
}

static int cmd_print(bf_opts *o) {
	if (!validate_options(o))
		return 1;
	char line[4600];
	if (o->target == BF_TARGET_ELF || o->target == BF_TARGET_ALL) {
		if (!format_reg_line(o, o->name, false, line, sizeof(line)))
			return 1;
		printf("%s\n", line);
	}
	if (o->target == BF_TARGET_DARWIN || o->target == BF_TARGET_ALL) {
		const char *nm = o->target == BF_TARGET_ALL ? o->darwin_name : o->name;
		if (!format_reg_line(o, nm, true, line, sizeof(line)))
			return 1;
		printf("%s\n", line);
	}
	return 0;
}

static int cmd_systemd_conf(bf_opts *o) {
	if (!validate_options(o))
		return 1;
	char text[5000];
	if (o->target == BF_TARGET_ELF || o->target == BF_TARGET_ALL) {
		if (!format_systemd_conf(o, o->name, false, text, sizeof(text)))
			return 1;
		fputs(text, stdout);
	}
	if (o->target == BF_TARGET_ALL)
		putchar('\n');
	if (o->target == BF_TARGET_DARWIN || o->target == BF_TARGET_ALL) {
		const char *nm = o->target == BF_TARGET_ALL ? o->darwin_name : o->name;
		if (!format_systemd_conf(o, nm, true, text, sizeof(text)))
			return 1;
		fputs(text, stdout);
	}
	return 0;
}

static int cmd_status(bf_opts *o) {
	normalize_target_name(o);
	char status_file[4200];
	if (!is_directory(o->binfmt_dir) ||
		!c64_format(status_file, sizeof(status_file), "%s/status", o->binfmt_dir) ||
		access(status_file, F_OK) != 0) {
		printf("binfmt_misc: not mounted at %s\n", o->binfmt_dir);
		return 3;
	}
	char state[64];
	state[0] = '\0';
	(void)read_first_line(status_file, state, sizeof(state));
	printf("binfmt_misc: %s\n", state);

	int rc = 0;
	if (o->target == BF_TARGET_ELF || o->target == BF_TARGET_ALL) {
		if (!status_one_entry(o, o->name, false))
			rc = 1;
	}
	if (o->target == BF_TARGET_DARWIN || o->target == BF_TARGET_ALL) {
		const char *nm = o->target == BF_TARGET_ALL ? o->darwin_name : o->name;
		if (!status_one_entry(o, nm, true))
			rc = 1;
	}
	if (o->container_check) {
		bool is_darwin = o->target == BF_TARGET_DARWIN;
		if (!check_container_ready_impl(o->binfmt_dir, o->name, is_darwin, false))
			rc = 1;
	}
	return rc;
}

static int cmd_register(bf_opts *o) {
	if (!validate_options(o) || !ensure_root(o))
		return 1;
	if (access(o->interpreter, X_OK) != 0) {
		fprintf(stderr, "craft64 binfmt: interpreter is not executable: %s\n", o->interpreter);
		return 1;
	}
	if (o->is_static && check_elf_linkage(o->interpreter) == 0) {
		fprintf(stderr,
				"craft64 binfmt: interpreter is dynamically linked (PT_INTERP present): %s "
				"(build and install craft64-static for containers)\n",
				o->interpreter);
		return 1;
	}
	char reg_file[4200];
	if (!c64_format(reg_file, sizeof(reg_file), "%s/register", o->binfmt_dir))
		return 1;
	if (access(reg_file, F_OK) != 0) {
		if (!mkdir_p(o->binfmt_dir) || mount("none", o->binfmt_dir, "binfmt_misc", 0, nullptr) != 0) {
			fprintf(stderr, "craft64 binfmt: failed to mount binfmt_misc at %s: %s\n", o->binfmt_dir,
					strerror(errno));
			return 1;
		}
	}
	int rc = 0;
	if (o->target == BF_TARGET_ELF || o->target == BF_TARGET_ALL) {
		if (!register_one_entry(o, o->name, false))
			return 1;
	}
	if (o->target == BF_TARGET_DARWIN || o->target == BF_TARGET_ALL) {
		const char *nm = o->target == BF_TARGET_ALL ? o->darwin_name : o->name;
		if (!register_one_entry(o, nm, true))
			return 1;
	}
	if (o->disable_competing && o->target != BF_TARGET_DARWIN)
		scan_competing_handlers(o, o->name, true);
	warn_deleted_procs(o->interpreter);
	return rc;
}

static int cmd_reload(bf_opts *o) {
	if (!ensure_root(o))
		return 1;
	normalize_target_name(o);
	char entry_file[4200];
	if (c64_format(entry_file, sizeof(entry_file), "%s/%s", o->binfmt_dir, o->name) &&
		is_regular_file(entry_file)) {
		bf_entry_info info;
		if (parse_entry_file(entry_file, &info)) {
			if (o->interpreter[0] == '\0' && info.interpreter[0] != '\0')
				(void)copy_str(o->interpreter, sizeof(o->interpreter), info.interpreter);
			if (!o->flags_explicit && info.flags[0] != '\0')
				(void)copy_str(o->flags, sizeof(o->flags), info.flags);
		}
	}
	char conf_path[4200];
	if (!o->systemd &&
		c64_format(conf_path, sizeof(conf_path), "%s/zz-%s.conf", o->systemd_dir, o->name) &&
		is_regular_file(conf_path))
		o->systemd = true;
	return cmd_register(o);
}

static int cmd_unregister(bf_opts *o) {
	if (!ensure_root(o))
		return 1;
	normalize_target_name(o);
	int rc = 0;
	if (o->target == BF_TARGET_ELF || o->target == BF_TARGET_ALL) {
		if (!unregister_one_entry(o, o->name))
			rc = 1;
	}
	if (o->target == BF_TARGET_DARWIN || o->target == BF_TARGET_ALL) {
		const char *nm = o->target == BF_TARGET_ALL ? o->darwin_name : o->name;
		if (!unregister_one_entry(o, nm))
			rc = 1;
	}
	return rc;
}

static int cmd_verify(int argc, char **argv) {
	if (argc < 1 || argv[0] == nullptr || argv[0][0] == '\0') {
		fprintf(stderr, "craft64 binfmt: verify requires an AArch64 ELF path\n");
		return 1;
	}
	if (access(argv[0], X_OK) != 0) {
		fprintf(stderr, "craft64 binfmt: target is not executable: %s\n", argv[0]);
		return 1;
	}
	(void)execv(argv[0], argv);
	fprintf(stderr, "craft64 binfmt: failed to exec '%s': %s\n", argv[0], strerror(errno));
	return 1;
}

int c64_cli_cmd_binfmt(int argc, char **argv, const char *self_exe) {
	if (argc < 2 || argv[1] == nullptr) {
		bf_usage(stderr);
		return 2;
	}
	const char *cmd = argv[1];
	if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
		bf_usage(stdout);
		return 0;
	}
	if (strcmp(cmd, "verify") == 0)
		return cmd_verify(argc - 2, argv + 2);

	bf_opts o;
	memset(&o, 0, sizeof(o));
	(void)copy_str(o.name, sizeof(o.name), "craft64-aarch64");
	(void)copy_str(o.darwin_name, sizeof(o.darwin_name), "craft64-macho-arm64");
	(void)copy_str(o.flags, sizeof(o.flags), "POCF");
	const char *env_proc = getenv("CRAFT64_BINFMT_PROC");
	(void)copy_str(o.binfmt_dir, sizeof(o.binfmt_dir),
				(env_proc != nullptr && env_proc[0] != '\0') ? env_proc : "/proc/sys/fs/binfmt_misc");
	const char *env_sysd = getenv("CRAFT64_BINFMT_D");
	(void)copy_str(o.systemd_dir, sizeof(o.systemd_dir),
				(env_sysd != nullptr && env_sysd[0] != '\0') ? env_sysd : "/etc/binfmt.d");
	o.self_exe = self_exe;

	for (int i = 2; i < argc; ++i) {
		const char *arg = argv[i];
		if (strcmp(arg, "--interpreter") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "craft64 binfmt: missing argument for --interpreter\n");
				return 1;
			}
			if (!copy_str(o.interpreter, sizeof(o.interpreter), argv[++i])) {
				fprintf(stderr, "craft64 binfmt: interpreter path too long\n");
				return 1;
			}
		} else if (strcmp(arg, "--static") == 0) {
			o.is_static = true;
		} else if (strcmp(arg, "--container") == 0) {
			o.container_check = true;
		} else if (strcmp(arg, "--darwin") == 0) {
			o.target = BF_TARGET_DARWIN;
		} else if (strcmp(arg, "--all") == 0) {
			o.target = BF_TARGET_ALL;
		} else if (strcmp(arg, "--flags") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "craft64 binfmt: missing argument for --flags\n");
				return 1;
			}
			if (!copy_str(o.flags, sizeof(o.flags), argv[++i])) {
				fprintf(stderr, "craft64 binfmt: invalid binfmt_misc flags (too long)\n");
				return 1;
			}
			o.flags_explicit = true;
		} else if (strcmp(arg, "--name") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "craft64 binfmt: missing argument for --name\n");
				return 1;
			}
			if (!copy_str(o.name, sizeof(o.name), argv[++i])) {
				fprintf(stderr, "craft64 binfmt: registration name too long\n");
				return 1;
			}
			o.name_explicit = true;
		} else if (strcmp(arg, "--systemd") == 0) {
			o.systemd = true;
		} else if (strcmp(arg, "--disable-competing") == 0) {
			o.disable_competing = true;
		} else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
			bf_usage(stdout);
			return 0;
		} else {
			fprintf(stderr, "craft64 binfmt: unknown option: %s\n", arg);
			return 1;
		}
	}

	if (strcmp(cmd, "print") == 0)
		return cmd_print(&o);
	if (strcmp(cmd, "systemd-conf") == 0)
		return cmd_systemd_conf(&o);
	if (strcmp(cmd, "status") == 0)
		return cmd_status(&o);
	if (strcmp(cmd, "register") == 0)
		return cmd_register(&o);
	if (strcmp(cmd, "reload") == 0)
		return cmd_reload(&o);
	if (strcmp(cmd, "unregister") == 0)
		return cmd_unregister(&o);
	fprintf(stderr, "craft64 binfmt: unknown command: %s\n", cmd);
	return 1;
}
