#include "bridge/graphics/internal.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct gbm_device_entry {
	void *device;
	int guest_fd;
	int host_fd;
	struct gbm_device_entry *next;
} gbm_device_entry;

static pthread_mutex_t gbm_devices_lock = PTHREAD_MUTEX_INITIALIZER;
static gbm_device_entry *gbm_devices;

static uint64_t create_device(c64_native_frame *frame, void *symbol) {
	int guest_fd = (int32_t)frame->ctx->x[0];
	gbm_device_entry *entry = malloc(sizeof(*entry));
	if (!entry) {
		frame->ctx->x[0] = 0;
		return 1;
	}
	int fd = c64_thunk_dup_guest_fd(guest_fd);
	void *device = nullptr;
	if (fd >= 0) {
		void *(*create)(int);
		memcpy(&create, &symbol, sizeof(create));
		device = create(fd);
		if (!device)
			close(fd);
	}
	if (device) {
		pthread_mutex_lock(&gbm_devices_lock);
		*entry = (gbm_device_entry){device, guest_fd, fd, gbm_devices};
		gbm_devices = entry;
		pthread_mutex_unlock(&gbm_devices_lock);
	} else {
		free(entry);
	}
	frame->ctx->x[0] = (uintptr_t)device;
	return 1;
}

static uint64_t destroy_device(c64_native_frame *frame, void *symbol) {
	void *device = (void *)(uintptr_t)frame->ctx->x[0];
	if (!device)
		return 1;
	pthread_mutex_lock(&gbm_devices_lock);
	gbm_device_entry **link = &gbm_devices;
	while (*link && (*link)->device != device)
		link = &(*link)->next;
	gbm_device_entry *entry = *link;
	if (entry)
		*link = entry->next;
	pthread_mutex_unlock(&gbm_devices_lock);
	if (!entry)
		return 1;
	void (*destroy)(void *);
	memcpy(&destroy, &symbol, sizeof(destroy));
	destroy(device);
	close(entry->host_fd);
	free(entry);
	return 1;
}

static uint64_t device_get_fd(c64_native_frame *frame, void *symbol) {
	(void)symbol;
	void *device = (void *)(uintptr_t)frame->ctx->x[0];
	int fd = -1;
	pthread_mutex_lock(&gbm_devices_lock);
	for (gbm_device_entry *entry = gbm_devices; entry; entry = entry->next) {
		if (entry->device == device) {
			fd = entry->guest_fd;
			break;
		}
	}
	pthread_mutex_unlock(&gbm_devices_lock);
	if (c64_gfx_trace_enabled())
		fprintf(stderr, "[c64-gfx] gbm_device_get_fd guest=%d\n", fd);
	frame->ctx->x[0] = (uint64_t)(int64_t)fd;
	return 1;
}

static uint64_t allocate_modifiers(c64_native_frame *frame, void *symbol, bool with_flags) {
	uint32_t count = (uint32_t)frame->ctx->x[5];
	uint64_t mods[256];
	const uint64_t *mods_ptr = nullptr;
	void *buffer = nullptr;
	bool valid = true;
	if (count) {
		valid = count <= sizeof(mods) / sizeof(*mods) && frame->ctx->x[4] &&
			c64_vm_read(frame->vm, frame->ctx->x[4], mods, count * sizeof(*mods), nullptr) == C64_OK;
		mods_ptr = mods;
	}
	if (valid) {
		void *device = (void *)(uintptr_t)frame->ctx->x[0];
		uint32_t width = (uint32_t)frame->ctx->x[1], height = (uint32_t)frame->ctx->x[2];
		uint32_t format = (uint32_t)frame->ctx->x[3];
		if (with_flags) {
			void *(*create)(void *, uint32_t, uint32_t, uint32_t, const uint64_t *, unsigned, uint32_t);
			memcpy(&create, &symbol, sizeof(create));
			buffer = create(device, width, height, format, mods_ptr, count, (uint32_t)frame->ctx->x[6]);
		} else {
			void *(*create)(void *, uint32_t, uint32_t, uint32_t, const uint64_t *, unsigned);
			memcpy(&create, &symbol, sizeof(create));
			buffer = create(device, width, height, format, mods_ptr, count);
		}
	}
	frame->ctx->x[0] = (uintptr_t)buffer;
	return 1;
}

static uint64_t create_modifiers(c64_native_frame *frame, void *symbol) {
	return allocate_modifiers(frame, symbol, false);
}

static uint64_t create_modifiers2(c64_native_frame *frame, void *symbol) {
	return allocate_modifiers(frame, symbol, true);
}

