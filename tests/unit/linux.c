#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include "bridge/thunk/host_thunk.h"
#include "core/base/endian.h"
#include "craft64/loader.h"
#include "os/linux/personality.h"
#include "core/vm/vm.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CALL(p, nr, ...) c64_syscall(p, 0, nr, (uint64_t[6]){__VA_ARGS__})
#define DATA UINT64_C(0x2000)
#define FLOOR UINT64_C(0x5000)

static bool task(c64_process *p, int root) {
	c64_engine *e;
	c64_guest_profile profile = c64_profile_default();
	if (c64_engine_create(&profile, &e) != C64_OK)
		return false;
	c64_run_config config = c64_run_config_default();
	config.services.replay_entropy = true;
	c64_process_init(p, e, root, FLOOR, &config);
	if (c64_vm_map(p->vm, (c64_guest_range){{DATA}, {4096}}, 3) == C64_OK)
		return true;
	c64_engine_destroy(e);
	return false;
}

static void finish(c64_process *p) {
	c64_process_destroy(p);
	c64_engine_destroy(p->engine);
}

static bool putfile(int directory, const char *name, const void *data, size_t size) {
	int fd = openat(directory, name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	bool ok = write(fd, data, size) == (ssize_t)size;
	return close(fd) == 0 && ok;
}

static bool contains(int root, const char *path, uint8_t byte) {
	int fd = c64_root_file(root, path, 0);
	if (fd < 0)
		return false;
	uint8_t result;
	bool ok = read(fd, &result, 1) == 1 && result == byte;
	close(fd);
	return ok;
}

static void containment(void) {
	c64_test_begin(
		"pinned rootfs, absolute and relative links, component replacement and byte paths");
	char name[] = "/tmp/craft64-root-XXXXXX";
	C64_REQUIRE(mkdtemp(name) != nullptr);
	int parent = c64_root_open(name);
	C64_REQUIRE(parent >= 0 && mkdirat(parent, "root", 0700) == 0);
	int root = openat(parent, "root", O_RDONLY | O_DIRECTORY);
	C64_REQUIRE(root >= 0 && mkdirat(root, "sub", 0700) == 0);
	C64_REQUIRE(putfile(root, "sub/\xff", "A", 1) && putfile(parent, "outside", "Z", 1));
	C64_REQUIRE(symlinkat("/sub/\xff", root, "loader") == 0);
	C64_REQUIRE(symlinkat("../loader", root, "sub/relative") == 0);
	C64_CHECK(contains(root, "sub/relative", 'A'));
	C64_CHECK(contains(root, "//./loader", 'A'));
	C64_CHECK(c64_root_file(root, "loader", C64_O_NOFOLLOW) == -1 && errno == ELOOP);
	C64_CHECK(c64_root_file(root, "loader", C64_O_DIRECTORY) == -1 && errno == ENOTDIR);
	C64_CHECK(contains(root, "./sub//\xff", 'A'));
	C64_REQUIRE(symlinkat("../outside", root, "escape") == 0);
	C64_CHECK(c64_root_file(root, "escape", 0) == -1 && errno == EACCES);
	C64_CHECK(c64_root_file(root, "../outside", 0) == -1 && errno == EACCES);
	C64_CHECK(c64_root_file(root, "sub/../../outside", 0) == -1 && errno == EACCES);
	C64_CHECK(c64_root_file(root, "", 0) == -1 && errno == ENOENT);
	C64_REQUIRE(symlinkat("/etc/passwd", root, "absolute") == 0);
	C64_CHECK(c64_root_file(root, "absolute", 0) == -1 && errno == ENOENT);
	C64_REQUIRE(symlinkat("loop", root, "loop") == 0);
	C64_CHECK(c64_root_file(root, "loop", 0) == -1 && errno == ELOOP);
	C64_REQUIRE(renameat(parent, "root", parent, "moved") == 0);
	C64_REQUIRE(mkdirat(parent, "root", 0700) == 0 && putfile(parent, "root/loader", "B", 1));
	C64_CHECK(contains(root, "/loader", 'A'));
	int pinned = c64_root_file(root, "/loader", 0);
	C64_REQUIRE(pinned >= 0 && renameat(root, "sub", root, "old") == 0);
	C64_REQUIRE(symlinkat("..", root, "sub") == 0);
	C64_CHECK(c64_root_file(root, "sub/outside", 0) == -1 && errno == EACCES);
	uint8_t byte = 0;
	C64_CHECK(read(pinned, &byte, 1) == 1 && byte == 'A');
	close(pinned);
	const char *files[] = {"sub",    "old/\xff", "old/relative", "absolute",
							"escape", "loader",   "loop"};
	for (size_t i = 0; i < C64_COUNT(files); ++i)
		C64_CHECK(unlinkat(root, files[i], 0) == 0);
	C64_CHECK(unlinkat(root, "old", AT_REMOVEDIR) == 0);
	close(root);
	C64_CHECK(unlinkat(parent, "root/loader", 0) == 0 &&
				unlinkat(parent, "root", AT_REMOVEDIR) == 0);
	C64_CHECK(unlinkat(parent, "outside", 0) == 0 && unlinkat(parent, "moved", AT_REMOVEDIR) == 0);
	close(parent);
	C64_CHECK(rmdir(name) == 0);
}

static void files(void) {
	c64_test_begin("read-only guest descriptors, EOF, transactional offsets, stat bytes and errno");
	int root = c64_root_open("tests/fixtures/rootfs");
	c64_process p;
	C64_REQUIRE(root >= 0 && task(&p, root));
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/probe.txt", 11, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 48, C64_AT_FDCWD, DATA, 4) == 0);
	C64_CHECK(CALL(&p, 48, 3, DATA + 1) == -C64_EBADF);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, 0) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA, 1) == -C64_EACCES);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA, 0x40) == -C64_EACCES);
	C64_CHECK(CALL(&p, 56, 9, DATA + 1) == -C64_EBADF);
	int64_t fd = CALL(&p, 56, C64_AT_FDCWD, DATA, 0x80000);
	C64_REQUIRE(fd == 3);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA) == 4);
	uint8_t data[128];
	C64_CHECK(CALL(&p, 63, 3, DATA + 4095, 2) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 63, 3, DATA + 64, 6) == 6 && c64_fd_get(&p, 3)->offset == 6);
	C64_CHECK(c64_vm_read(p.vm, DATA + 64, data, 6, nullptr) == C64_OK &&
				!memcmp(data, "craft6", 6));
	C64_CHECK(CALL(&p, 67, 3, DATA + 64, 4, 8) == 4 && c64_fd_get(&p, 3)->offset == 6);
	C64_CHECK(c64_vm_read(p.vm, DATA + 64, data, 4, nullptr) == C64_OK && !memcmp(data, "root", 4));
	C64_CHECK(CALL(&p, 63, 3, DATA + 64, 100) == 15 && CALL(&p, 63, 3, 0, 100) == 0);
	C64_CHECK(CALL(&p, 63, 4, DATA + 64, 0) == 0 && c64_fd_get(&p, 4)->offset == 0);
	C64_CHECK(CALL(&p, 63, 0, DATA, 0) == 0);
	C64_CHECK(CALL(&p, 63, 3, DATA, C64_IO_LIMIT + 1) == -C64_EINVAL);
	C64_REQUIRE(CALL(&p, 80, 3, DATA + 128) == 0);
	C64_REQUIRE(c64_vm_read(p.vm, DATA + 128, data, 128, nullptr) == C64_OK);
	struct stat host;
	C64_REQUIRE(fstatat(root, "probe.txt", &host, 0) == 0);
	C64_CHECK(c64_load_le64(data) == (uint64_t)host.st_dev &&
				c64_load_le64(data + 8) == host.st_ino);
	C64_CHECK(c64_load_le32(data + 16) == host.st_mode &&
				c64_load_le32(data + 20) == host.st_nlink);
	C64_CHECK(c64_load_le64(data + 40) == 0 && c64_load_le64(data + 48) == 21 &&
				c64_load_le32(data + 56) == (uint32_t)host.st_blksize &&
				c64_load_le32(data + 60) == 0);
	C64_CHECK(c64_load_le64(data + 88) == (uint64_t)host.st_mtime &&
				c64_load_le64(data + 120) == 0);
	C64_CHECK(CALL(&p, 79, C64_AT_FDCWD, DATA, DATA + 512, 0) == 0);
	uint8_t other[128];
	C64_CHECK(c64_vm_read(p.vm, DATA + 512, other, sizeof(other), nullptr) == C64_OK &&
				!memcmp(data, other, sizeof(data)));
	C64_CHECK(CALL(&p, 79, 3, DATA + 20, DATA + 512, 0x1000) == 0);
	C64_CHECK(CALL(&p, 80, 2, DATA + 128) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA + 128, data, 128, nullptr) == C64_OK &&
				c64_load_le32(data + 16) == 0020666 && c64_load_le32(data + 56) == 4096);
	C64_CHECK(CALL(&p, 80, 500, DATA) == -C64_EBADF && CALL(&p, 80, 1, 0) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 57, 3) == 0 && CALL(&p, 57, 3) == -C64_EBADF &&
				CALL(&p, 57, 999) == -C64_EBADF);
	C64_CHECK(CALL(&p, 63, 3, DATA, 1) == -C64_EBADF && CALL(&p, 56, C64_AT_FDCWD, DATA) == 3);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/absent", 8, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA) == -C64_ENOENT);
	memset(data, 'x', sizeof(data));
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 4095, data, 1, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 48, C64_AT_FDCWD, DATA + 4095) == -C64_EFAULT);
	for (size_t i = 0; i < 4096; i += sizeof(data))
		C64_REQUIRE(c64_vm_write(p.vm, DATA + i, data, sizeof(data), nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA) == -C64_ENAMETOOLONG);
	finish(&p);
	close(root);
}

