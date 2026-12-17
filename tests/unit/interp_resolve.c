#define _GNU_SOURCE
#include "test.h"
#include "core/base/endian.h"
#include "craft64/loader.h"
#include "os/linux/desktop/exec_internal.h"
#include "os/linux/desktop/internal.h"
#include "os/linux/personality.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint32_t movz_u16(unsigned rd, uint16_t imm) {
	return 0xd2800000u | ((uint32_t)imm << 5) | rd;
}

static void write_file_bytes(const char *path, const void *data, size_t size, mode_t mode) {
	int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
	C64_REQUIRE(fd >= 0);
	if (size > 0)
		C64_REQUIRE(write(fd, data, size) == (ssize_t)size);
	close(fd);
}

static void build_exit_interp_elf(uint8_t out[256], uint16_t exit_code) {
	memset(out, 0, 256);
	c64_test_elf_header(out, 3, 192, 1); /* ET_DYN */
	c64_test_phdr(out + 64, 1, 5, 0, 0, 256, 256, 4096);
	c64_store_le32(out + 192, movz_u16(0, exit_code));
	c64_store_le32(out + 196, movz_u16(8, 94)); /* __NR_exit_group */
	c64_store_le32(out + 200, 0xd4000001u); /* svc #0 */
}

static void build_main_with_interp_elf(uint8_t out[512], const char *interp_path) {
	size_t ilen = strlen(interp_path) + 1u;
	C64_REQUIRE(192u + ilen <= 512u);
	memset(out, 0, 512);
	c64_test_elf_header(out, 2, 0x400100, 2); /* ET_EXEC */
	c64_test_phdr(out + 64, 1, 5, 0, 0x400000, 512, 512, 4096);
	c64_test_phdr(out + 120, 3, 4, 192, 0x4000c0, ilen, ilen, 1); /* PT_INTERP */
	memcpy(out + 192, interp_path, ilen);
}

static void path_predicates(void) {
	c64_test_begin("guest overlay and system path predicates handle slashes, dots, fonts and never fold dotdot");
	/* Overlay paths */
	C64_CHECK(c64_path_is_guest_overlay("/lib/ld-linux-aarch64.so.1", true));
	C64_CHECK(c64_path_is_guest_overlay("/lib64/ld-linux-aarch64.so.1", true));
	C64_CHECK(c64_path_is_guest_overlay("/usr//lib/aarch64-linux-gnu/libc.so.6", true));
	C64_CHECK(c64_path_is_guest_overlay("/usr/./lib/ld.so", true));
	C64_CHECK(c64_path_is_guest_overlay("/etc/ld.so.cache", false));
	C64_CHECK(c64_path_is_guest_overlay("/etc/ld.so.preload", false));
	C64_CHECK(c64_path_is_guest_overlay("/etc/ssl/certs/ca.pem", true));
	C64_CHECK(!c64_path_is_guest_overlay("/system/bin/linker64", true));
	C64_CHECK(!c64_path_is_guest_overlay("/apex/com.android.runtime/bin/linker64", true));
	/* Exclusions from overlay */
	C64_CHECK(!c64_path_is_guest_overlay("/usr/share/fonts/foo.ttf", true));
	C64_CHECK(!c64_path_is_guest_overlay("/usr/share/./fonts/foo.ttf", true));
	C64_CHECK(!c64_path_is_guest_overlay("/usr/share/fontconfig/conf.avail", true));
	C64_CHECK(!c64_path_is_guest_overlay("/etc/fonts/fonts.conf", true));
	C64_CHECK(!c64_path_is_guest_overlay("/etc/passwd", true));
	C64_CHECK(!c64_path_is_guest_overlay("/home/user/.brew/lib/ld.so", true));
	C64_CHECK(!c64_path_is_guest_overlay("/tmp/foo", true));
	C64_CHECK(!c64_path_is_guest_overlay("/usr/local/lib/libfoo.so", true));
	C64_CHECK(!c64_path_is_guest_overlay("relative/lib/ld.so", true));

	/* System paths: guest_overlay(path, false) plus Android /system and /apex */
	C64_CHECK(c64_path_is_guest_system("/lib/ld-linux-aarch64.so.1"));
	C64_CHECK(c64_path_is_guest_system("/lib64/ld-linux-aarch64.so.1"));
	C64_CHECK(c64_path_is_guest_system("/usr/lib/ld-linux-aarch64.so.1"));
	C64_CHECK(c64_path_is_guest_system("/usr//lib/./ld.so"));
	C64_CHECK(c64_path_is_guest_system("/usr/libexec/ld.so"));
	C64_CHECK(c64_path_is_guest_system("/etc/ld.so.cache"));
	C64_CHECK(c64_path_is_guest_system("/system/bin/linker64"));
	C64_CHECK(c64_path_is_guest_system("/apex/com.android.runtime/bin/linker64"));
	C64_CHECK(!c64_path_is_guest_system("/usr/share/fonts/foo.ttf"));
	C64_CHECK(!c64_path_is_guest_system("/bin/sh"));
	C64_CHECK(!c64_path_is_guest_system("/usr/bin/env"));
	C64_CHECK(!c64_path_is_guest_system("/etc/passwd"));
	C64_CHECK(!c64_path_is_guest_system("/home/user/lib/ld.so"));
	/* Must NOT string-fold '..' in predicates. */
	C64_CHECK(!c64_path_is_guest_system("/home/../lib/ld-linux-aarch64.so.1"));
	C64_CHECK(!c64_path_is_guest_system("/usr/local/../lib/ld-linux-aarch64.so.1"));
	C64_CHECK(!c64_path_is_guest_system("/usr/../lib/ld-linux-aarch64.so.1"));
}