static uint64_t install_export(c64_native_frame *frame, int plane, int fd) {
	int export_error = fd < 0 ? errno : 0;
	int guest_fd = c64_thunk_install_host_fd(fd);
	int install_error = fd >= 0 && guest_fd < 0 ? errno : 0;
	if (c64_gfx_trace_enabled())
		fprintf(stderr, "[c64-gfx] gbm export plane=%d host=%d guest=%d export_errno=%d install_errno=%d\n",
			plane, fd, guest_fd, export_error, install_error);
	frame->ctx->x[0] = (uint64_t)(int64_t)guest_fd;
	return 1;
}

static uint64_t export_fd(c64_native_frame *frame, void *symbol) {
	int (*get_fd)(void *);
	memcpy(&get_fd, &symbol, sizeof(get_fd));
	errno = 0;
	return install_export(frame, -1, get_fd((void *)(uintptr_t)frame->ctx->x[0]));
}

static uint64_t export_plane_fd(c64_native_frame *frame, void *symbol) {
	int (*get_fd)(void *, int);
	memcpy(&get_fd, &symbol, sizeof(get_fd));
	int plane = (int32_t)frame->ctx->x[1];
	errno = 0;
	return install_export(frame, plane, get_fd((void *)(uintptr_t)frame->ctx->x[0], plane));
}

enum {
	C64_GBM_IMPORT_FD = 0x5503,
	C64_GBM_IMPORT_FD_MODIFIER = 0x5504,
	C64_GBM_MAX_PLANES = 4,
};

struct gbm_fd_import {
	int32_t fd;
	uint32_t width, height, stride, format;
};

struct gbm_modifier_import {
	uint32_t width, height, format, num_fds;
	int32_t fds[C64_GBM_MAX_PLANES];
	int32_t strides[C64_GBM_MAX_PLANES];
	int32_t offsets[C64_GBM_MAX_PLANES];
	uint64_t modifier;
};

struct gbm_format_name_desc {
	char name[5];
};

static_assert(sizeof(struct gbm_fd_import) == 20);
static_assert(sizeof(struct gbm_modifier_import) == 72);
static_assert(sizeof(struct gbm_format_name_desc) == 5);

static uint64_t import_buffer(c64_native_frame *frame, void *symbol) {
	void *device = (void *)(uintptr_t)frame->ctx->x[0];
	uint32_t type = (uint32_t)frame->ctx->x[1];
	uint64_t address = frame->ctx->x[2];
	uint32_t flags = (uint32_t)frame->ctx->x[3];
	bool trace = c64_gfx_trace_enabled();
	frame->ctx->x[0] = 0;
	if (!device || !address) {
		if (trace)
			fprintf(stderr, "[c64-gfx] gbm_bo_import invalid request type=%#x\n", type);
		return 1;
	}
	if (type == C64_GBM_IMPORT_FD) {
		struct gbm_fd_import data = {0};
		if (c64_vm_read(frame->vm, address, &data, sizeof(data), nullptr) != C64_OK)
			return 1;
		int fd = c64_thunk_dup_guest_fd(data.fd);
		if (fd < 0) {
			if (trace)
				fprintf(stderr, "[c64-gfx] gbm_bo_import guest fd=%d dup failed errno=%d\n",
					data.fd, errno);
			return 1;
		}
		data.fd = fd;
		void *(*import)(void *, uint32_t, void *, uint32_t);
		memcpy(&import, &symbol, sizeof(import));
		errno = 0;
		frame->ctx->x[0] = (uintptr_t)import(device, type, &data, flags);
		if (trace)
			fprintf(stderr, "[c64-gfx] gbm_bo_import fd ok=%d errno=%d %ux%u format=%#x flags=%#x stride=%u\n",
				frame->ctx->x[0] != 0, errno, data.width, data.height, data.format, flags, data.stride);
		close(fd);
		return 1;
	}
	struct gbm_modifier_import data = {0};
	if (type != C64_GBM_IMPORT_FD_MODIFIER ||
		c64_vm_read(frame->vm, address, &data, sizeof(data), nullptr) != C64_OK ||
		!data.num_fds || data.num_fds > C64_GBM_MAX_PLANES) {
		if (trace)
			fprintf(stderr, "[c64-gfx] gbm_bo_import invalid request type=%#x count=%u\n",
				type, data.num_fds);
		return 1;
	}

	uint32_t count = 0;
	for (; count < data.num_fds; ++count) {
		int fd = c64_thunk_dup_guest_fd(data.fds[count]);
		if (fd < 0) {
			if (trace)
				fprintf(stderr, "[c64-gfx] gbm_bo_import guest fd=%d plane=%u dup failed errno=%d\n",
					data.fds[count], count, errno);
			break;
		}
		data.fds[count] = fd;
	}
	if (count == data.num_fds) {
		void *(*import)(void *, uint32_t, void *, uint32_t);
		memcpy(&import, &symbol, sizeof(import));
		errno = 0;
		frame->ctx->x[0] = (uintptr_t)import(device, type, &data, flags);
		if (trace)
			fprintf(stderr, "[c64-gfx] gbm_bo_import native ok=%d errno=%d %ux%u format=%#x flags=%#x planes=%u stride0=%d offset0=%d modifier=%#" PRIx64 "\n",
				frame->ctx->x[0] != 0, errno, data.width, data.height, data.format, flags,
				data.num_fds, data.strides[0], data.offsets[0], data.modifier);
	}
	while (count)
		close(data.fds[--count]);
	return 1;
}