static size_t sink(void *opaque, unsigned fd, c64_byte_span bytes) {
	unsigned *calls = opaque;
	if (fd != 2 || bytes.size != 4 || memcmp(bytes.data, "A\0BC", 4))
		return 0;
	++*calls;
	return 4;
}

static void output(void) {
	c64_test_begin("write/writev staging, stream separation, binary capture and streaming hook");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "A\0BC", 4, nullptr) == C64_OK);
	uint8_t iov[32];
	c64_store_le64(iov, DATA);
	c64_store_le64(iov + 8, 2);
	c64_store_le64(iov + 16, DATA + 2);
	c64_store_le64(iov + 24, 2);
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 64, iov, sizeof(iov), nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 64, 1, DATA, 4) == 4);
	C64_CHECK(CALL(&p, 66, 2, DATA + 64, 2) == 4);
	C64_CHECK(CALL(&p, 66, 1, 0, 0) == 0 && CALL(&p, 64, 2, 0, 0) == 0);
	C64_CHECK(CALL(&p, 64, 3, DATA, 1) == -C64_EBADF && CALL(&p, 66, 0, DATA, 1) == -C64_EBADF);
	C64_CHECK(CALL(&p, 64, 1, DATA, C64_IO_LIMIT + 1) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 66, 1, DATA, 1025) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 66, 1, DATA + 4090, 1) == -C64_EFAULT);
	c64_store_le64(iov + 16, DATA + 4095);
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 64, iov, sizeof(iov), nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 66, 2, DATA + 64, 2) == -C64_EFAULT && p.streams[1].size == 4);
	c64_store_le64(iov + 24, C64_IO_LIMIT);
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 64, iov, sizeof(iov), nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 66, 2, DATA + 64, 2) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 64, 1, DATA + 3, 1) == 1);
	C64_CHECK(p.streams[0].size == 5 && !memcmp(p.streams[0].data, "A\0BCC", 5));
	p.streams[0].size = C64_CAPTURE_LIMIT;
	C64_CHECK(CALL(&p, 64, 1, DATA, 1) == -C64_EFBIG && p.streams[0].size == C64_CAPTURE_LIMIT);
	p.streams[0].size = 5;
	C64_CHECK(p.streams[1].size == 4 && !memcmp(p.streams[1].data, "A\0BC", 4));
	C64_CHECK(CALL(&p, 48, C64_AT_FDCWD, DATA) == -C64_ENOENT);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, 0) == -C64_ENOENT);
	unsigned calls = 0;
	p.services.opaque = &calls;
	p.services.output = sink;
	C64_CHECK(CALL(&p, 64, 2, DATA, 4) == 4 && calls == 1 && p.streams[1].size == 4);
	finish(&p);
}

typedef struct {
	unsigned calls, ns;
	bool ok;
} services;

static bool clock_hook(void *opaque, unsigned id, int64_t *sec, uint32_t *ns) {
	services *state = opaque;
	++state->calls;
	*sec = id ? 17 : 1800000042;
	*ns = state->ns;
	return state->ok;
}

static bool entropy_hook(void *opaque, uint8_t *data, size_t size) {
	services *state = opaque;
	++state->calls;
	memset(data, 0x57, size);
	return state->ok;
}

static void time_and_process(void) {
	c64_test_begin("clock and entropy hooks, replay, uname, stack limit and syscall boundaries");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	services state = {.ns = 123456789, .ok = true};
	p.services.clock = clock_hook;
	p.services.opaque = &state;
	uint8_t data[390];
	for (unsigned id = 0; id < 2; ++id) {
		C64_CHECK(CALL(&p, 113, id, DATA) == 0);
		C64_CHECK(c64_vm_read(p.vm, DATA, data, 16, nullptr) == C64_OK &&
					c64_load_le64(data) == (id ? 17u : 1800000042u) &&
					c64_load_le64(data + 8) == state.ns);
	}
	C64_CHECK(CALL(&p, 113, 2, DATA) == -C64_EINVAL && state.calls == 2);
	C64_CHECK(CALL(&p, 113, 1, 0) == -C64_EFAULT);
	state.ns = 1000000000;
	C64_CHECK(CALL(&p, 113, 0, DATA) == -C64_EINVAL);
	state.ok = false;
	C64_CHECK(CALL(&p, 113, 0, DATA) == -C64_EIO);
	C64_CHECK(CALL(&p, 278, DATA, 4, 1) == 4);
	C64_REQUIRE(c64_vm_read(p.vm, DATA, data, 4, nullptr) == C64_OK);
	const uint8_t replay[] = {0x10, 0x62, 0x62, 0x8a};
	C64_CHECK(!memcmp(data, replay, 4));
	p.services.entropy = entropy_hook;
	state.calls = 0;
	C64_CHECK(CALL(&p, 278, DATA + 4095, 2, 0) == -C64_EFAULT && !state.calls);
	C64_CHECK(CALL(&p, 278, DATA, 1, 8) == -C64_EINVAL && !state.calls);
	C64_CHECK(CALL(&p, 278, DATA, 1, 6) == -C64_EINVAL && !state.calls);
	C64_CHECK(CALL(&p, 278, DATA, C64_IO_LIMIT + 1, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 278, 0, 0, 0) == 0 && !state.calls);
	C64_CHECK(CALL(&p, 278, DATA, 4, 0) == -C64_EIO && state.calls == 1);
	state.ok = true;
	C64_CHECK(CALL(&p, 278, DATA, 4, 2) == 4 && state.calls == 2);
	C64_CHECK(c64_vm_read(p.vm, DATA, data, 4, nullptr) == C64_OK &&
				c64_load_le32(data) == 0x57575757);
	C64_CHECK(CALL(&p, 261, 1, 3, 0, DATA) == -C64_ENOSYS &&
				CALL(&p, 261, 0, 3, 1, DATA) == -C64_ENOSYS);
	C64_CHECK(CALL(&p, 261, 0, 8, 0, DATA) == -C64_ENOSYS &&
				CALL(&p, 261, 0, 3, 0, 1) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 261, 0, 3, 0, 0) == 0 && CALL(&p, 261, 0, 3, 0, DATA) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA, data, 16, nullptr) == C64_OK &&
				c64_load_le64(data) == 8388608 && c64_load_le64(data + 8) == UINT64_MAX);
	C64_CHECK(CALL(&p, 160, 0) == -C64_EFAULT && CALL(&p, 160, DATA) == 0);
	const char uts[6][65] = {"Linux", "craft64", "6.12.0", "#1 craft64", "aarch64", "localdomain"};
	C64_CHECK(c64_vm_read(p.vm, DATA, data, sizeof(data), nullptr) == C64_OK &&
				!memcmp(data, uts, sizeof(uts)));
	C64_CHECK(CALL(&p, 96, 0) == 1 && CALL(&p, 10000, 0) == -C64_ENOSYS);
	C64_CHECK(c64_syscall(&p, 1, 93, (uint64_t[6]){42}) == -C64_ENOSYS && !p.exited);
	C64_CHECK(CALL(&p, 94, 0x117) == 0 && p.exited && p.exit_status == 23);
	finish(&p);
}

