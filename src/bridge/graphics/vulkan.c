#define _GNU_SOURCE
#include "bridge/graphics/internal.h"

static uint64_t thunk_vk_get_proc_addr(c64_native_frame *f, void *host_sym) {
	uint64_t handle = f->ctx->x[0];
	char nbuf[256];
	const char *name = nullptr;
	if (!c64_gfx_read_cstr(f, f->ctx->x[1], nbuf, sizeof(nbuf), &name) || !name)
		return 0;
	void *(*fn)(void *, const char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *resolved = fn((void *)(uintptr_t)handle, name);
	if (!resolved) {
		f->ctx->x[0] = 0;
		return 1;
	}
	const c64_host_sym_desc *desc = c64_graphics_find_vk_sym(name);
	if (!desc || (f->bias != 0 && (desc->flags & C64_HOST_EXACT_VA) != 0)) {
		f->ctx->x[0] = 0;
		return 1;
	}
	f->ctx->x[0] = c64_thunk_alloc_dynamic_stub(f->vm, resolved, desc);
	return 1;
}

/* --- Vulkan Custom Marshallers (Reverse Callbacks & High-VA Enumeration) --- */

typedef struct {
	void *pUserData;
	void *pfnAllocation;
	void *pfnReallocation;
	void *pfnFree;
	void *pfnInternalAllocation;
	void *pfnInternalFree;
} host_vk_alloc_cbs;

static bool wrap_vk_alloc_cbs(c64_native_frame *f, uint64_t gaddr, host_vk_alloc_cbs *out) {
	if (!gaddr)
		return true;
	const uint64_t *raw = c64_thunk_g2h(f, gaddr, sizeof(host_vk_alloc_cbs), false);
	if (!raw)
		return false;
	out->pUserData = (void *)(uintptr_t)raw[0];
	out->pfnAllocation = raw[1] ? c64_thunk_callback_alloc(f->vm, raw[1]) : nullptr;
	out->pfnReallocation = raw[2] ? c64_thunk_callback_alloc(f->vm, raw[2]) : nullptr;
	out->pfnFree = raw[3] ? c64_thunk_callback_alloc(f->vm, raw[3]) : nullptr;
	out->pfnInternalAllocation = raw[4] ? c64_thunk_callback_alloc(f->vm, raw[4]) : nullptr;
	out->pfnInternalFree = raw[5] ? c64_thunk_callback_alloc(f->vm, raw[5]) : nullptr;
	if ((raw[1] && !out->pfnAllocation) || (raw[2] && !out->pfnReallocation) ||
		(raw[3] && !out->pfnFree))
		return false;
	return true;
}

static uint64_t vk_enum_bounce(c64_native_frame *f, void *host_sym, bool has_handle,
								bool has_layer, bool returns_int, size_t elem_size) {
	unsigned arg = 0;
	uint64_t handle = has_handle ? f->ctx->x[arg++] : 0;
	uint64_t layer_g = has_layer ? f->ctx->x[arg++] : 0;
	uint64_t count_g = f->ctx->x[arg++];
	uint64_t arr_g = f->ctx->x[arg];
	const char *layer = nullptr;
	char layer_buf[256];
	if (layer_g && !c64_gfx_read_cstr(f, layer_g, layer_buf, sizeof(layer_buf), &layer))
		return 0;
	uint32_t count = 0;
	if (count_g && c64_vm_read(f->vm, count_g, &count, sizeof(count), nullptr) != C64_OK)
		return 0;
	void *direct_arr = nullptr;
	void *bounce = nullptr;
	size_t bytes = 0;
	if (arr_g && count) {
		if (count > 65536u || elem_size > SIZE_MAX / count)
			return 0;
		bytes = (size_t)count * elem_size;
		direct_arr = c64_thunk_g2h(f, arr_g, bytes, true);
		if (!direct_arr) {
			bounce = malloc(bytes);
			if (!bounce)
				return 0;
		}
	}
	void *out_arr = direct_arr ? direct_arr : bounce;
	int32_t rc = 0;
	if (!has_handle && has_layer) {
		int32_t (*fn)(const char *, uint32_t *, void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn(layer, count_g ? &count : nullptr, out_arr);
	} else if (!has_handle && !has_layer) {
		int32_t (*fn)(uint32_t *, void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn(count_g ? &count : nullptr, out_arr);
	} else if (has_handle && has_layer) {
		int32_t (*fn)(void *, const char *, uint32_t *, void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn((void *)(uintptr_t)handle, layer, count_g ? &count : nullptr, out_arr);
	} else if (returns_int) {
		int32_t (*fn)(void *, uint32_t *, void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		rc = fn((void *)(uintptr_t)handle, count_g ? &count : nullptr, out_arr);
	} else {
		void (*fn)(void *, uint32_t *, void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		fn((void *)(uintptr_t)handle, count_g ? &count : nullptr, out_arr);
	}
	if (bounce) {
		if ((!returns_int || rc >= 0) && count) {
			size_t write_bytes = (size_t)count * elem_size;
			if (write_bytes > bytes)
				write_bytes = bytes;
			(void)c64_vm_write(f->vm, arr_g, bounce, write_bytes, nullptr);
		}
		free(bounce);
	}
	if (count_g)
		(void)c64_vm_write(f->vm, count_g, &count, sizeof(count), nullptr);
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	if (returns_int)
		f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_vk_enum_inst_ext(c64_native_frame *f, void *s) {
	return vk_enum_bounce(f, s, false, true, true, 260);
}
static uint64_t thunk_vk_enum_inst_layer(c64_native_frame *f, void *s) {
	return vk_enum_bounce(f, s, false, false, true, 520);
}
static uint64_t thunk_vk_enum_dev_ext(c64_native_frame *f, void *s) {
	return vk_enum_bounce(f, s, true, true, true, 260);
}
static uint64_t thunk_vk_enum_dev_layer(c64_native_frame *f, void *s) {
	return vk_enum_bounce(f, s, true, false, true, 520);
}
static uint64_t thunk_vk_enum_phys_devs(c64_native_frame *f, void *s) {
	return vk_enum_bounce(f, s, true, false, true, 8);
}
static uint64_t thunk_vk_get_queue_props(c64_native_frame *f, void *s) {
	return vk_enum_bounce(f, s, true, false, false, 24);
}

typedef struct {
	uint32_t sType;
	uint32_t pad0;
	uint64_t pNext;
	uint32_t flags;
	uint32_t pad1;
	uint64_t pApplicationInfo;
	uint32_t enabledLayerCount;
	uint32_t pad2;
	uint64_t ppEnabledLayerNames;
	uint32_t enabledExtensionCount;
	uint32_t pad3;
	uint64_t ppEnabledExtensionNames;
} guest_vk_inst_ci;

static bool marshal_cstr_array(c64_native_frame *f, uint64_t arr_g, uint32_t count,
								const char **out_ptrs, char *str_pool, size_t pool_sz) {
	if (!count)
		return true;
	if (!arr_g || count > 256)
		return false;
	size_t pos = 0;
	for (uint32_t i = 0; i < count; ++i) {
		uint64_t sp = 0;
		if (c64_vm_read(f->vm, arr_g + (uint64_t)i * 8u, &sp, sizeof(sp), nullptr) != C64_OK)
			return false;
		if (!sp) {
			out_ptrs[i] = nullptr;
			continue;
		}
		const char *direct = c64_thunk_g2h(f, sp, 0, false);
		if (direct && sp < c64_vm_aperture(f->vm)) {
			out_ptrs[i] = direct;
			continue;
		}
		out_ptrs[i] = str_pool + pos;
		while (pos < pool_sz) {
			uint8_t b = 0;
			if (c64_vm_read(f->vm, sp++, &b, 1, nullptr) != C64_OK)
				return false;
			str_pool[pos++] = (char)b;
			if (!b)
				break;
		}
		if (pos == pool_sz && str_pool[pos - 1] != '\0')
			return false;
	}
	return true;
}

static uint64_t thunk_vk_create_instance(c64_native_frame *f, void *host_sym) {
	if (f->bias != 0)
		return 0;
	guest_vk_inst_ci ci;
	if (!f->ctx->x[0] || !f->ctx->x[2] ||
		c64_vm_read(f->vm, f->ctx->x[0], &ci, sizeof(ci), nullptr) != C64_OK)
		return 0;
	uint64_t ap = c64_vm_aperture(f->vm);
	if (ci.pNext >= ap || ci.pApplicationInfo >= ap)
		return 0;
	const char *layers[256], *exts[256];
	char pool[8192];
	if (!marshal_cstr_array(f, ci.ppEnabledLayerNames, ci.enabledLayerCount, layers, pool,
							sizeof(pool) / 2) ||
		!marshal_cstr_array(f, ci.ppEnabledExtensionNames, ci.enabledExtensionCount, exts,
							pool + sizeof(pool) / 2, sizeof(pool) / 2))
		return 0;
	ci.ppEnabledLayerNames = ci.enabledLayerCount ? (uintptr_t)layers : 0;
	ci.ppEnabledExtensionNames = ci.enabledExtensionCount ? (uintptr_t)exts : 0;
	host_vk_alloc_cbs cbs;
	if (!wrap_vk_alloc_cbs(f, f->ctx->x[1], &cbs))
		return 0;
	void *inst = nullptr;
	int32_t (*fn)(const void *, const void *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int32_t rc = fn(&ci, f->ctx->x[1] ? &cbs : nullptr, &inst);
	if (c64_vm_write(f->vm, f->ctx->x[2], &inst, sizeof(inst), nullptr) != C64_OK)
		return 0;
	if (f->reservation)
		c64_reservation_clear((c64_reservation *)f->reservation);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

static uint64_t thunk_vk_create_device(c64_native_frame *f, void *host_sym) {
	if (f->bias != 0)
		return 0;
	void *phys = (void *)(uintptr_t)f->ctx->x[0];
	const void *ci = c64_thunk_g2h(f, f->ctx->x[1], 0, false);
	void *out = c64_thunk_g2h(f, f->ctx->x[3], sizeof(void *), true);
	if (!ci || !out)
		return 0;
	host_vk_alloc_cbs cbs;
	if (!wrap_vk_alloc_cbs(f, f->ctx->x[2], &cbs))
		return 0;
	int32_t (*fn)(void *, const void *, const void *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int32_t rc = fn(phys, ci, f->ctx->x[2] ? &cbs : nullptr, out);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

typedef struct {
	uint32_t sType;
	uint32_t pad0;
	const void *pNext;
	uint32_t flags;
	uint32_t messageSeverity;
	uint32_t messageType;
	uint32_t pad1;
	void *pfnUserCallback;
	void *pUserData;
} host_vk_debug_ci;

static uint64_t thunk_vk_create_debug_messenger(c64_native_frame *f, void *host_sym) {
	if (f->bias != 0)
		return 0;
	void *inst = (void *)(uintptr_t)f->ctx->x[0];
	const host_vk_debug_ci *gci = c64_thunk_g2h(f, f->ctx->x[1], sizeof(*gci), false);
	void *out = c64_thunk_g2h(f, f->ctx->x[3], sizeof(uint64_t), true);
	if (!gci || !out)
		return 0;
	host_vk_debug_ci hci = *gci;
	uint64_t gcb = (uint64_t)(uintptr_t)gci->pfnUserCallback;
	hci.pfnUserCallback = gcb ? c64_thunk_callback_alloc_u32(f->vm, gcb) : nullptr;
	if (gcb && !hci.pfnUserCallback)
		return 0;
	host_vk_alloc_cbs cbs;
	if (!wrap_vk_alloc_cbs(f, f->ctx->x[2], &cbs))
		return 0;
	int32_t (*fn)(void *, const void *, const void *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int32_t rc = fn(inst, &hci, f->ctx->x[2] ? &cbs : nullptr, out);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}


static uint64_t thunk_vk_enum_inst_version(c64_native_frame *f, void *host_sym) {
	uint64_t ver_g = f->ctx->x[0];
	uint32_t ver = 0;
	int32_t (*fn)(uint32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	int32_t rc = fn(ver_g ? &ver : nullptr);
	if (rc == 0 && ver_g)
		(void)c64_vm_write(f->vm, ver_g, &ver, sizeof(ver), nullptr);
	f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return 1;
}

/* --- libvulkan.so.1 Descriptor Table --- */

static const c64_host_sym_desc vk_syms[] = {
	{"vkGetInstanceProcAddr", nullptr, thunk_vk_get_proc_addr, false},
	{"vkGetDeviceProcAddr", nullptr, thunk_vk_get_proc_addr, false},
	{"vkCreateInstance", nullptr, thunk_vk_create_instance, true},
	{"vkCreateDevice", nullptr, thunk_vk_create_device, true},
	{"vkCreateDebugUtilsMessengerEXT", nullptr, thunk_vk_create_debug_messenger, true},
	{"vkDestroyDebugUtilsMessengerEXT", "v:llp", nullptr, true},
	{"vkEnumerateInstanceVersion", nullptr, thunk_vk_enum_inst_version, false},
	{"vkEnumerateInstanceExtensionProperties", nullptr, thunk_vk_enum_inst_ext, false},
	{"vkEnumerateInstanceLayerProperties", nullptr, thunk_vk_enum_inst_layer, false},
	{"vkDestroyInstance", "v:lp", nullptr, true},
	{"vkEnumeratePhysicalDevices", nullptr, thunk_vk_enum_phys_devs, false},
	{"vkGetPhysicalDeviceProperties", "v:lw", nullptr, false},
	{"vkGetPhysicalDeviceProperties2", "v:lw", nullptr, true},
	{"vkGetPhysicalDeviceFeatures", "v:lw", nullptr, false},
	{"vkGetPhysicalDeviceFeatures2", "v:lw", nullptr, true},
	{"vkGetPhysicalDeviceQueueFamilyProperties", nullptr, thunk_vk_get_queue_props, false},
	{"vkGetPhysicalDeviceQueueFamilyProperties2", "v:lww", nullptr, true},
	{"vkGetPhysicalDeviceMemoryProperties", "v:lw", nullptr, false},
	{"vkGetPhysicalDeviceMemoryProperties2", "v:lw", nullptr, true},
	{"vkGetPhysicalDeviceFormatProperties", "v:luw", nullptr, false},
	{"vkGetPhysicalDeviceImageFormatProperties", "i:luuuuuw", nullptr, false},
	{"vkEnumerateDeviceExtensionProperties", nullptr, thunk_vk_enum_dev_ext, false},
	{"vkEnumerateDeviceLayerProperties", nullptr, thunk_vk_enum_dev_layer, false},
	{"vkDestroyDevice", "v:lp", nullptr, true},
	{"vkGetDeviceQueue", "v:luuw", nullptr, false},
	{"vkQueueSubmit", "i:lupl", nullptr, true},
	{"vkQueueWaitIdle", "i:l", nullptr, false},
	{"vkDeviceWaitIdle", "i:l", nullptr, false},
	{"vkCreateFence", "i:lppw", nullptr, true},
	{"vkDestroyFence", "v:llp", nullptr, true},
	{"vkResetFences", "i:lup", nullptr, false},
	{"vkGetFenceStatus", "i:ll", nullptr, false},
	{"vkWaitForFences", "i:lupul", nullptr, false},
	{"vkCreateSemaphore", "i:lppw", nullptr, true},
	{"vkDestroySemaphore", "v:llp", nullptr, true},
	{"vkCreateEvent", "i:lppw", nullptr, true},
	{"vkDestroyEvent", "v:llp", nullptr, true},
	{"vkAllocateMemory", "i:lppw", nullptr, true},
	{"vkFreeMemory", "v:llp", nullptr, true},
	{"vkMapMemory", "i:lllluw", nullptr, true},
	{"vkUnmapMemory", "v:ll", nullptr, false},
	{"vkFlushMappedMemoryRanges", "i:lup", nullptr, true},
	{"vkInvalidateMappedMemoryRanges", "i:lup", nullptr, true},
	{"vkCreateBuffer", "i:lppw", nullptr, true},
	{"vkDestroyBuffer", "v:llp", nullptr, true},
	{"vkGetBufferMemoryRequirements", "v:llw", nullptr, false},
	{"vkBindBufferMemory", "i:llll", nullptr, false},
	{"vkCreateBufferView", "i:lppw", nullptr, true},
	{"vkDestroyBufferView", "v:llp", nullptr, true},
	{"vkCreateImage", "i:lppw", nullptr, true},
	{"vkDestroyImage", "v:llp", nullptr, true},
	{"vkGetImageMemoryRequirements", "v:llw", nullptr, false},
	{"vkBindImageMemory", "i:llll", nullptr, false},
	{"vkCreateImageView", "i:lppw", nullptr, true},
	{"vkDestroyImageView", "v:llp", nullptr, true},
	{"vkCreateSampler", "i:lppw", nullptr, true},
	{"vkDestroySampler", "v:llp", nullptr, true},
	{"vkCreateShaderModule", "i:lppw", nullptr, true},
	{"vkDestroyShaderModule", "v:llp", nullptr, true},
	{"vkCreatePipelineCache", "i:lppw", nullptr, true},
	{"vkDestroyPipelineCache", "v:llp", nullptr, true},
	{"vkGetPipelineCacheData", "i:llww", nullptr, false},
	{"vkCreatePipelineLayout", "i:lppw", nullptr, true},
	{"vkDestroyPipelineLayout", "v:llp", nullptr, true},
	{"vkCreateGraphicsPipelines", "i:lluppw", nullptr, true},
	{"vkCreateComputePipelines", "i:lluppw", nullptr, true},
	{"vkDestroyPipeline", "v:llp", nullptr, true},
	{"vkCreateRenderPass", "i:lppw", nullptr, true},
	{"vkDestroyRenderPass", "v:llp", nullptr, true},
	{"vkCreateFramebuffer", "i:lppw", nullptr, true},
	{"vkDestroyFramebuffer", "v:llp", nullptr, true},
	{"vkCreateDescriptorSetLayout", "i:lppw", nullptr, true},
	{"vkDestroyDescriptorSetLayout", "v:llp", nullptr, true},
	{"vkCreateDescriptorPool", "i:lppw", nullptr, true},
	{"vkDestroyDescriptorPool", "v:llp", nullptr, true},
	{"vkResetDescriptorPool", "i:llu", nullptr, false},
	{"vkAllocateDescriptorSets", "i:lpw", nullptr, true},
	{"vkFreeDescriptorSets", "i:llup", nullptr, false},
	{"vkUpdateDescriptorSets", "v:lupup", nullptr, true},
	{"vkCreateCommandPool", "i:lppw", nullptr, true},
	{"vkDestroyCommandPool", "v:llp", nullptr, true},
	{"vkResetCommandPool", "i:llu", nullptr, false},
	{"vkAllocateCommandBuffers", "i:lpw", nullptr, true},
	{"vkFreeCommandBuffers", "v:llup", nullptr, false},
	{"vkBeginCommandBuffer", "i:lp", nullptr, true},
	{"vkEndCommandBuffer", "i:l", nullptr, false},
	{"vkResetCommandBuffer", "i:lu", nullptr, false},
	{"vkCmdBindPipeline", "v:lul", nullptr, false},
	{"vkCmdSetViewport", "v:luup", nullptr, false},
	{"vkCmdSetScissor", "v:luup", nullptr, false},
	{"vkCmdSetLineWidth", "v:lf", nullptr, false},
	{"vkCmdSetBlendConstants", "v:lp", nullptr, false},
	{"vkCmdBindDescriptorSets", "v:luluupup", nullptr, false},
	{"vkCmdBindIndexBuffer", "v:lllu", nullptr, false},
	{"vkCmdBindVertexBuffers", "v:luupp", nullptr, false},
	{"vkCmdDraw", "v:luuuu", nullptr, false},
	{"vkCmdDrawIndexed", "v:luuuiu", nullptr, false},
	{"vkCmdDispatch", "v:luuu", nullptr, false},
	{"vkCmdCopyBuffer", "v:lllup", nullptr, false},
	{"vkCmdCopyImage", "v:lluluup", nullptr, false},
	{"vkCmdBlitImage", "v:lluluupu", nullptr, false},
	{"vkCmdCopyBufferToImage", "v:llluup", nullptr, false},
	{"vkCmdCopyImageToBuffer", "v:llulup", nullptr, false},
	{"vkCmdClearColorImage", "v:llupup", nullptr, false},
	{"vkCmdClearDepthStencilImage", "v:llupup", nullptr, false},
	{"vkCmdPipelineBarrier", "v:luuuupupup", nullptr, true},
	{"vkCmdBeginRenderPass", "v:lpu", nullptr, true},
	{"vkCmdNextSubpass", "v:lu", nullptr, false},
	{"vkCmdEndRenderPass", "v:l", nullptr, false},
	{"vkCmdPushConstants", "v:lluuup", nullptr, false},
	{"vkCmdExecuteCommands", "v:lup", nullptr, false},
	{"vkDestroySurfaceKHR", "v:llp", nullptr, true},
	{"vkGetPhysicalDeviceSurfaceSupportKHR", "i:lulw", nullptr, false},
	{"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", "i:llw", nullptr, false},
	{"vkGetPhysicalDeviceSurfaceFormatsKHR", "i:llww", nullptr, false},
	{"vkGetPhysicalDeviceSurfacePresentModesKHR", "i:llww", nullptr, false},
	{"vkCreateSwapchainKHR", "i:lppw", nullptr, true},
	{"vkDestroySwapchainKHR", "v:llp", nullptr, true},
	{"vkGetSwapchainImagesKHR", "i:llww", nullptr, false},
	{"vkAcquireNextImageKHR", "i:lllllw", nullptr, false},
	{"vkQueuePresentKHR", "i:lp", nullptr, true},
	{"vkCreateXcbSurfaceKHR", "i:lppw", nullptr, true},
	{"vkCreateXlibSurfaceKHR", "i:lppw", nullptr, true},
	{"vkCreateWaylandSurfaceKHR", "i:lppw", nullptr, true},
};


const c64_host_sym_desc *c64_graphics_vk_syms(size_t *count) {
	if (count)
		*count = sizeof(vk_syms) / sizeof(*vk_syms);
	return vk_syms;
}

const c64_host_sym_desc *c64_graphics_find_vk_sym(const char *name) {
	for (size_t i = 0; i < sizeof(vk_syms) / sizeof(*vk_syms); ++i)
		if (!strcmp(vk_syms[i].name, name))
			return &vk_syms[i];
	return nullptr;
}