static void cross_root_interp_and_conflicts(void) {
	c64_test_begin("c64_root_open_interp handles host->rootfs symlink, conflict, intermediate dir, dotdot and no host fallback");
	char dir[] = "/tmp/craft64-ires-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);

	char root_dir[192], root_lib[224], root_usr[224], root_usrlib[256];
	char root_ld[288], root_usr_ld[288];
	char brew[192], brew_lib[224], brew_ld[256], brew_sysdir[256], brew_missing[256];
	char host_conflict_dir[256], host_conflict_file[288];
	char root_conflict_dir[256], root_conflict_file[288];
	C64_REQUIRE(snprintf(root_dir, sizeof(root_dir), "%s/rootfs", dir) > 0);
	C64_REQUIRE(snprintf(root_lib, sizeof(root_lib), "%s/lib", root_dir) > 0);
	C64_REQUIRE(snprintf(root_usr, sizeof(root_usr), "%s/usr", root_dir) > 0);
	C64_REQUIRE(snprintf(root_usrlib, sizeof(root_usrlib), "%s/usr/lib", root_dir) > 0);
	C64_REQUIRE(snprintf(root_ld, sizeof(root_ld), "%s/lib/ld-linux-aarch64.so.1", root_dir) > 0);
	C64_REQUIRE(snprintf(root_usr_ld, sizeof(root_usr_ld), "%s/usr/lib/ld-custom.so", root_dir) > 0);
	C64_REQUIRE(snprintf(brew, sizeof(brew), "%s/brew", dir) > 0);
	C64_REQUIRE(snprintf(brew_lib, sizeof(brew_lib), "%s/brew/lib", dir) > 0);
	C64_REQUIRE(snprintf(brew_ld, sizeof(brew_ld), "%s/brew/lib/ld.so", dir) > 0);
	C64_REQUIRE(snprintf(brew_sysdir, sizeof(brew_sysdir), "%s/brew/syslib", dir) > 0);
	C64_REQUIRE(snprintf(brew_missing, sizeof(brew_missing), "%s/brew/missing.so", dir) > 0);
	C64_REQUIRE(snprintf(host_conflict_dir, sizeof(host_conflict_dir), "%s/conflict", dir) > 0);
	C64_REQUIRE(snprintf(host_conflict_file, sizeof(host_conflict_file), "%s/conflict/ld.so", dir) > 0);
	C64_REQUIRE(snprintf(root_conflict_dir, sizeof(root_conflict_dir), "%s%s", root_dir, host_conflict_dir) > 0);
	C64_REQUIRE(snprintf(root_conflict_file, sizeof(root_conflict_file), "%s%s", root_dir, host_conflict_file) > 0);

	C64_REQUIRE(mkdir(root_dir, 0700) == 0 && mkdir(root_lib, 0700) == 0 &&
				mkdir(root_usr, 0700) == 0 && mkdir(root_usrlib, 0700) == 0);
	C64_REQUIRE(mkdir(brew, 0700) == 0 && mkdir(brew_lib, 0700) == 0);
	C64_REQUIRE(mkdir(host_conflict_dir, 0700) == 0);

	/* Create nested tmp dir inside rootfs to test same-path conflict. */
	char rtmp[224], rsub[256];
	C64_REQUIRE(snprintf(rtmp, sizeof(rtmp), "%s/tmp", root_dir) > 0);
	C64_REQUIRE(snprintf(rsub, sizeof(rsub), "%s%s", root_dir, dir) > 0);
	C64_REQUIRE(mkdir(rtmp, 0700) == 0 && mkdir(rsub, 0700) == 0 && mkdir(root_conflict_dir, 0700) == 0);

	write_file_bytes(root_ld, "ROOTFS_LD", 9, 0700);
	write_file_bytes(root_usr_ld, "ROOTFS_USRLD", 12, 0700);
	write_file_bytes(host_conflict_file, "HOST_CONFLICT", 13, 0700);
	write_file_bytes(root_conflict_file, "ROOT_CONFLICT", 13, 0700);

	C64_REQUIRE(symlink("/lib/ld-linux-aarch64.so.1", brew_ld) == 0);
	C64_REQUIRE(symlink("/usr/lib", brew_sysdir) == 0);
	C64_REQUIRE(symlink("/lib/nonexistent-guest-ld.so", brew_missing) == 0);

	int root_fd = c64_root_open(root_dir);
	C64_REQUIRE(root_fd >= 0);

	/* 1. Homebrew host symlink -> guest /lib/ld-linux-aarch64.so.1 */
	c64_interp_open_result res;
	C64_REQUIRE(c64_root_open_interp(root_fd, brew_ld, true, false, &res) == 0);
	C64_CHECK(res.fd >= 0 && !res.from_host && res.links_used == 1);
	char buf[32] = {0};
	C64_CHECK(read(res.fd, buf, sizeof(buf) - 1) == 9 && strcmp(buf, "ROOTFS_LD") == 0);
	close(res.fd);

	/* Sandbox (allow_host == false) must reject host symlink cleanly. */
	C64_CHECK(c64_root_open_interp(root_fd, brew_ld, false, false, &res) == -1 && errno == ENOENT);

	/* 2. Same-path conflict: both rootfs and host have file -> rootfs MUST win (verify dev/ino). */
	struct stat st_root_conf, st_got;
	C64_REQUIRE(stat(root_conflict_file, &st_root_conf) == 0);
	C64_REQUIRE(c64_root_open_interp(root_fd, host_conflict_file, true, false, &res) == 0);
	C64_CHECK(res.fd >= 0 && !res.from_host);
	C64_CHECK(fstat(res.fd, &st_got) == 0 && st_got.st_dev == st_root_conf.st_dev &&
				st_got.st_ino == st_root_conf.st_ino);
	memset(buf, 0, sizeof(buf));
	C64_CHECK(read(res.fd, buf, sizeof(buf) - 1) == 13 && strcmp(buf, "ROOT_CONFLICT") == 0);
	close(res.fd);

	/* 3. Intermediate dir symlink: $TMP/brew/syslib/ld-custom.so -> /usr/lib/ld-custom.so in rootfs. */
	char via_sysdir[320];
	C64_REQUIRE(snprintf(via_sysdir, sizeof(via_sysdir), "%s/ld-custom.so", brew_sysdir) > 0);
	C64_REQUIRE(c64_root_open_interp(root_fd, via_sysdir, true, false, &res) == 0);
	C64_CHECK(res.fd >= 0 && !res.from_host && res.links_used == 1);
	memset(buf, 0, sizeof(buf));
	C64_CHECK(read(res.fd, buf, sizeof(buf) - 1) == 12 && strcmp(buf, "ROOTFS_USRLD") == 0);
	close(res.fd);

	/* 4. Missing guest target via host symlink -> ENOENT, never falls back to host. */
	C64_CHECK(c64_root_open_interp(root_fd, brew_missing, true, false, &res) == -1 && errno == ENOENT);

	/* 5. Parent symlink + '..' pop-back re-evaluation:
		/tmp/<dir>/brew/lib/../../../.. -> root -> /lib/ld-linux-aarch64.so.1. */
	char dotdot_to_guest[320];
	C64_REQUIRE(snprintf(dotdot_to_guest, sizeof(dotdot_to_guest),
						"%s/../../../../lib/ld-linux-aarch64.so.1", brew_lib) > 0);
	C64_REQUIRE(c64_root_open_interp(root_fd, dotdot_to_guest, true, false, &res) == 0);
	C64_CHECK(res.fd >= 0 && !res.from_host);
	memset(buf, 0, sizeof(buf));
	C64_CHECK(read(res.fd, buf, sizeof(buf) - 1) == 9 && strcmp(buf, "ROOTFS_LD") == 0);
	close(res.fd);

	/* Also verify /usr/local/../lib/ld-linux-aarch64.so.1 (if /usr/local exists on host)
		or /tmp/../lib/ld-linux-aarch64.so.1 triggers prefer_guest on pop-back. */
	C64_REQUIRE(c64_root_open_interp(root_fd, "/tmp/../lib/ld-linux-aarch64.so.1", true, false, &res) == 0);
	C64_CHECK(res.fd >= 0 && !res.from_host);
	memset(buf, 0, sizeof(buf));
	C64_CHECK(read(res.fd, buf, sizeof(buf) - 1) == 9 && strcmp(buf, "ROOTFS_LD") == 0);
	close(res.fd);

	/* 6. Parent symlink + '..' staying on host: $TMP/brew/link_to_lib/../lib/ld.so -> guest /lib/ld... */
	char link_to_lib[256], via_dotdot_sym[320];
	C64_REQUIRE(snprintf(link_to_lib, sizeof(link_to_lib), "%s/link_to_lib", brew) > 0);
	C64_REQUIRE(symlink("lib", link_to_lib) == 0);
	C64_REQUIRE(snprintf(via_dotdot_sym, sizeof(via_dotdot_sym), "%s/../lib/ld.so", link_to_lib) > 0);
	C64_REQUIRE(c64_root_open_interp(root_fd, via_dotdot_sym, true, false, &res) == 0);
	C64_CHECK(res.fd >= 0 && !res.from_host && res.links_used == 2);
	close(res.fd);

	close(root_fd);
	(void)unlink(link_to_lib);
	(void)unlink(brew_missing);
	(void)unlink(brew_sysdir);
	(void)unlink(brew_ld);
	(void)rmdir(brew_lib);
	(void)rmdir(brew);
	(void)unlink(host_conflict_file);
	(void)rmdir(host_conflict_dir);
	(void)unlink(root_conflict_file);
	(void)rmdir(root_conflict_dir);
	(void)rmdir(rsub);
	(void)rmdir(rtmp);
	(void)unlink(root_usr_ld);
	(void)rmdir(root_usrlib);
	(void)rmdir(root_usr);
	(void)unlink(root_ld);
	(void)rmdir(root_lib);
	(void)rmdir(root_dir);
	(void)rmdir(dir);
}