static void virtual_memory(void) {
	c64_test_begin(
		"brk and page operations preserve bytes, permissions, epochs and cursors on failure");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	C64_CHECK(CALL(&p, 214, 0) == (int64_t)FLOOR);
	C64_CHECK(CALL(&p, 214, FLOOR - 1) == (int64_t)FLOOR);
	C64_CHECK(CALL(&p, 214, FLOOR + 1) == (int64_t)FLOOR + 1);
	C64_REQUIRE(c64_vm_write(p.vm, FLOOR, "X", 1, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_map(p.vm, (c64_guest_range){{FLOOR + 8192}, {4096}}, 1) == C64_OK);
	uint64_t epoch = p.vm->mapping_epoch;
	C64_CHECK(CALL(&p, 214, FLOOR + 8193) == (int64_t)FLOOR + 1 && p.vm->mapping_epoch == epoch);
	C64_CHECK(!c64_vm_page_generation(p.vm, FLOOR + 4096));
	C64_CHECK(CALL(&p, 214, UINT64_MAX) == (int64_t)FLOOR + 1);
	C64_CHECK(CALL(&p, 214, FLOOR) == (int64_t)FLOOR && !c64_vm_page_generation(p.vm, FLOOR));
	uint64_t cursor = p.mmap_cursor;
	C64_CHECK(CALL(&p, 222, 0, 1, 3, 0x22, 3, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 222, 1, 1, 3, 0x32, UINT64_MAX, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 222, 0, 1, 8, 0x22, UINT64_MAX, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 222, 0, 1, 0, 1, UINT64_MAX, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 222, 0, 1, 0, 0x1022, UINT64_MAX, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 222, 0, 0, 0, 0x22, UINT64_MAX, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 222, 0, UINT64_MAX, 0, 0x22, UINT64_MAX, 0) == -C64_ENOMEM);
	C64_CHECK(p.mmap_cursor == cursor);
	C64_CHECK(CALL(&p, 222, 0, 4097, 3, 0x22, UINT64_MAX, 0) == (int64_t)cursor);
	C64_CHECK(p.mmap_cursor == cursor + 8192);
	C64_REQUIRE(c64_vm_write(p.vm, cursor, "mark", 4, nullptr) == C64_OK);
	epoch = p.vm->mapping_epoch;
	C64_CHECK(CALL(&p, 222, cursor, 4096, 3, 0x12, 798, 0) == -C64_EBADF &&
				p.vm->mapping_epoch == epoch);
	C64_CHECK(CALL(&p, 226, cursor, 12288, 0) == -C64_ENOMEM && p.vm->mapping_epoch == epoch);
	C64_CHECK(CALL(&p, 226, cursor + 1, 4, 0) == -C64_EINVAL && p.vm->mapping_epoch == epoch);
	C64_CHECK(CALL(&p, 226, cursor, 4096, 0x20) == -C64_EINVAL && p.vm->mapping_epoch == epoch);
	C64_CHECK(CALL(&p, 215, cursor, UINT64_MAX) == -C64_EINVAL && p.vm->mapping_epoch == epoch);
	C64_CHECK(CALL(&p, 215, cursor + 1, 4096) == -C64_EINVAL && p.vm->mapping_epoch == epoch);
	uint8_t mark[4];
	C64_CHECK(c64_vm_read(p.vm, cursor, mark, 4, nullptr) == C64_OK && !memcmp(mark, "mark", 4));
	C64_CHECK(CALL(&p, 226, cursor, 4096, 0x15) == 0);
	C64_CHECK(c64_vm_write(p.vm, cursor, mark, 4, nullptr) == C64_ERR_PERMISSION);
	uint32_t word;
	C64_CHECK(c64_vm_fetch(p.vm, cursor, &word, nullptr) == C64_OK && word == 0x6b72616d);
	C64_CHECK(CALL(&p, 222, cursor, 1, 1, 0x32, UINT64_MAX, 0) == (int64_t)cursor);
	C64_CHECK(c64_vm_read(p.vm, cursor, mark, 4, nullptr) == C64_OK && !c64_load_le32(mark));
	C64_CHECK(c64_vm_fetch(p.vm, cursor, &word, nullptr) == C64_ERR_PERMISSION);
	C64_CHECK(CALL(&p, 215, cursor, 1) == 0 && !c64_vm_page_generation(p.vm, cursor));
	C64_CHECK(CALL(&p, 215, cursor, 12288) == 0 && !c64_vm_page_generation(p.vm, cursor + 4096));
	C64_CHECK(CALL(&p, 222, 0, 4, 3, 0x32, UINT64_MAX, 0) == 0);
	C64_CHECK(c64_vm_write(p.vm, 0, mark, 4, nullptr) == C64_OK);
	finish(&p);
}

static void mapped_file(void) {
	c64_test_begin(
		"file mmap beyond 16 MiB, nonzero offset, EOF padding and fixed replacement rollback");
	char name[] = "/tmp/craft64-map-XXXXXX";
	C64_REQUIRE(mkdtemp(name) != nullptr);
	int root = c64_root_open(name);
	C64_REQUIRE(root >= 0);
	int host = openat(root, "large", O_CREAT | O_RDWR, 0600);
	const uint64_t length = C64_IO_LIMIT + 4096u;
	C64_REQUIRE(host >= 0 && pwrite(host, "TAIL", 4, (off_t)(4096 + length - 8)) == 4);
	close(host);
	c64_process p;
	C64_REQUIRE(task(&p, root));
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "large", 6, nullptr) == C64_OK);
	C64_REQUIRE(CALL(&p, 56, C64_AT_FDCWD, DATA) == 3);
	uint64_t addr = p.mmap_cursor;
	C64_REQUIRE(CALL(&p, 222, 0, length, 1, 0x802, 3, 4096) == (int64_t)addr);
	uint8_t bytes[8];
	C64_CHECK(c64_vm_read(p.vm, addr + length - 8, bytes, 8, nullptr) == C64_OK &&
				memcmp(bytes, "TAIL\0\0\0", 8) == 0);
	C64_CHECK(c64_fd_get(&p, 3)->offset == 0);
	C64_CHECK(c64_vm_write(p.vm, addr, bytes, 1, nullptr) == C64_ERR_PERMISSION);
	uint64_t epoch = p.vm->mapping_epoch, cursor = p.mmap_cursor;
	C64_CHECK(CALL(&p, 222, addr, 4096, 3, 0x12, 3, 1) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 222, addr, 4096, 3, 0x12, 3, UINT64_MAX - 4095) == -C64_EOVERFLOW);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, ".", 2, nullptr) == C64_OK);
	C64_REQUIRE(CALL(&p, 56, C64_AT_FDCWD, DATA) == 4);
	/* pread fails after the replacement pages have been allocated. */
	C64_CHECK(CALL(&p, 222, addr + length - 4096, 4096, 3, 0x12, 4, 0) == -C64_EISDIR);
	C64_CHECK(p.vm->mapping_epoch == epoch && p.mmap_cursor == cursor);
	C64_CHECK(c64_vm_read(p.vm, addr + length - 8, bytes, 8, nullptr) == C64_OK &&
				!memcmp(bytes, "TAIL", 4));
	C64_CHECK(c64_vm_write(p.vm, addr + length - 8, bytes, 4, nullptr) == C64_ERR_PERMISSION);
	C64_CHECK(CALL(&p, 222, addr + length - 4096, 4096, 3, 0x12, 3, 0) ==
				(int64_t)(addr + length - 4096));
	C64_CHECK(c64_vm_read(p.vm, addr + length - 8, bytes, 8, nullptr) == C64_OK &&
				!c64_load_le64(bytes));
	finish(&p);
	C64_CHECK(unlinkat(root, "large", 0) == 0);
	close(root);
	C64_CHECK(rmdir(name) == 0);
}

static uint32_t movz(unsigned reg, unsigned value) {
	return 0xd2800000u | (value << 5) | reg;
}

static uint64_t sample_thunk(void *opaque, c64_guest_context *context, c64_vm *vm) {
	uint8_t byte;
	if (c64_thunk_read(vm, context->x[0], &byte, 1) != C64_OK)
		return 100;
	byte += *(const uint8_t *)opaque;
	return c64_thunk_write(vm, context->x[0], &byte, 1) == C64_OK ? byte : 101;
}

static int64_t sample_syscall(void *opaque, c64_process *p, const uint64_t args[6]) {
	(void)opaque;
	uint8_t byte = 0;
	return c64_thunk_read(p->vm, args[1], &byte, 1) == C64_OK ? (int64_t)(byte + args[0]) : -C64_EFAULT;
}

static int sample_mount(void *opaque, c64_process *p, int directory, const char *path, unsigned flags) {
	(void)p;
	return c64_root_file(directory < 0 ? *(const int *)opaque : directory, path, flags);
}

