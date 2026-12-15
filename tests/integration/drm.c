#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct drm_cap { uint64_t capability, value; };
struct drm_dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct drm_map { uint32_t handle, pad; uint64_t offset; };
struct drm_prime { uint32_t handle, flags; int32_t fd; };
struct drm_close { uint32_t handle, pad; };
struct drm_version {
	int32_t major, minor, patchlevel;
	uint64_t name_len;
	char *name;
	uint64_t date_len;
	char *date;
	uint64_t desc_len;
	char *desc;
};

#define GET_VERSION _IOWR('d', 0x00, struct drm_version)
#define GET_CAP _IOWR('d', 0x0c, struct drm_cap)
#define CREATE_DUMB _IOWR('d', 0xb2, struct drm_dumb)
#define MAP_DUMB _IOWR('d', 0xb3, struct drm_map)
#define DESTROY_DUMB _IOWR('d', 0xb4, uint32_t)
#define EXPORT_PRIME _IOWR('d', 0x2d, struct drm_prime)
#define IMPORT_PRIME _IOWR('d', 0x2e, struct drm_prime)
#define CLOSE_GEM _IOW('d', 0x09, struct drm_close)

int main(int argc, char **argv) {
	assert(argc == 1 || argc == 2);
	int next_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	assert(next_fd >= 0);
	struct drm_cap cap = {.capability = 1};
	assert(ioctl(next_fd, GET_CAP, &cap) == -1 && errno == ENOTTY);
	assert(close(next_fd) == 0);
	if (argc == 1) {
		puts("DRM non-device rejection passed");
		return 0;
	}
	int display = open(argv[1], O_RDWR | O_CLOEXEC);
	int importer = open(argv[1], O_RDWR | O_CLOEXEC);
	assert(display >= 0 && importer >= 0);
	struct drm_version ver = {0};
	assert(ioctl(display, GET_VERSION, &ver) == 0 && ver.name_len > 0 && ver.name_len < 256);
	char ver_name[256] = {0};
	ver.name = ver_name;
	ver.date_len = 0;
	ver.desc_len = 0;
	assert(ioctl(display, GET_VERSION, &ver) == 0 && ver_name[0] != '\0');
	assert(ioctl(display, GET_CAP, &cap) == 0 && cap.value == 1);
	assert(ioctl(display, CREATE_DUMB, (void *)0) == -1 && errno == EFAULT);
	struct drm_dumb buffer = {.height = 64, .width = 64, .bpp = 32};
	assert(ioctl(display, CREATE_DUMB, &buffer) == 0 && buffer.size >= sizeof(uint32_t));
	struct drm_map map = {.handle = buffer.handle};
	assert(ioctl(display, MAP_DUMB, &map) == 0);
	uint32_t *write_map = mmap(NULL, buffer.size, PROT_READ | PROT_WRITE, MAP_SHARED, display, (off_t)map.offset);
	const volatile uint32_t *read_map = mmap(NULL, buffer.size, PROT_READ, MAP_SHARED, display, (off_t)map.offset);
	assert(write_map != MAP_FAILED && read_map != MAP_FAILED);
	*write_map = UINT32_C(0x44332211);
	assert(*read_map == UINT32_C(0x44332211));
	assert(munmap((void *)read_map, buffer.size) == 0);
	assert(munmap(write_map, buffer.size) == 0);
	struct drm_prime prime = {.handle = buffer.handle, .flags = O_CLOEXEC | O_RDWR, .fd = -1};
	next_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	assert(next_fd >= 0 && close(next_fd) == 0);
	size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
	struct drm_prime *readonly = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(readonly != MAP_FAILED);
	*readonly = prime;
	assert(mprotect(readonly, page_size, PROT_READ) == 0);
	assert(ioctl(display, EXPORT_PRIME, readonly) == -1 && errno == EFAULT);
	assert(munmap(readonly, page_size) == 0);
	assert(ioctl(display, EXPORT_PRIME, &prime) == 0 && prime.fd == next_fd);
	assert(fcntl(prime.fd, F_GETFD) == FD_CLOEXEC);
	struct drm_prime imported = {.fd = prime.fd};
	assert(ioctl(importer, IMPORT_PRIME, &imported) == 0);
	struct drm_close gem = {.handle = imported.handle};
	assert(ioctl(importer, CLOSE_GEM, &gem) == 0);
	assert(close(prime.fd) == 0);
	assert(ioctl(display, DESTROY_DUMB, &buffer.handle) == 0);
	assert(close(importer) == 0 && close(display) == 0);
	puts("DRM dumb buffer and PRIME lifecycle passed");
	return 0;
}