static void shared_symlink_hop_budget(void) {
	c64_test_begin("39/40/41-hop symlink chains and 20+20 vs 20+21 cross-root shared 40-hop budget");
	char dir[] = "/tmp/craft64-hops-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);

	char root_dir[192], root_lib[224], host_dir[192];
	C64_REQUIRE(snprintf(root_dir, sizeof(root_dir), "%s/rootfs", dir) > 0);
	C64_REQUIRE(snprintf(root_lib, sizeof(root_lib), "%s/lib", root_dir) > 0);
	C64_REQUIRE(snprintf(host_dir, sizeof(host_dir), "%s/host", dir) > 0);
	C64_REQUIRE(mkdir(root_dir, 0700) == 0 && mkdir(root_lib, 0700) == 0 && mkdir(host_dir, 0700) == 0);

	char target[256];
	C64_REQUIRE(snprintf(target, sizeof(target), "%s/target", host_dir) > 0);
	write_file_bytes(target, "HOST_TARGET", 11, 0700);

	/* Host chain: h0 -> target, h1 -> h0, ..., h40 -> h39 (h38 = 39 hops, h39 = 40 hops, h40 = 41 hops). */
	char p_cur[256], p_prev[256];
	for (unsigned i = 0; i <= 40; ++i) {
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/h%u", host_dir, i) > 0);
		if (i == 0)
			C64_REQUIRE(symlink("target", p_cur) == 0);
		else {
			C64_REQUIRE(snprintf(p_prev, sizeof(p_prev), "h%u", i - 1u) > 0);
			C64_REQUIRE(symlink(p_prev, p_cur) == 0);
		}
	}

	/* Guest chain inside rootfs/lib: g0 -> real, g1 -> g0, ..., g20 -> g19 (21 hops from g20). */
	char g_real[256];
	C64_REQUIRE(snprintf(g_real, sizeof(g_real), "%s/real", root_lib) > 0);
	write_file_bytes(g_real, "GUEST_TARGET", 12, 0700);
	for (unsigned i = 0; i <= 20; ++i) {
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/g%u", root_lib, i) > 0);
		if (i == 0)
			C64_REQUIRE(symlink("real", p_cur) == 0);
		else {
			C64_REQUIRE(snprintf(p_prev, sizeof(p_prev), "g%u", i - 1u) > 0);
			C64_REQUIRE(symlink(p_prev, p_cur) == 0);
		}
	}

	/* Cross-root host chains of 20 hops into guest g19 (20+20=40) and g20 (20+21=41). */
	char x_ok_base[256], x_over_base[256];
	C64_REQUIRE(snprintf(x_ok_base, sizeof(x_ok_base), "%s/xok0", host_dir) > 0);
	C64_REQUIRE(snprintf(x_over_base, sizeof(x_over_base), "%s/xov0", host_dir) > 0);
	C64_REQUIRE(symlink("/lib/g19", x_ok_base) == 0);
	C64_REQUIRE(symlink("/lib/g20", x_over_base) == 0);
	for (unsigned i = 1; i < 20; ++i) {
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/xok%u", host_dir, i) > 0);
		C64_REQUIRE(snprintf(p_prev, sizeof(p_prev), "xok%u", i - 1u) > 0);
		C64_REQUIRE(symlink(p_prev, p_cur) == 0);
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/xov%u", host_dir, i) > 0);
		C64_REQUIRE(snprintf(p_prev, sizeof(p_prev), "xov%u", i - 1u) > 0);
		C64_REQUIRE(symlink(p_prev, p_cur) == 0);
	}

	int root_fd = c64_root_open(root_dir);
	C64_REQUIRE(root_fd >= 0);
	c64_interp_open_result res;

	/* 39 hops */
	C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/h38", host_dir) > 0);
	C64_REQUIRE(c64_root_open_interp(root_fd, p_cur, true, false, &res) == 0);
	C64_CHECK(res.from_host && res.links_used == 39);
	close(res.fd);

	/* 40 hops */
	C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/h39", host_dir) > 0);
	C64_REQUIRE(c64_root_open_interp(root_fd, p_cur, true, false, &res) == 0);
	C64_CHECK(res.from_host && res.links_used == 40);
	close(res.fd);

	/* 41 hops -> ELOOP */
	C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/h40", host_dir) > 0);
	C64_CHECK(c64_root_open_interp(root_fd, p_cur, true, false, &res) == -1 && errno == ELOOP);

	/* 20 host hops + 20 guest hops == 40 hops -> succeeds */
	C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/xok19", host_dir) > 0);
	C64_REQUIRE(c64_root_open_interp(root_fd, p_cur, true, false, &res) == 0);
	C64_CHECK(!res.from_host && res.links_used == 40);
	close(res.fd);

	/* 20 host hops + 21 guest hops == 41 hops -> ELOOP */
	C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/xov19", host_dir) > 0);
	C64_CHECK(c64_root_open_interp(root_fd, p_cur, true, false, &res) == -1 && errno == ELOOP);

	close(root_fd);
	for (unsigned i = 0; i <= 40; ++i) {
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/h%u", host_dir, i) > 0);
		(void)unlink(p_cur);
	}
	for (unsigned i = 0; i < 20; ++i) {
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/xok%u", host_dir, i) > 0);
		(void)unlink(p_cur);
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/xov%u", host_dir, i) > 0);
		(void)unlink(p_cur);
	}
	for (unsigned i = 0; i <= 20; ++i) {
		C64_REQUIRE(snprintf(p_cur, sizeof(p_cur), "%s/g%u", root_lib, i) > 0);
		(void)unlink(p_cur);
	}
	(void)unlink(target);
	(void)rmdir(host_dir);
	(void)unlink(g_real);
	(void)rmdir(root_lib);
	(void)rmdir(root_dir);
	(void)rmdir(dir);
}