static void registered_extensions(void) {
	c64_test_begin("registered symbol and syscall in a loaded guest, both executors");
	uint8_t delta = 3;
	c64_thunk entries[] = {{"sample.so", "increment", "1", sample_thunk, &delta},
							{"sample.so", "increment", nullptr, sample_thunk, &delta}};
	c64_thunk_table table = {entries, C64_COUNT(entries)};
	uint64_t id;
	C64_CHECK(c64_thunk_resolve(&table, "sample.so", "increment", nullptr, &id) == C64_OK && id == 2);
	C64_CHECK(c64_thunk_resolve(&table, "sample.so", "increment", "2", &id) == C64_ERR_NOT_FOUND && !id);
	C64_REQUIRE(c64_thunk_resolve(&table, "sample.so", "increment", "1", &id) == C64_OK && id == 1);
	c64_syscall_extension call = {4000, sample_syscall, nullptr};
	c64_linux_extensions ext = {.syscalls = &call, .syscall_count = 1};
	uint8_t raw[512] = {0};
	c64_test_elf_header(raw, 2, 0x1100, 1);
	c64_test_phdr(raw + 64, 1, 7, 256, 0x1100, 256, 4096, 1);
	uint32_t code[] = {movz(0, 0x11c0), movz(8, (unsigned)id), 0xd4000001u | (C64_THUNK_SVC << 5),
						movz(1, 0x11c0), movz(8, 4000), 0xd4000001, movz(8, 93), 0xd4000001};
	for (size_t i = 0; i < C64_COUNT(code); ++i)
		c64_store_le32(raw + 256 + 4 * i, code[i]);
	raw[448] = 18;
	char path[] = "/tmp/craft64-thunk-XXXXXX";
	int fd = mkstemp(path);
	C64_REQUIRE(fd >= 0 && write(fd, raw, sizeof(raw)) == sizeof(raw) && close(fd) == 0);
	char *args[] = {path, nullptr};
	c64_image_config image = {.argc = 1, .argv = args, .thunks = &table, .linux_extensions = &ext};
	c64_run_config run = c64_run_config_default();
	run.cache_mode = C64_CACHE_OFF;
	run.compiler_workers = 1;
	c64_loader *loader;
	entries[0].version = nullptr;
	C64_CHECK(c64_loader_prepare(&image, &run, &loader) == C64_ERR_ARGUMENT && !loader);
	entries[0].version = "1";
	call.number = 93;
	C64_CHECK(c64_loader_prepare(&image, &run, &loader) == C64_ERR_ARGUMENT && !loader);
	call.number = 4000;
	for (unsigned mode = 0; mode < 2; ++mode) {
		run.executor = mode ? C64_EXECUTOR_PROCESS : C64_EXECUTOR_LOCAL;
		C64_REQUIRE(c64_loader_prepare(&image, &run, &loader) == C64_OK);
		for (unsigned i = 0; i < 2; ++i) {
			c64_run_report *report;
			C64_REQUIRE(c64_loader_run(loader, &report) == C64_OK);
			c64_report_view view = c64_run_report_view(report);
			C64_CHECK(view.kind == C64_EXIT_PROCESS && view.process_status == 42);
			c64_run_report_destroy(report);
		}
		c64_loader_destroy(loader);
	}
	C64_CHECK(unlink(path) == 0);

	c64_test_begin("read-only virtual mount, directory-relative access and component boundaries");
	int root = c64_root_open("tests/fixtures/rootfs");
	c64_process p;
	C64_REQUIRE(root >= 0 && task(&p, root));
	c64_mount mount = {"proc", sample_mount, &root};
	ext = (c64_linux_extensions){.mounts = &mount, .mount_count = 1};
	p.extensions = &ext;
	p.thunks = &table;
	uint64_t zeros[6] = {0};
	C64_CHECK(c64_syscall(&p, C64_THUNK_SVC, 0, zeros) == -C64_ENOSYS &&
				c64_syscall(&p, C64_THUNK_SVC, 3, zeros) == -C64_ENOSYS);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/proc", 6, nullptr) == C64_OK &&
				c64_vm_write(p.vm, DATA + 16, "probe.txt", 10, nullptr) == C64_OK);
	C64_REQUIRE(CALL(&p, 56, C64_AT_FDCWD, DATA, C64_O_DIRECTORY) == 3 &&
				CALL(&p, 56, 3, DATA + 16, 0) == 4);
	C64_CHECK(CALL(&p, 63, 4, DATA + 64, 1) == 1 && CALL(&p, 56, 3, DATA + 16, 1) == -C64_EROFS);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/proc/../probe.txt", 19, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA, 0) == -C64_EACCES);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/proc2/probe.txt", 17, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA, 0) == -C64_ENOENT);
	mount.name = "tmp";
	C64_CHECK(!c64_linux_extensions_valid(&ext));
	finish(&p);
	close(root);
}

static void library_run(void) {
	c64_test_begin("public static ELF launch, fresh file table, captured reports and SVC budgets");
	uint8_t raw[512] = {0};
	/* Load code at 0x1100 without the ELF headers. Read the rootfs from the
		static task, write to both streams and exit with the low byte of 298. */
	c64_test_elf_header(raw, 2, 0x1100, 1);
	c64_test_phdr(raw + 64, 1, 7, 256, 0x1100, 256, 4096, 1);
	const uint32_t code[] = {0x92800c60,      movz(1, 0x11c0), movz(2, 0),  movz(8, 56), 0xd4000001,
							movz(1, 0x1200), movz(2, 7),      movz(8, 63), 0xd4000001,  movz(0, 1),
							movz(8, 64),     0xd4000001,      movz(0, 2),  movz(2, 1),  0xd4000001,
							movz(0, 298),    movz(8, 93),     0xd4000001};
	for (size_t i = 0; i < C64_COUNT(code); ++i)
		c64_store_le32(raw + 256 + 4 * i, code[i]);
	memcpy(raw + 448, "/probe.txt", 11);
	char name[] = "/tmp/craft64-guest-XXXXXX";
	int fd = mkstemp(name);
	C64_REQUIRE(fd >= 0 && write(fd, raw, sizeof(raw)) == sizeof(raw) && close(fd) == 0);
	const c64_byte_span arg = {(const uint8_t *)"guest", 5};
	c64_image_config image = {
		.program = name, .argc = 1, .argument_bytes = &arg, .rootfs = "tests/fixtures/rootfs"};
	c64_run_config config = c64_run_config_default();
	services hooks = {.ok = true};
	config.services = (c64_process_services){.entropy = entropy_hook, .opaque = &hooks};
	for (size_t n = 0; n <= C64_COUNT(code) + 1; ++n) {
		config.budget = (c64_budget){true, n};
		c64_loader *loader;
		C64_REQUIRE(c64_loader_prepare(&image, &config, &loader) == C64_OK);
		c64_run_report *report;
		C64_REQUIRE(c64_loader_run(loader, &report) == C64_OK);
		c64_report_view v = c64_run_report_view(report);
		if (n < C64_COUNT(code)) {
			C64_CHECK(v.kind == C64_EXIT_LIMIT && v.instructions == n &&
						v.pc.value == 0x1100 + 4 * n);
		} else {
			C64_CHECK(v.kind == C64_EXIT_PROCESS && v.instructions == C64_COUNT(code) &&
						v.process_status == 42);
		}
		C64_CHECK(v.stdout_bytes.size == (n >= 12 ? 7u : 0u) &&
					v.stderr_bytes.size == (n >= 15 ? 1u : 0u));
		c64_run_report_destroy(report);
		c64_loader_destroy(loader);
	}
	c64_loader *loader;
	config.budget.present = false;
	C64_REQUIRE(c64_loader_prepare(&image, &config, &loader) == C64_OK);
	size_t count = 0;
	const uint64_t *functions = c64_loader_functions(loader, &count);
	C64_CHECK(count == 1 && functions && functions[0] == 0x1100 && c64_loader_identity(loader));
	const c64_guest_range *ranges = c64_loader_executable_ranges(loader, &count);
	C64_CHECK(count == 1 && ranges && ranges[0].start.value == 0x1000 &&
				ranges[0].size.value == 8192);
	C64_CHECK(unlink(name) == 0);
	c64_run_report *first, *second;
	C64_REQUIRE(c64_loader_run(loader, &first) == C64_OK &&
				c64_loader_run(loader, &second) == C64_OK);
	hooks.ok = false;
	c64_run_report *failure;
	C64_CHECK(c64_loader_run(loader, &failure) == C64_ERR_INTERNAL && !failure);
	C64_CHECK(hooks.calls == C64_COUNT(code) + 5);
	c64_loader_destroy(loader);
	c64_report_view a = c64_run_report_view(first), b = c64_run_report_view(second);
	C64_CHECK(a.kind == C64_EXIT_PROCESS && b.kind == C64_EXIT_PROCESS && b.process_status == 42);
	C64_REQUIRE(a.stdout_bytes.size == 7 && b.stdout_bytes.size == 7 && b.stderr_bytes.size == 1);
	C64_CHECK(!memcmp(a.stdout_bytes.data, "craft64", 7) &&
				!memcmp(a.stdout_bytes.data, b.stdout_bytes.data, 7));
	C64_CHECK(b.stderr_bytes.data[0] == 'c' && a.stdout_bytes.data != b.stdout_bytes.data);
	c64_run_report_destroy(first);
	c64_run_report_destroy(second);
}