static uint64_t format_get_name(c64_native_frame *frame, void *symbol) {
	uint32_t format = (uint32_t)frame->ctx->x[0];
	uint64_t desc_addr = frame->ctx->x[1];
	frame->ctx->x[0] = 0;
	if (!desc_addr)
		return 1;
	struct gbm_format_name_desc desc = {0};
	char *(*get_name)(uint32_t, void *);
	memcpy(&get_name, &symbol, sizeof(get_name));
	char *res = get_name(format, &desc);
	if (res && c64_vm_write(frame->vm, desc_addr, &desc, sizeof(desc), nullptr) == C64_OK)
		frame->ctx->x[0] = desc_addr;
	return 1;
}

static uint64_t unsupported_zero(c64_native_frame *frame, void *symbol) {
	(void)symbol;
	frame->ctx->x[0] = 0;
	return 1;
}

static uint64_t unsupported_negative(c64_native_frame *frame, void *symbol) {
	(void)symbol;
	frame->ctx->x[0] = UINT64_MAX;
	return 1;
}

static const c64_host_sym_desc gbm_syms[] = {
	{"gbm_create_device", nullptr, create_device, false},
	{"gbm_device_destroy", nullptr, destroy_device, false},
	{"gbm_device_get_backend_name", "s:l", nullptr, false},
	{"gbm_device_get_fd", nullptr, device_get_fd, false},
	{"gbm_device_is_format_supported", "i:luu", nullptr, false},
	{"gbm_device_get_format_modifier_plane_count", "i:lul", nullptr, false},
	{"gbm_bo_create", "l:luuuu", nullptr, false},
	{"gbm_bo_create_with_modifiers", nullptr, create_modifiers, false},
	{"gbm_bo_create_with_modifiers2", nullptr, create_modifiers2, false},
	{"gbm_bo_import", nullptr, import_buffer, false},
	{"gbm_bo_destroy", "v:l", nullptr, false},
	{"gbm_bo_get_bpp", "u:l", nullptr, false},
	{"gbm_bo_get_device", "l:l", nullptr, false},
	{"gbm_bo_get_fd", nullptr, export_fd, false},
	{"gbm_bo_get_fd_for_plane", nullptr, export_plane_fd, false},
	{"gbm_bo_get_format", "u:l", nullptr, false},
	{"gbm_bo_get_handle", "l:l", nullptr, false},
	{"gbm_bo_get_handle_for_plane", "l:li", nullptr, false},
	{"gbm_bo_get_height", "u:l", nullptr, false},
	{"gbm_bo_get_modifier", "l:l", nullptr, false},
	{"gbm_bo_get_offset", "u:li", nullptr, false},
	{"gbm_bo_get_plane_count", "i:l", nullptr, false},
	{"gbm_bo_get_stride", "u:l", nullptr, false},
	{"gbm_bo_get_stride_for_plane", "u:li", nullptr, false},
	{"gbm_bo_get_user_data", nullptr, unsupported_zero, false},
	{"gbm_bo_get_width", "u:l", nullptr, false},
	{"gbm_bo_map", nullptr, unsupported_zero, false},
	{"gbm_bo_set_user_data", nullptr, unsupported_zero, false},
	{"gbm_bo_unmap", nullptr, unsupported_zero, false},
	{"gbm_bo_write", nullptr, unsupported_negative, false},
	{"gbm_format_get_name", nullptr, format_get_name, false},
	{"gbm_surface_create", nullptr, unsupported_zero, false},
	{"gbm_surface_create_with_modifiers", nullptr, unsupported_zero, false},
	{"gbm_surface_create_with_modifiers2", nullptr, unsupported_zero, false},
	{"gbm_surface_destroy", nullptr, unsupported_zero, false},
	{"gbm_surface_has_free_buffers", nullptr, unsupported_zero, false},
	{"gbm_surface_lock_front_buffer", nullptr, unsupported_zero, false},
	{"gbm_surface_release_buffer", nullptr, unsupported_zero, false},
};

const c64_host_sym_desc *c64_graphics_gbm_syms(size_t *count) {
	*count = sizeof(gbm_syms) / sizeof(*gbm_syms);
	return gbm_syms;
}