static void interp_error_semantics_and_permissions(void) {
	c64_test_begin("c64_root_open_interp handles dir, FIFO, dangling, trailing slash, long path and 0111/0000 dirs");
	char dir[] = "/tmp/craft64-ierr-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);

	char root_dir[192], sub_dir[224], fifo_p[224], reg_p[224], dang_p[224], trail_p[256];
	char xonly_dir[224], xonly_file[256], none_dir[224], none_dotdot[256], noperm_file[224];
	C64_REQUIRE(snprintf(root_dir, sizeof(root_dir), "%s/rootfs", dir) > 0);
	C64_REQUIRE(snprintf(sub_dir, sizeof(sub_dir), "%s/sub", dir) > 0);
	C64_REQUIRE(snprintf(fifo_p, sizeof(fifo_p), "%s/pipe", dir) > 0);
	C64_REQUIRE(snprintf(reg_p, sizeof(reg_p), "%s/reg", dir) > 0);
	C64_REQUIRE(snprintf(dang_p, sizeof(dang_p), "%s/dangling", dir) > 0);
	C64_REQUIRE(snprintf(trail_p, sizeof(trail_p), "%s/reg/", dir) > 0);
	C64_REQUIRE(snprintf(xonly_dir, sizeof(xonly_dir), "%s/xonly", dir) > 0);
	C64_REQUIRE(snprintf(xonly_file, sizeof(xonly_file), "%s/xonly/ld.so", dir) > 0);
	C64_REQUIRE(snprintf(none_dir, sizeof(none_dir), "%s/none", dir) > 0);
	C64_REQUIRE(snprintf(none_dotdot, sizeof(none_dotdot), "%s/none/../reg", dir) > 0);
	C64_REQUIRE(snprintf(noperm_file, sizeof(noperm_file), "%s/noperm", dir) > 0);

	C64_REQUIRE(mkdir(root_dir, 0700) == 0 && mkdir(sub_dir, 0700) == 0 &&
				mkdir(xonly_dir, 0700) == 0 && mkdir(none_dir, 0700) == 0);
	C64_REQUIRE(mkfifo(fifo_p, 0600) == 0);
	write_file_bytes(reg_p, "REG", 3, 0700);
	write_file_bytes(xonly_file, "XONLY", 5, 0700);
	write_file_bytes(noperm_file, "SECRET", 6, 0000);
	C64_REQUIRE(symlink("no-such-target", dang_p) == 0);
	C64_REQUIRE(chmod(xonly_dir, 0111) == 0);
	C64_REQUIRE(chmod(none_dir, 0000) == 0);

	int root_fd = c64_root_open(root_dir);
	C64_REQUIRE(root_fd >= 0);
	c64_interp_open_result res;

	/* Directory -> EISDIR */
	C64_CHECK(c64_root_open_interp(root_fd, sub_dir, true, false, &res) == -1 && errno == EISDIR);

	/* FIFO -> EACCES without blocking */
	C64_CHECK(c64_root_open_interp(root_fd, fifo_p, true, false, &res) == -1 && errno == EACCES);

	/* Dangling relative symlink -> ENOENT */
	C64_CHECK(c64_root_open_interp(root_fd, dang_p, true, false, &res) == -1 && errno == ENOENT);

	/* Trailing slash on regular file -> ENOTDIR */
	C64_CHECK(c64_root_open_interp(root_fd, trail_p, true, false, &res) == -1 && errno == ENOTDIR);

	/* Overlong path (>= C64_PATH_LIMIT) -> ENAMETOOLONG */
	char overlong[C64_PATH_LIMIT + 8];
	memset(overlong, 'a', sizeof(overlong) - 1);
	overlong[0] = '/';
	overlong[sizeof(overlong) - 1] = '\0';
	C64_CHECK(c64_root_open_interp(root_fd, overlong, true, false, &res) == -1 && errno == ENAMETOOLONG);

	/* Execute-only (0111) intermediate dir succeeds via O_PATH! */
	C64_REQUIRE(c64_root_open_interp(root_fd, xonly_file, true, false, &res) == 0);
	C64_CHECK(res.fd >= 0 && res.from_host);
	close(res.fd);

	/* Non-root permission checks: 0000 dir + '..' and 0000 file must return EACCES. */
	if (geteuid() != 0) {
		C64_CHECK(c64_root_open_interp(root_fd, none_dotdot, true, false, &res) == -1 && errno == EACCES);
		C64_CHECK(c64_root_open_interp(root_fd, noperm_file, true, false, &res) == -1 && errno == EACCES);
	}

	close(root_fd);
	(void)chmod(xonly_dir, 0700);
	(void)chmod(none_dir, 0700);
	(void)chmod(noperm_file, 0600);
	(void)unlink(noperm_file);
	(void)unlink(xonly_file);
	(void)rmdir(xonly_dir);
	(void)rmdir(none_dir);
	(void)unlink(dang_p);
	(void)unlink(reg_p);
	(void)unlink(fifo_p);
	(void)rmdir(sub_dir);
	(void)rmdir(root_dir);
	(void)rmdir(dir);
}