static void interpreter_path(void) {
	c64_test_begin("public dynamic launch through a guest absolute symlink and image-set identity");
	char name[] = "/tmp/craft64-linker-XXXXXX";
	C64_REQUIRE(mkdtemp(name) != nullptr);
	int root = c64_root_open(name);
	C64_REQUIRE(root >= 0);
	uint8_t main[512] = {0}, linker[256] = {0};
	c64_test_elf_header(main, 3, 256, 2);
	c64_test_phdr(main + 64, 1, 5, 0, 0, sizeof(main), sizeof(main), 4096);
	c64_test_phdr(main + 120, 3, 4, 320, 320, 8, 8, 1);
	memcpy(main + 320, "/loader", 8);
	c64_test_elf_header(linker, 3, 192, 1);
	c64_test_phdr(linker + 64, 1, 5, 0, 0, sizeof(linker), sizeof(linker), 4096);
	const uint32_t exit_code[] = {movz(0, 23), movz(8, 94), 0xd4000001};
	for (size_t i = 0; i < C64_COUNT(exit_code); ++i)
		c64_store_le32(linker + 192 + 4 * i, exit_code[i]);
	C64_REQUIRE(putfile(root, "main", main, sizeof(main)) &&
				putfile(root, "ld", linker, sizeof(linker)));
	C64_REQUIRE(symlinkat("/ld", root, "loader") == 0);
	char path[128];
	int n = snprintf(path, sizeof(path), "%s/main", name);
	C64_REQUIRE(n > 0 && (size_t)n < sizeof(path));
	char *args[] = {path, nullptr};
	c64_image_config image = {.argc = 1, .argv = args};
	c64_run_config config = c64_run_config_default();
	config.services.replay_entropy = true;
	c64_loader *loader;
	C64_CHECK(c64_loader_prepare(&image, &config, &loader) == C64_ERR_NOT_FOUND && !loader);
	image.rootfs = name;
	C64_REQUIRE(c64_loader_prepare(&image, &config, &loader) == C64_OK);
	c64_digest identity = *c64_loader_identity(loader);
	C64_REQUIRE(unlinkat(root, "ld", 0) == 0);
	c64_store_le32(linker + 192, movz(0, 42));
	C64_REQUIRE(putfile(root, "ld", linker, sizeof(linker)));
	c64_loader *changed;
	C64_REQUIRE(c64_loader_prepare(&image, &config, &changed) == C64_OK);
	C64_CHECK(memcmp(identity.bytes, c64_loader_identity(changed)->bytes, sizeof(identity.bytes)) !=
				0);
	c64_run_report *report;
	C64_REQUIRE(c64_loader_run(changed, &report) == C64_OK);
	C64_CHECK(c64_run_report_view(report).kind == C64_EXIT_PROCESS &&
				c64_run_report_view(report).process_status == 42);
	c64_run_report_destroy(report);
	c64_loader_destroy(changed);
	C64_REQUIRE(c64_loader_run(loader, &report) == C64_OK);
	C64_CHECK(c64_run_report_view(report).kind == C64_EXIT_PROCESS &&
				c64_run_report_view(report).process_status == 23);
	c64_run_report_destroy(report);
	c64_loader_destroy(loader);
	C64_CHECK(unlinkat(root, "loader", 0) == 0 && symlinkat("../ld", root, "loader") == 0);
	C64_CHECK(c64_loader_prepare(&image, &config, &loader) == C64_ERR_PERMISSION && !loader);
	C64_CHECK(unlinkat(root, "loader", 0) == 0 && unlinkat(root, "ld", 0) == 0 &&
				unlinkat(root, "main", 0) == 0);
	close(root);
	C64_CHECK(rmdir(name) == 0);
}

static void tls(void) {
	c64_test_begin("user TLS register survives a syscall and exit_group returns 23");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	const uint32_t code[] = {movz(0, 23), 0xd51bd040,  movz(8, 96), 0xd4000001,
							0xd53bd040,  movz(8, 94), 0xd4000001};
	uint8_t bytes[sizeof(code)];
	for (size_t i = 0; i < C64_COUNT(code); ++i)
		c64_store_le32(bytes + 4 * i, code[i]);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, bytes, sizeof(bytes), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(p.vm, (c64_guest_range){{DATA}, {4096}}, 5) == C64_OK);
	c64_engine_context(p.engine)->pc.value = DATA;
	c64_run_report report = {0};
	c64_process_run(&p, (c64_budget){true, C64_COUNT(code)}, &report);
	C64_CHECK(report.view.kind == C64_EXIT_PROCESS && report.view.process_status == 23 &&
				report.view.instructions == 7 && c64_engine_context(p.engine)->tpidr_el0 == 23);
	finish(&p);
}

static void identity_and_clocks(void) {
	c64_test_begin("task identity, CPU affinity, prctl, sysinfo and guest clocks");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	C64_CHECK(CALL(&p, 172, 0) == 1 && CALL(&p, 178, 0) == 1);
	for (unsigned nr = 173; nr <= 177; ++nr)
		C64_CHECK(CALL(&p, nr, 0) == 0);
	uint8_t b[112];
	C64_REQUIRE(CALL(&p, 179, DATA) == 0 && c64_vm_read(p.vm, DATA, b, sizeof(b), nullptr) == C64_OK);
	C64_CHECK(c64_load_le16(b + 80) == 1 && c64_load_le32(b + 104) == 4096);
	C64_CHECK(c64_load_le64(b + 32) > c64_load_le64(b + 40) && CALL(&p, 179, DATA + 4090) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 123, 0, 128, DATA) == 8 && CALL(&p, 123, 1, 8, DATA) == 8);
	C64_CHECK(c64_vm_read(p.vm, DATA, b, 8, nullptr) == C64_OK && c64_load_le64(b) == 1);
	C64_CHECK(CALL(&p, 123, 2, 8, DATA) == -C64_ESRCH && CALL(&p, 123, 0, 7, DATA) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 123, 0, 8, 0) == -C64_EFAULT && CALL(&p, 167, 16, DATA) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA, b, 16, nullptr) == C64_OK && !strcmp((char *)b, "craft64"));
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "123456789abcdefXYZ", 18, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 167, 15, DATA) == 0 && CALL(&p, 167, 15, 0) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 167, 16, DATA) == 0 && CALL(&p, 167, 0, DATA) == -C64_EINVAL);
	C64_CHECK(c64_vm_read(p.vm, DATA, b, 16, nullptr) == C64_OK && !memcmp(b, "123456789abcdef", 16));
	services clock = {.ns = 987654321, .ok = true};
	p.services.clock = clock_hook;
	p.services.opaque = &clock;
	C64_CHECK(CALL(&p, 169, DATA, DATA + 16) == 0 && CALL(&p, 169, 0, 0) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA, b, 24, nullptr) == C64_OK && c64_load_le64(b) == 1800000042 &&
				c64_load_le64(b + 8) == 987654 && c64_load_le64(b + 16) == 0);
	C64_CHECK(CALL(&p, 169, 1, 0) == -C64_EFAULT && CALL(&p, 169, DATA, 1) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 114, 1, DATA) == 0 && CALL(&p, 114, 0, 0) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA, b, 16, nullptr) == C64_OK && !c64_load_le64(b) && c64_load_le64(b + 8) == 1);
	C64_CHECK(CALL(&p, 114, 0, 1) == -C64_EFAULT && CALL(&p, 114, 2, DATA) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 101, DATA, 0) == 0 && CALL(&p, 101, 0, 0) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 115, 1, 0, DATA, 0) == 0 && CALL(&p, 115, 0, 1, DATA, 0) == -C64_EINVAL);
	c64_store_le64(b + 8, 1000000000);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, b, 16, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 101, DATA, 0) == -C64_EINVAL);
	c64_store_le64(b, 2);
	c64_store_le64(b + 8, 0);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, b, 16, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 101, DATA, 0) == -C64_EINVAL && CALL(&p, 115, 0, 0, DATA, 0) == -C64_EINVAL);
	finish(&p);
}

static void signal_state(void) {
	c64_test_begin("signal state, pointer faults, futex wait outcomes and self-abort");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	uint8_t b[32] = {0}, old[32];
	c64_store_le64(b, DATA + 128);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, b, sizeof(b), nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 134, 10, DATA, DATA + 32, 8) == 0);
	C64_CHECK(CALL(&p, 134, 10, 0, DATA + 32, 8) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA + 32, old, 32, nullptr) == C64_OK && !memcmp(b, old, 32));
	C64_CHECK(CALL(&p, 134, 9, DATA, 0, 8) == -C64_EINVAL && CALL(&p, 134, 65, 0, 0, 8) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 134, 10, DATA + 4090, 0, 8) == -C64_EFAULT);
	c64_store_le64(b, UINT64_MAX);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, b, 8, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 135, 2, DATA, 0, 8) == 0 && CALL(&p, 135, 1, DATA, 1, 8) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 135, 0, 0, DATA + 32, 8) == 0 &&
				c64_vm_read(p.vm, DATA + 32, old, 8, nullptr) == C64_OK &&
				c64_load_le64(old) == ~UINT64_C(0x40100));
	C64_CHECK(CALL(&p, 135, 1, DATA, 0, 8) == 0 && !p.sigmask && CALL(&p, 135, 0, DATA, 0, 7) == -C64_EINVAL);
	c64_store_le64(b, DATA);
	c64_store_le64(b + 8, 0);
	c64_store_le64(b + 16, 8192);
	C64_REQUIRE(c64_vm_write(p.vm, DATA, b, 24, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 132, DATA, DATA + 32) == 0 && c64_vm_read(p.vm, DATA + 32, old, 24, nullptr) == C64_OK &&
				c64_load_le32(old + 8) == 2);
	C64_CHECK(CALL(&p, 132, 0, DATA + 32) == 0 && c64_vm_read(p.vm, DATA + 32, old, 24, nullptr) == C64_OK &&
				!memcmp(old, b, 24));
	C64_CHECK(CALL(&p, 132, 1, DATA) == -C64_EFAULT);
	memset(b, 0, sizeof(b));
	C64_REQUIRE(c64_vm_write(p.vm, DATA, b, sizeof(b), nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 132, DATA, 0) == -C64_ENOMEM);
	C64_CHECK(CALL(&p, 99, DATA, 24) == 0 && p.robust_head == DATA && CALL(&p, 99, 1, 24) == -C64_EFAULT &&
				CALL(&p, 99, 0, 23) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 100, 0, DATA + 32, DATA + 40) == 0 && CALL(&p, 100, 1, DATA + 32, DATA + 40) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA + 32, old, 16, nullptr) == C64_OK && c64_load_le64(old) == DATA &&
				c64_load_le64(old + 8) == 24);
	C64_CHECK(CALL(&p, 100, 2, DATA + 32, DATA + 40) == -C64_ESRCH &&
				CALL(&p, 100, 0, 0, DATA + 40) == -C64_EFAULT && CALL(&p, 100, 0, DATA + 32, 0) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 98, DATA, 128, 1, 0) == -C64_EAGAIN && CALL(&p, 98, DATA, 0, 0, 0) == -C64_EAGAIN);
	C64_CHECK(CALL(&p, 98, DATA, 128, 0, DATA + 8) == -C64_ETIMEDOUT && CALL(&p, 98, DATA, 129, 1) == 0);
	C64_CHECK(CALL(&p, 98, DATA + 1, 0, 0) == -C64_EINVAL && CALL(&p, 98, 0, 0, 0) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 98, DATA, 0, 0, 1) == -C64_EFAULT && CALL(&p, 98, DATA, 9, 0) == -C64_ENOSYS);
	C64_CHECK(CALL(&p, 131, 1, 1, 0) == 0 && CALL(&p, 131, 2, 1, 6) == -C64_ESRCH);
	C64_CHECK(CALL(&p, 131, 1, 1, 10) == -C64_ENOSYS && !p.exited);
	C64_CHECK(CALL(&p, 131, 1, 1, 6) == 0 && p.exited && p.exit_status == 134);
	finish(&p);
}

static void descriptor_control(void) {
	c64_test_begin("descriptor aliasing, standard streams, pipe lifetime, bounds and fault rollback");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	uint8_t b[16];
	C64_CHECK(CALL(&p, 17, DATA, 1) == -C64_ERANGE && CALL(&p, 17, 0, 2) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 17, DATA, 2) == 2 && c64_vm_read(p.vm, DATA, b, 2, nullptr) == C64_OK && !memcmp(b, "/", 2));
	C64_CHECK(CALL(&p, 23, 1) == 3 && CALL(&p, 24, 3, 2, C64_O_CLOEXEC) == 2);
	C64_CHECK(CALL(&p, 25, 2, 1) == 1 && CALL(&p, 25, 3, 1) == 0 && CALL(&p, 25, 2, 2, 0) == 0);
	C64_CHECK(CALL(&p, 25, 3, 0, 100) == 100 && CALL(&p, 25, 3, 1030, 100) == 101);
	C64_CHECK(CALL(&p, 25, 101, 1) == 1 && CALL(&p, 25, 3, 0, C64_FD_LIMIT) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 24, 1, 1, 0) == -C64_EINVAL && CALL(&p, 24, 999, 2, 0) == -C64_EBADF);
	C64_CHECK(CALL(&p, 64, 2, DATA, 1) == 1 && p.streams[0].size == 1 && p.streams[1].size == 0);
	C64_CHECK(CALL(&p, 57, 0) == 0 && CALL(&p, 59, 1, 0) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 59, DATA, 1) == -C64_EINVAL && CALL(&p, 59, DATA, C64_O_CLOEXEC) == 0);
	C64_CHECK(c64_vm_read(p.vm, DATA, b, 8, nullptr) == C64_OK && c64_load_le32(b) == 0 && c64_load_le32(b + 4) == 4);
	C64_CHECK(CALL(&p, 25, 0, 1) == 1 && CALL(&p, 25, 4, 4, C64_O_NONBLOCK) == 0);
	C64_CHECK(CALL(&p, 25, 4, 3) == (1 | C64_O_NONBLOCK) && CALL(&p, 25, 4, 4, UINT64_MAX) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 44, 4, DATA + 128) == 0 && c64_vm_read(p.vm, DATA + 128, b, 8, nullptr) == C64_OK &&
				c64_load_le64(b) == 0x50495045u);
	C64_CHECK(CALL(&p, 44, 1, 1) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 67, 0, DATA, 4, 0) == -C64_ESPIPE && CALL(&p, 68, 4, DATA, 4, 0) == -C64_ESPIPE);
	C64_CHECK(CALL(&p, 63, 0, DATA, 1) == -C64_EAGAIN && CALL(&p, 64, 4, DATA + 4095, 2) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 64, 4, DATA, 8) == 8 && CALL(&p, 63, 0, 0, 8) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 63, 0, DATA + 16, 8) == 8 && c64_vm_read(p.vm, DATA + 16, b, 8, nullptr) == C64_OK &&
				c64_load_le32(b + 4) == 4);
	C64_CHECK(CALL(&p, 23, 4) == 5 && CALL(&p, 57, 4) == 0 && CALL(&p, 63, 0, DATA, 1) == -C64_EAGAIN);
	C64_CHECK(CALL(&p, 57, 5) == 0 && CALL(&p, 63, 0, DATA, 1) == 0);
	C64_CHECK(CALL(&p, 29, 1, 0x5401, DATA) == -C64_ENOTTY && CALL(&p, 29, 99, 0, 0) == -C64_EBADF);
	finish(&p);
}