static void end_to_end_dynamic_elf_and_desktop_exec_cache(void) {
	c64_test_begin("end-to-end dynamic AArch64 ELF initial load and desktop execve cache via Homebrew host symlink");
	char dir[] = "/tmp/craft64-e2e-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);

	char root_dir[192], root_lib[224], root_ld[256];
	char brew[192], brew_bin[224], brew_lib[224], brew_ld[256], prog[256];
	C64_REQUIRE(snprintf(root_dir, sizeof(root_dir), "%s/rootfs", dir) > 0);
	C64_REQUIRE(snprintf(root_lib, sizeof(root_lib), "%s/lib", root_dir) > 0);
	C64_REQUIRE(snprintf(root_ld, sizeof(root_ld), "%s/lib/ld-linux-aarch64.so.1", root_dir) > 0);
	C64_REQUIRE(snprintf(brew, sizeof(brew), "%s/brew", dir) > 0);
	C64_REQUIRE(snprintf(brew_bin, sizeof(brew_bin), "%s/brew/bin", dir) > 0);
	C64_REQUIRE(snprintf(brew_lib, sizeof(brew_lib), "%s/brew/lib", dir) > 0);
	C64_REQUIRE(snprintf(brew_ld, sizeof(brew_ld), "%s/brew/lib/ld.so", dir) > 0);
	C64_REQUIRE(snprintf(prog, sizeof(prog), "%s/brew/bin/herdr", dir) > 0);

	C64_REQUIRE(mkdir(root_dir, 0700) == 0 && mkdir(root_lib, 0700) == 0);
	C64_REQUIRE(mkdir(brew, 0700) == 0 && mkdir(brew_bin, 0700) == 0 && mkdir(brew_lib, 0700) == 0);

	uint8_t interp_elf[256], main_elf[512];
	build_exit_interp_elf(interp_elf, 37);
	write_file_bytes(root_ld, interp_elf, sizeof(interp_elf), 0700);
	C64_REQUIRE(symlink("/lib/ld-linux-aarch64.so.1", brew_ld) == 0);
	build_main_with_interp_elf(main_elf, brew_ld);
	write_file_bytes(prog, main_elf, sizeof(main_elf), 0700);

	char *argv[] = {prog};
	c64_image_config image = {.program = prog, .rootfs = root_dir, .argv = argv, .argc = 1};
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_INTERP;
	cfg.cache_mode = C64_CACHE_OFF;

	/* 1. Sandbox mode (desktop == false): MUST reject host symlink interpreter. */
	c64_loader *loader = nullptr;
	C64_CHECK(c64_loader_prepare(&image, &cfg, &loader) == C64_ERR_NOT_FOUND && loader == nullptr);

	/* 2. Desktop mode (desktop == true): resolves host symlink -> rootfs interpreter and exits 37. */
	cfg.desktop = true;
	C64_REQUIRE(c64_loader_prepare(&image, &cfg, &loader) == C64_OK);
	c64_run_report *report = nullptr;
	C64_REQUIRE(c64_loader_run(loader, &report) == C64_OK);
	C64_CHECK(c64_run_report_view(report).kind == C64_EXIT_PROCESS &&
				c64_run_report_view(report).process_status == 37);
	c64_run_report_destroy(report);
	c64_loader_destroy(loader);

	/* 3. Desktop in-process execve cached interpreter loader resolves the same host symlink! */
	int root_fd = c64_root_open(root_dir);
	C64_REQUIRE(root_fd >= 0);
	c64_process p = {0};
	p.root = root_fd;
	c64_byte_span cached = {0};
	int cached_fd = -1;
	C64_CHECK(c64_exec_load_cached_interp(&p, brew_ld, &cached, &cached_fd) == 0);
	C64_CHECK(cached.data != nullptr && cached.size == sizeof(interp_elf) && cached_fd >= 0);
	if (cached_fd >= 0)
		close(cached_fd);
	close(root_fd);

	/* 4. Standalone host AArch64 interpreter (exits 41) works in desktop mode, fails in sandbox mode. */
	C64_REQUIRE(unlink(brew_ld) == 0);
	build_exit_interp_elf(interp_elf, 41);
	write_file_bytes(brew_ld, interp_elf, sizeof(interp_elf), 0700);
	cfg.desktop = false;
	C64_CHECK(c64_loader_prepare(&image, &cfg, &loader) == C64_ERR_NOT_FOUND && loader == nullptr);
	cfg.desktop = true;
	C64_REQUIRE(c64_loader_prepare(&image, &cfg, &loader) == C64_OK);
	C64_REQUIRE(c64_loader_run(loader, &report) == C64_OK);
	C64_CHECK(c64_run_report_view(report).kind == C64_EXIT_PROCESS &&
				c64_run_report_view(report).process_status == 41);
	c64_run_report_destroy(report);
	c64_loader_destroy(loader);

	(void)unlink(prog);
	(void)unlink(brew_ld);
	(void)rmdir(brew_lib);
	(void)rmdir(brew_bin);
	(void)rmdir(brew);
	(void)unlink(root_ld);
	(void)rmdir(root_lib);
	(void)rmdir(root_dir);
	(void)rmdir(dir);
}