static void scratch_files(void) {
	c64_test_begin("anonymous scratch files, rooted metadata, directory records and unlink lifetime");
	char name[] = "/tmp/craft64-scratch-XXXXXX";
	C64_REQUIRE(mkdtemp(name) != nullptr);
	int root = c64_root_open(name);
	c64_process p;
	C64_REQUIRE(root >= 0 && mkdirat(root, "tmp", 0700) == 0 && task(&p, root));
	C64_REQUIRE(putfile(root, "original", "keep", 4) && symlinkat("../original", root, "tmp/link") == 0 &&
				linkat(root, "original", root, "tmp/hard", 0) == 0);
	uint8_t b[512];
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/tmp/file", 10, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA, 0xc2) == 3 && CALL(&p, 56, C64_AT_FDCWD, DATA, 0xc2) == -C64_EEXIST);
	C64_CHECK(CALL(&p, 48, C64_AT_FDCWD, DATA, 6) == 0 && CALL(&p, 48, C64_AT_FDCWD, DATA, 8) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 64, 3, DATA, 4) == 4 && CALL(&p, 68, 3, DATA + 5, 4, 0) == 4);
	C64_CHECK(CALL(&p, 23, 3) == 4 && CALL(&p, 62, 4, 0, 1) == 4 && CALL(&p, 62, 4, 0, 0) == 0);
	C64_CHECK(CALL(&p, 63, 3, DATA + 64, 4) == 4 && c64_vm_read(p.vm, DATA + 64, b, 4, nullptr) == C64_OK &&
				!memcmp(b, "file", 4));
	C64_CHECK(CALL(&p, 67, 4, DATA + 64, 1, 0) == 1 && CALL(&p, 62, 3, 0, 1) == 4);
	C64_CHECK(CALL(&p, 68, 3, 1, 3, 0) == -C64_EFAULT && CALL(&p, 68, 3, DATA, 1, C64_IO_LIMIT) == -C64_EFBIG);
	C64_CHECK(CALL(&p, 46, 3, 17) == 0 && CALL(&p, 46, 3, C64_IO_LIMIT + 1) == -C64_EFBIG &&
				CALL(&p, 82, 3) == 0 && CALL(&p, 83, 3) == 0);
	C64_CHECK(CALL(&p, 291, C64_AT_FDCWD, DATA, 0, 0x7ff, DATA + 128) == 0 &&
				c64_vm_read(p.vm, DATA + 128, b, 256, nullptr) == C64_OK && c64_load_le32(b) == 0x7ff &&
				c64_load_le64(b + 40) == 17 && (c64_load_le16(b + 28) & 0170000) == 0100000);
	C64_CHECK(CALL(&p, 291, 3, DATA + 9, 0x1000, 0x80000000, DATA) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 79, 3, DATA + 9, DATA, 0x5000) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 291, 3, DATA + 9, 0x1000, 0, 1) == -C64_EFAULT);
	C64_CHECK(CALL(&p, 43, DATA, DATA + 128) == 0 && CALL(&p, 44, 3, DATA + 248) == 0 &&
				c64_vm_read(p.vm, DATA + 128, b, 240, nullptr) == C64_OK && !memcmp(b, b + 120, 16) &&
				c64_load_le64(b + 8) > 0);
	C64_CHECK(CALL(&p, 43, 1, DATA) == -C64_EFAULT && CALL(&p, 44, 999, DATA) == -C64_EBADF);
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 32, "/tmp", 5, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA + 32, C64_O_DIRECTORY) == 5);
	C64_CHECK(CALL(&p, 61, 5, 1, 100) == -C64_EFAULT && CALL(&p, 61, 5, DATA + 128, 1) == -C64_EINVAL);
	bool found = false;
	for (;;) {
		int64_t n = CALL(&p, 61, 5, DATA + 128, 40);
		C64_REQUIRE(n >= 0 && n <= 40);
		if (!n) break;
		C64_REQUIRE(c64_vm_read(p.vm, DATA + 128, b, (size_t)n, nullptr) == C64_OK);
		size_t rec = c64_load_le16(b + 16);
		C64_REQUIRE(rec == (size_t)n && rec % 8 == 0 && memchr(b + 19, 0, rec - 19));
		if (!strcmp((char *)b + 19, "file")) {
			C64_CHECK(b[18] == 8);
			found = true;
		}
	}
	C64_CHECK(found && CALL(&p, 61, 3, DATA, 64) == -C64_ENOTDIR);
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 32, "/tmp/./file", 12, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 48, 5, DATA + 37, 6) == 0 && CALL(&p, 48, C64_AT_FDCWD, DATA + 32, 6) == 0);
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 32, ".", 2, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 56, 3, DATA + 32, 0) == -C64_ENOTDIR);
	C64_CHECK(CALL(&p, 56, 5, DATA + 5, 0) == 6 && CALL(&p, 68, 6, DATA, 1, 0) == -C64_EBADF);
	C64_CHECK(CALL(&p, 35, 5, DATA + 5, 0) == 0 && CALL(&p, 56, C64_AT_FDCWD, DATA, 0) == -C64_ENOENT &&
				CALL(&p, 67, 6, DATA + 32, 4, 0) == 4);
	const char *forbidden[] = {"/original", "/tmp/link", "/tmp/hard", "/tmp/../original"};
	for (size_t i = 0; i < C64_COUNT(forbidden); ++i) {
		C64_REQUIRE(c64_vm_write(p.vm, DATA, forbidden[i], strlen(forbidden[i]) + 1, nullptr) == C64_OK);
		C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA, 0x242) == -C64_EACCES);
		C64_CHECK(CALL(&p, 35, C64_AT_FDCWD, DATA, 0) == -C64_EROFS);
	}
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/tmp/link", 10, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 291, C64_AT_FDCWD, DATA, 0x100, 0x7ff, DATA + 128) == 0 &&
				c64_vm_read(p.vm, DATA + 128, b, 256, nullptr) == C64_OK && (c64_load_le16(b + 28) & 0170000) == 0120000);
	C64_CHECK(contains(root, "original", 'k'));
	finish(&p);
	C64_CHECK(unlinkat(root, "tmp/link", 0) == 0 && unlinkat(root, "tmp/hard", 0) == 0 &&
				unlinkat(root, "original", 0) == 0 && unlinkat(root, "tmp", AT_REMOVEDIR) == 0);
	close(root);
	C64_CHECK(rmdir(name) == 0);
}

static void remapping(void) {
	c64_test_begin("private mmap grow, move, shrink, discard, collision and overflow");
	c64_process p;
	C64_REQUIRE(task(&p, -1));
	int64_t mapped = CALL(&p, 222, 0, 4096, 3, 0x22, UINT64_MAX, 0);
	C64_REQUIRE(mapped > 0);
	uint64_t addr = (uint64_t)mapped;
	C64_CHECK(CALL(&p, 216, addr, 4096, 8192, 0) == mapped &&
				CALL(&p, 222, addr + 8192, 4096, 1, 0x32, UINT64_MAX, 0) == mapped + 8192);
	C64_REQUIRE(c64_vm_write(p.vm, addr + 4095, "ab", 2, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 216, addr, 8192, 12288, 0) == -C64_ENOMEM &&
				CALL(&p, 216, addr, 8192, UINT64_MAX, 1) == -C64_ENOMEM);
	int64_t moved = CALL(&p, 216, addr, 8192, 12288, 1);
	C64_REQUIRE(moved > 0 && moved != mapped);
	addr = (uint64_t)moved;
	uint8_t b[2];
	C64_CHECK(!c64_vm_page_generation(p.vm, (uint64_t)mapped) &&
				c64_vm_read(p.vm, addr + 4095, b, 2, nullptr) == C64_OK && !memcmp(b, "ab", 2));
	C64_CHECK(c64_vm_read(p.vm, addr + 8192, b, 2, nullptr) == C64_OK && !c64_load_le16(b));
	C64_CHECK(CALL(&p, 216, addr, 12288, 8192, 0) == moved && !c64_vm_page_generation(p.vm, addr + 8192));
	C64_CHECK(CALL(&p, 216, addr, 8192, 16384, 3, addr) == -C64_EINVAL && CALL(&p, 216, addr + 1, 8, 8, 0) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 233, addr, 8192, 2) == 0 && CALL(&p, 233, addr, 8192, 4) == 0 &&
				c64_vm_read(p.vm, addr + 4095, b, 2, nullptr) == C64_OK && !c64_load_le16(b));
	C64_CHECK(CALL(&p, 233, addr, 12288, 0) == -C64_ENOMEM && CALL(&p, 233, DATA, 1, 4) == -C64_EINVAL &&
				CALL(&p, 233, addr, 4096, 99) == -C64_EINVAL);
	C64_CHECK(CALL(&p, 216, addr, 12288, 4096, 0) == -C64_EFAULT);
	C64_REQUIRE(c64_vm_write(p.vm, addr, "xy", 2, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 216, addr, 8192, 4096, 3, (uint64_t)mapped + 8192) == mapped + 8192);
	C64_CHECK(!c64_vm_page_generation(p.vm, addr) &&
				c64_vm_read(p.vm, (uint64_t)mapped + 8192, b, 2, nullptr) == C64_OK && !memcmp(b, "xy", 2));
	finish(&p);
}