static void relative_pt_interp_desktop_vs_sandbox(void) {
	c64_test_begin("c64_root_open_interp resolves relative PT_INTERP in desktop mode and rejects in sandbox");
	char dir[] = "/tmp/craft64-relinterp-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);

	char root_dir[192], app_dir[192], app_lib[224], rel_ld[256], saved_cwd[4096];
	C64_REQUIRE(getcwd(saved_cwd, sizeof(saved_cwd)) != nullptr);
	C64_REQUIRE(snprintf(root_dir, sizeof(root_dir), "%s/rootfs", dir) > 0);
	C64_REQUIRE(snprintf(app_dir, sizeof(app_dir), "%s/appdir", dir) > 0);
	C64_REQUIRE(snprintf(app_lib, sizeof(app_lib), "%s/lib", app_dir) > 0);
	C64_REQUIRE(snprintf(rel_ld, sizeof(rel_ld), "%s/ld-linux-aarch64.so.1", app_lib) > 0);
	C64_REQUIRE(mkdir(root_dir, 0700) == 0 && mkdir(app_dir, 0700) == 0 && mkdir(app_lib, 0700) == 0);
	uint8_t ld_elf[256];
	build_exit_interp_elf(ld_elf, 55);
	write_file_bytes(rel_ld, ld_elf, sizeof(ld_elf), 0700);

	int root_fd = c64_root_open(root_dir);
	C64_REQUIRE(root_fd >= 0);
	C64_REQUIRE(chdir(app_dir) == 0);

	c64_interp_open_result res;
	/* Sandbox (allow_host=false) must reject relative PT_INTERP. */
	C64_CHECK(c64_root_open_interp(root_fd, "lib/ld-linux-aarch64.so.1", false, true, &res) == -1 &&
				errno == ENOENT);
	/* Desktop (allow_host=true) resolves relative to cwd and validates AArch64 ET_DYN. */
	C64_REQUIRE(c64_root_open_interp(root_fd, "lib/ld-linux-aarch64.so.1", true, true, &res) == 0);
	C64_CHECK(res.fd >= 0 && res.from_host);
	close(res.fd);

	C64_REQUIRE(chdir(saved_cwd) == 0);
	close(root_fd);
	(void)unlink(rel_ld);
	(void)rmdir(app_lib);
	(void)rmdir(app_dir);
	(void)rmdir(root_dir);
	(void)rmdir(dir);
}

void c64_test_interp_resolve(void) {
	path_predicates();
	cross_root_interp_and_conflicts();
	shared_symlink_hop_budget();
	interp_error_semantics_and_permissions();
	end_to_end_dynamic_elf_and_desktop_exec_cache();
	relative_pt_interp_desktop_vs_sandbox();
}