static void proc_exe_and_readv(void) {
	c64_test_begin("/proc/self/exe open, readlinkat, readv and read-only shared mmap");
	int root = c64_root_open("tests/fixtures/rootfs");
	int exe = openat(root, "probe.txt", O_RDONLY | O_CLOEXEC);
	c64_process p;
	C64_REQUIRE(root >= 0 && exe >= 0 && task(&p, root));
	p.exe_fd = exe;
	p.exe_path = "/opt/weixin/app";
	C64_REQUIRE(c64_vm_write(p.vm, DATA, "/proc/self/exe", 15, nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 78, C64_AT_FDCWD, DATA, DATA + 64, 32) == 15);
	uint8_t out[32] = {0};
	C64_CHECK(c64_vm_read(p.vm, DATA + 64, out, 15, nullptr) == C64_OK &&
				!memcmp(out, "/opt/weixin/app", 15));
	C64_CHECK(CALL(&p, 56, C64_AT_FDCWD, DATA, 1) == -C64_EROFS);
	int64_t fd = CALL(&p, 56, C64_AT_FDCWD, DATA, 0);
	C64_REQUIRE(fd == 3);
	uint8_t iov[32];
	c64_store_le64(iov + 0, DATA + 128);
	c64_store_le64(iov + 8, 3);
	c64_store_le64(iov + 16, DATA + 160);
	c64_store_le64(iov + 24, 3);
	C64_REQUIRE(c64_vm_write(p.vm, DATA + 256, iov, sizeof(iov), nullptr) == C64_OK);
	C64_CHECK(CALL(&p, 65, (uint64_t)fd, DATA + 256, 2) == 6);
	C64_CHECK(c64_vm_read(p.vm, DATA + 128, out, 3, nullptr) == C64_OK &&
				c64_vm_read(p.vm, DATA + 160, out + 3, 3, nullptr) == C64_OK &&
				!memcmp(out, "craft6", 6));
	int64_t mapped = CALL(&p, 222, 0, 4096, 1, 1, (uint64_t)fd, 0);
	C64_REQUIRE(mapped > 0);
	C64_CHECK(c64_vm_read(p.vm, (uint64_t)mapped, out, 6, nullptr) == C64_OK &&
				!memcmp(out, "craft6", 6));
	C64_CHECK(CALL(&p, 222, 0, 4096, 3, 1, (uint64_t)fd, 0) == -C64_EINVAL);
	close(exe);
	finish(&p);
}

static const c64_host_sym_desc *find_cpu_sym(const char *lib, const char *sym) {
	size_t n = 0;
	const c64_host_lib_desc *libs = c64_cpu_lib_descs(&n);
	for (size_t i = 0; i < n; ++i) {
		if (strcmp(libs[i].soname_prefix, lib) != 0)
			continue;
		for (size_t j = 0; j < libs[i].sym_count; ++j)
			if (strcmp(libs[i].syms[j].name, sym) == 0)
				return &libs[i].syms[j];
	}
	return nullptr;
}

static void cpu_thunk_crypto_wrappers(void) {
	c64_test_begin("cpu_crypto host thunks execute MD5, EVP_Q_digest, PBKDF2 and Base64");
	const c64_host_sym_desc *d_enc = find_cpu_sym("libcrypto.so", "EVP_EncodeBlock");
	const c64_host_sym_desc *d_dec = find_cpu_sym("libcrypto.so", "EVP_DecodeBlock");
	const c64_host_sym_desc *d_pbk = find_cpu_sym("libcrypto.so", "PKCS5_PBKDF2_HMAC_SHA1");
	const c64_host_sym_desc *d_qdg = find_cpu_sym("libcrypto.so", "EVP_Q_digest");
	const c64_host_sym_desc *d_lz = find_cpu_sym("liblzma.so", "lzma_stream_buffer_decode");
	C64_REQUIRE(d_enc && d_dec && d_pbk && d_qdg && d_lz);
	void *hdl = c64_dlopen("libcrypto.so.3");
	if (!hdl)
		return;
	void *s_enc = c64_dlsym(hdl, "EVP_EncodeBlock");
	void *s_dec = c64_dlsym(hdl, "EVP_DecodeBlock");
	void *s_pbk = c64_dlsym(hdl, "PKCS5_PBKDF2_HMAC_SHA1");
	void *s_qdg = c64_dlsym(hdl, "EVP_Q_digest");
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{0x40000}, {C64_PAGE_SIZE}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	c64_guest_context ctx = {0};
	c64_native_frame f = {.ctx = &ctx, .vm = vm, .bias = vm->direct.bias};
	if (s_enc && s_dec) {
		const char msg[] = "craft64!";
		C64_REQUIRE(c64_vm_write(vm, 0x40000, msg, 8, nullptr) == C64_OK);
		ctx.x[0] = 0x40100;
		ctx.x[1] = 0x40000;
		ctx.x[2] = 8;
		C64_CHECK(d_enc->custom(&f, s_enc) == 1 && ctx.x[0] == 12);
		char b64[16] = {0};
		C64_REQUIRE(c64_vm_read(vm, 0x40100, b64, 13, nullptr) == C64_OK);
		C64_CHECK(strcmp(b64, "Y3JhZnQ2NCE=") == 0);
		ctx.x[0] = 0x40200;
		ctx.x[1] = 0x40100;
		ctx.x[2] = 12;
		C64_CHECK(d_dec->custom(&f, s_dec) == 1 && ctx.x[0] == 9);
		char dec[16] = {0};
		C64_REQUIRE(c64_vm_read(vm, 0x40200, dec, 8, nullptr) == C64_OK);
		C64_CHECK(memcmp(dec, msg, 8) == 0);
	}
	if (s_pbk) {
		/* RFC 6070 vector: pass="password", salt="salt", iter=1, dkLen=20. */
		static const uint8_t want[20] = {
			0x0c, 0x60, 0xc8, 0x0f, 0x96, 0x1f, 0x0e, 0x71, 0xf3, 0xa9,
			0xb5, 0x24, 0xaf, 0x60, 0x12, 0x06, 0x2f, 0xe0, 0x37, 0xa6,
		};
		C64_REQUIRE(c64_vm_write(vm, 0x40300, "password", 9, nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_write(vm, 0x40340, "salt", 4, nullptr) == C64_OK);
		ctx.x[0] = 0x40300;
		ctx.x[1] = (uint64_t)(int64_t)-1;
		ctx.x[2] = 0x40340;
		ctx.x[3] = 4;
		ctx.x[4] = 1;
		ctx.x[5] = 20;
		ctx.x[6] = 0x40380;
		C64_CHECK(d_pbk->custom(&f, s_pbk) == 1 && ctx.x[0] == 1);
		uint8_t got[20] = {0};
		C64_REQUIRE(c64_vm_read(vm, 0x40380, got, sizeof(got), nullptr) == C64_OK);
		C64_CHECK(memcmp(got, want, sizeof(want)) == 0);
	}
	if (s_qdg) {
		/* SHA-256("abc") via OpenSSL 3 EVP_Q_digest. */
		static const uint8_t want[32] = {
			0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
			0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
			0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
		};
		C64_REQUIRE(c64_vm_write(vm, 0x40400, "SHA256", 7, nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_write(vm, 0x40420, "abc", 3, nullptr) == C64_OK);
		ctx.x[0] = 0;
		ctx.x[1] = 0x40400;
		ctx.x[2] = 0;
		ctx.x[3] = 0x40420;
		ctx.x[4] = 3;
		ctx.x[5] = 0x40480;
		ctx.x[6] = 0x40500;
		C64_CHECK(d_qdg->custom(&f, s_qdg) == 1 && ctx.x[0] == 1);
		uint8_t got[32] = {0};
		size_t mdlen = 0;
		C64_REQUIRE(c64_vm_read(vm, 0x40480, got, sizeof(got), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_read(vm, 0x40500, &mdlen, sizeof(mdlen), nullptr) == C64_OK);
		C64_CHECK(mdlen == 32 && memcmp(got, want, sizeof(want)) == 0);
	}
	c64_vm_destroy(vm);
	c64_dlclose(hdl);
}

void c64_test_linux(void) {
	identity_and_clocks();
	signal_state();
	descriptor_control();
	scratch_files();
	remapping();
	proc_exe_and_readv();
	containment();
	files();
	output();
	time_and_process();
	virtual_memory();
	mapped_file();
	registered_extensions();
	library_run();
	interpreter_path();
	tls();
	cpu_thunk_crypto_wrappers();
}
