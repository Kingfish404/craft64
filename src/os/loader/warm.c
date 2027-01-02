#define _GNU_SOURCE
#include "runtime/jit/jit.h"
#include "os/loader/warm.h"
#include "runtime/aot/aot.h"
#include "compile/pool/compiler.h"
#include "runtime/executor/executor.h"
#include <limits.h>
#include <pthread.h>
#include "core/base/digest.h"
#include "core/base/endian.h"
#include "os/format/elf/elf.h"
#include "core/host/linux/host.h"
#include "os/linux/personality.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
	pthread_mutex_t lock;
	c64_jit *available;
	c64_bundle bundle;
	c64_jit_stats preparation;
} warm_cache;
struct c64_loader {
	warm_cache *cache;
	const c64_thunk_table *thunks;
	const c64_linux_extensions *extensions;
	char *worker_path, *cache_path, *exe_path, *rootfs_path;
	c64_engine *initial;
	c64_image_info image;
	uint64_t functions[2 * C64_FUNCTION_LIMIT];
	size_t function_count;
	c64_guest_range *executable;
	size_t executable_count;
	c64_digest identity;
	c64_run_config run;
	uint64_t random_address;
	int root, exe_fd, interp_fd;
	bool analyzed;
};

static c64_status file_error(int error) {
	if (error == ENOENT || error == ENOTDIR)
		return C64_ERR_NOT_FOUND;
	if (error == EACCES || error == EPERM || error == ELOOP)
		return C64_ERR_PERMISSION;
	if (error == ENOMEM)
		return C64_ERR_NOMEM;
	if (error == ENOEXEC || error == ENAMETOOLONG || error == EISDIR || error == EINVAL)
		return C64_ERR_FORMAT;
	return C64_ERR_INTERNAL;
}

typedef struct {
	uint8_t *bytes;
	size_t size;
	bool mapped;
	c64_elf plan;
} image_file;

static void release_image(image_file *image) {
	c64_elf_destroy(&image->plan);
	if (image->mapped)
		munmap(image->bytes, image->size);
	else
		free(image->bytes);
	*image = (image_file){0};
}

static c64_status read_image(int fd, uint64_t bias, image_file *image) {
	if (fd < 0)
		return file_error(errno);
	struct stat st;
	c64_status status = C64_ERR_FORMAT;
	if (fstat(fd, &st) < 0) {
		status = file_error(errno);
		goto done;
	}
	if (!S_ISREG(st.st_mode) || st.st_size < 64 || (uintmax_t)st.st_size > SIZE_MAX)
		goto done;
	size_t size = (size_t)st.st_size;
	void *mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (mapped != MAP_FAILED) {
		image->bytes = mapped;
		image->size = size;
		image->mapped = true;
	} else {
		image->bytes = malloc(size);
		if (!image->bytes) {
			status = C64_ERR_NOMEM;
			goto done;
		}
		image->size = size;
		image->mapped = false;
		for (size_t pos = 0; pos < size;) {
			size_t chunk = size - pos;
			if (chunk > 1024 * 1024)
				chunk = 1024 * 1024;
			ssize_t n = pread(fd, image->bytes + pos, chunk, (off_t)pos);
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0) {
				status = file_error(errno);
				goto done;
			}
			if (!n)
				goto done;
			pos += (size_t)n;
		}
	}
	status = c64_elf_parse((c64_byte_span){image->bytes, size}, bias, &image->plan);
done:
	close(fd);
	return status;
}

static c64_status analyze_files(c64_loader *loader, const image_file files[2], size_t count) {
	static const uint8_t domain[] = "craft64.loaded-image.v1";
	uint8_t lengths[2][8];
	c64_byte_span identity[5] = {{domain, sizeof(domain)}};
	c64_status st = C64_OK;
	loader->function_count = 0;
	for (size_t i = 0; i < count && st == C64_OK; ++i) {
		const c64_elf *elf = &files[i].plan;
		c64_functions roots = {0};
		c64_elf_functions(elf, &roots);
		/* Main and interpreter are independent bounded ELF scans. Merge
			their sorted, disjoint executable addresses for the public view. */
		size_t left = loader->function_count, right = roots.count;
		loader->function_count += right;
		while (right) {
			size_t dst = left + right - 1;
			if (left && loader->functions[left - 1] > roots.addresses[right - 1])
				loader->functions[dst] = loader->functions[--left];
			else
				loader->functions[dst] = roots.addresses[--right];
		}
		c64_store_le64(lengths[i], elf->file.size);
		identity[2 * i + 1] = (c64_byte_span){lengths[i], 8};
		identity[2 * i + 2] = elf->file;
	}
	size_t total_file = files[0].plan.file.size + (count > 1 ? files[1].plan.file.size : 0);
	if (total_file < 32768 || !c64_host_sha256(identity, 2 * count + 1, &loader->identity)) {
		c64_sha256 hash;
		c64_sha256_init(&hash);
		for (size_t i = 0; i < 2 * count + 1 && st == C64_OK; ++i)
			st = c64_sha256_update(&hash, identity[i]);
		c64_sha256_final(&hash, &loader->identity);
	}
	if (st == C64_OK)
		__atomic_store_n(&loader->analyzed, true, __ATOMIC_RELEASE);
	return st;
}

static void ensure_analyzed(const c64_loader *cloader) {
	if (!cloader || __atomic_load_n(&cloader->analyzed, __ATOMIC_ACQUIRE))
		return;
	c64_loader *loader = (c64_loader *)(uintptr_t)cloader;
	pthread_mutex_lock(&loader->cache->lock);
	if (!__atomic_load_n(&loader->analyzed, __ATOMIC_RELAXED) && loader->exe_fd >= 0) {
		image_file files[2] = {0};
		size_t count = 0;
		int mfd = fcntl(loader->exe_fd, F_DUPFD_CLOEXEC, 0);
		c64_status st = mfd >= 0 ? read_image(mfd, C64_PIE_BASE, &files[0]) : C64_ERR_INTERNAL;
		if (st == C64_OK) {
			count = 1;
			if (loader->interp_fd >= 0) {
				int ifd = fcntl(loader->interp_fd, F_DUPFD_CLOEXEC, 0);
				uint64_t interp_bias = c64_elf_interp_bias(&files[0].plan);
				st = ifd >= 0 ? read_image(ifd, interp_bias, &files[1]) : C64_ERR_INTERNAL;
				if (st == C64_OK)
					count = 2;
			}
		}
		if (st == C64_OK)
			(void)analyze_files(loader, files, count);
		for (size_t i = 0; i < count; ++i)
			release_image(&files[i]);
		if (loader->interp_fd >= 0) {
			close(loader->interp_fd);
			loader->interp_fd = -1;
		}
	}
	pthread_mutex_unlock(&loader->cache->lock);
}

static c64_status load(c64_loader *loader, const c64_image_config *image, const char *path) {
	image_file files[2] = {0};
	size_t count = 1;
	c64_elf *main = &files[0].plan, *interp = nullptr;
	int main_fd;
	if (image->use_program_fd) {
		main_fd = fcntl(image->program_fd, F_DUPFD_CLOEXEC, 0);
		if (main_fd >= 0 && lseek(main_fd, 0, SEEK_SET) < 0) {
			int saved = errno;
			close(main_fd);
			errno = saved;
			main_fd = -1;
		}
	} else {
		main_fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	}
	if (main_fd >= 0)
		loader->exe_fd = fcntl(main_fd, F_DUPFD_CLOEXEC, 0);
	c64_status st = read_image(main_fd, C64_PIE_BASE, files);
	if (st == C64_OK && main->interpreter) {
		c64_interp_open_result ires;
		int fd = c64_root_open_interp(loader->root, main->interpreter, loader->run.desktop, false,
									&ires) == 0
					? ires.fd
					: -1;
		if (fd >= 0)
			loader->interp_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
		st = read_image(fd, c64_elf_interp_bias(main), files + 1);
		interp = &files[1].plan;
		++count;
	}
	if (st == C64_OK) {
		c64_vm *vm = c64_engine_memory(loader->initial);
		st = c64_elf_map_fd(vm, main, loader->exe_fd, interp, loader->interp_fd, &loader->image);
		if (st == C64_OK && interp && loader->run.desktop && !loader->run.services.clock)
			c64_vm_register_libc_memory(vm, interp->file.data, interp->file.size, interp->bias);
	}
	if (st == C64_OK) {
		size_t segments = main->count + (interp ? interp->count : 0);
		loader->executable = calloc(segments, sizeof(*loader->executable));
		if (!loader->executable)
			st = C64_ERR_NOMEM;
	}
	if (st == C64_OK) {
		for (size_t i = 0; i < count; ++i) {
			const c64_elf *elf = &files[i].plan;
			for (size_t j = 0; j < elf->count; ++j) {
				const c64_file_segment *s = &elf->loads[j];
				if (!(s->permissions & C64_PERM_EXEC))
					continue;
				uint64_t start = s->address & ~UINT64_C(4095);
				uint64_t end = (s->address + s->memsz + 4095) & ~UINT64_C(4095);
				loader->executable[loader->executable_count++] =
					(c64_guest_range){{start}, {end - start}};
			}
		}
		if (loader->run.pretranslate == C64_PRETRANSLATE_AOT ||
			loader->run.executor == C64_EXECUTOR_PROCESS) {
			st = analyze_files(loader, files, count);
			if (loader->interp_fd >= 0) {
				close(loader->interp_fd);
				loader->interp_fd = -1;
			}
		}
	}
	for (size_t i = 0; i < count; ++i)
		release_image(&files[i]);
	return st;
}

static c64_status stack(c64_loader *loader, const c64_image_config *image, const char *path) {
	size_t argc = image->argc, envc = image->environment_count;
	if (!image->environment_bytes && image->envp) {
		envc = 0;
		while (image->envp[envc]) {
			if (++envc > C64_STACK_ARGS_MAX / 8)
				return C64_ERR_CAPACITY;
		}
	}
	if (argc > C64_STACK_ARGS_MAX / 8 || envc > C64_STACK_ARGS_MAX / 8)
		return C64_ERR_CAPACITY;
	if (envc && !image->environment_bytes && !image->envp)
		return C64_ERR_ARGUMENT;
	c64_byte_span *spans = calloc(argc + envc, sizeof(*spans));
	if (!spans)
		return C64_ERR_NOMEM;
	c64_status st = C64_ERR_ARGUMENT;
	for (size_t i = 0; i < argc + envc; ++i) {
		bool arg = i < argc;
		size_t j = arg ? i : i - argc;
		const c64_byte_span *raw = arg ? image->argument_bytes : image->environment_bytes;
		if (raw)
			spans[i] = raw[j];
		else {
			const char *s = arg ? image->argv[j] : image->envp[j];
			if (!s)
				goto done;
			spans[i] = (c64_byte_span){(const uint8_t *)s, strnlen(s, C64_STACK_STR_MAX)};
		}
	}
	c64_guest_context *ctx = c64_engine_context(loader->initial);
	ctx->pc.value = loader->image.pc;
	if (loader->run.desktop) {
		loader->image.desktop_hwcap = true;
		loader->image.sparse_stack = true;
		loader->image.use_creds = true;
		loader->image.uid = (uint32_t)getuid();
		loader->image.euid = (uint32_t)geteuid();
		loader->image.gid = (uint32_t)getgid();
		loader->image.egid = (uint32_t)getegid();
		/* AT_EXECFN preserves the spelling passed at launch. The resolved
			executable path belongs to /proc/self/exe, even for a symlink. */
		loader->image.execfn = path;
		if (!loader->run.services.clock)
			loader->image.vdso = C64_VDSO_BASE;
	}
	const uint8_t empty_random[16] = {0};
	st = c64_elf_stack(c64_engine_memory(loader->initial), &loader->image, spans, argc,
						spans + argc, envc, empty_random, &ctx->sp, &loader->random_address);
done:
	free(spans);
	return st;
}

/* Preparation has finished all worker activity before any executor is
	forked. Each run can borrow the same immutable mapping, including when
	disk publication is disabled or the cache budget cannot fit the bundle. */
static c64_status prepare_bundle(c64_loader *loader) {
	if (loader->run.pretranslate != C64_PRETRANSLATE_AOT || loader->run.engine == C64_ENGINE_INTERP ||
		!c64_native_available())
		return C64_OK;
	c64_engine *template = nullptr;
	c64_status st = c64_engine_clone(loader->initial, &template);
	if (st == C64_OK)
		st = c64_jit_enable(template, &loader->run, &loader->identity);
	if (st == C64_OK)
		st = c64_aot_prepare(template, &loader->run, loader->functions, loader->function_count);
	if (st == C64_OK && template->jit) {
		loader->cache->bundle = template->jit->backend->bundle;
		template->jit->backend->bundle = (c64_bundle){0};
		loader->cache->preparation = template->jit->stats;
		if (loader->run.executor == C64_EXECUTOR_LOCAL) {
			template->jit->backend->bundle = loader->cache->bundle;
			template->jit->backend->bundle.borrowed = true;
			template->jit->engine = nullptr;
			loader->cache->available = template->jit;
			template->jit = nullptr;
		}
	}
	c64_engine_destroy(template);
	return st;
}
c64_status c64_loader_prepare(const c64_image_config *image, const c64_run_config *run,
								c64_loader **out) {
	if (!out)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	if (!image || !image->argc || (!image->argv && !image->argument_bytes))
		return C64_ERR_ARGUMENT;
	if ((image->thunks && c64_thunk_validate(image->thunks) != C64_OK) ||
		(image->linux_extensions && !c64_linux_extensions_valid(image->linux_extensions)))
		return C64_ERR_ARGUMENT;
	const char *path = image->program ? image->program : image->argv ? image->argv[0] : nullptr;
	if (image->use_program_fd) {
		if (image->program_fd < 0)
			return C64_ERR_ARGUMENT;
	} else if (!path || !*path) {
		return C64_ERR_ARGUMENT;
	}
	c64_status st = c64_run_config_validate(run);
	if (st != C64_OK)
		return st;
	/* Remote executors own a separate VM and cannot expose a futex address or
		a host-backed shared page to the syscall personality. */
	if (run->desktop && run->executor == C64_EXECUTOR_PROCESS)
		return C64_ERR_UNSUPPORTED;
#ifndef __linux__
	if (run->desktop)
		return C64_ERR_UNSUPPORTED;
#endif
	if (run->engine == C64_ENGINE_JIT && !c64_native_available())
		return C64_ERR_ENGINE_UNAVAILABLE;
	c64_loader *loader = calloc(1, sizeof(*loader));
	if (!loader)
		return C64_ERR_NOMEM;
	loader->root = -1;
	loader->exe_fd = -1;
	loader->interp_fd = -1;
	if (path) {
		char resolved[PATH_MAX];
		loader->exe_path = strdup(realpath(path, resolved) ? resolved : path);
	}
	loader->run = *run;
	loader->thunks = image->thunks;
	loader->extensions = image->linux_extensions;
	loader->worker_path = run->compiler_worker ? strdup(run->compiler_worker) : nullptr;
	loader->cache_path = run->cache_directory ? strdup(run->cache_directory) : nullptr;
	loader->run.compiler_worker = loader->worker_path;
	loader->run.cache_directory = loader->cache_path;
	loader->cache = calloc(1, sizeof(*loader->cache));
	if (loader->cache)
		pthread_mutex_init(&loader->cache->lock, nullptr);
	if (!loader->cache || (run->compiler_worker && !loader->worker_path) ||
		(run->cache_directory && !loader->cache_path)) {
		c64_loader_destroy(loader);
		return C64_ERR_NOMEM;
	}
	if (run->desktop)
		c64_desktop_raise_host_nofile((uint64_t)C64_FD_LIMIT * 4u);
	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	if (image->rootfs) {
		loader->root = c64_root_open(image->rootfs);
		if (loader->root < 0)
			st = file_error(errno);
		else if (run->desktop && !(loader->rootfs_path = realpath(image->rootfs, nullptr)))
			st = file_error(errno);
	}
	if (st == C64_OK)
		st = c64_engine_create(&profile, &loader->initial);
	if (st == C64_OK)
		st = c64_engine_set_zva(loader->initial, 64u);
	if (st == C64_OK)
		st = load(loader, image, path);
	if (st == C64_OK)
		st = stack(loader, image, path);
	if (st == C64_OK)
		st = prepare_bundle(loader);
	if (st != C64_OK)
		c64_loader_destroy(loader);
	else
		*out = loader;
	return st;
}

static c64_status run_engine(const c64_loader *loader, c64_engine *engine, c64_run_report **out) {
	c64_status st = C64_OK;
	c64_process p;
	c64_process_init(&p, engine, loader->root, loader->image.heap, &loader->run);
	if (loader->image.mmap_base > p.mmap_floor)
		p.mmap_floor = p.mmap_cursor = loader->image.mmap_base;
	p.rootfs_path = loader->rootfs_path;
	p.exe_fd = loader->exe_fd;
	p.exe_path = loader->exe_path;
	p.thunks = loader->thunks;
	p.extensions = loader->extensions;
	uint8_t random[16];
	p.random = ~C64_REPLAY_SEED;
	if (!c64_random_bytes(&p, random, sizeof(random)))
		st = C64_ERR_INTERNAL;
	else
		st = c64_vm_write(p.vm, loader->random_address, random, sizeof(random), nullptr);
	p.random = C64_REPLAY_SEED;
	c64_remote remote = {.fd = -1};
	bool process = loader->run.executor == C64_EXECUTOR_PROCESS;
	if (st == C64_OK && process)
		st = c64_executor_start(&remote, engine, &loader->run, &loader->identity, &loader->cache->bundle);
	if (st == C64_OK && !process) {
		pthread_mutex_lock(&loader->cache->lock);
		c64_jit *saved = loader->cache->available;
		loader->cache->available = nullptr;
		pthread_mutex_unlock(&loader->cache->lock);
		if (saved)
			c64_jit_rebind(engine, saved);
		else {
			st = c64_jit_enable(engine, &loader->run, &loader->identity);
			if (st == C64_OK && engine->jit) {
				engine->jit->backend->bundle = loader->cache->bundle;
				engine->jit->backend->bundle.borrowed = true;
			}
		}
	}
	if (st == C64_OK) {
		*out = calloc(1, sizeof(**out));
		if (*out)
			c64_process_run(&p, loader->run.budget, *out);
		else
			st = C64_ERR_NOMEM;
	}
	if (process && remote.fd >= 0 && *out) {
		st = c64_remote_finalize(&remote, &(*out)->stats);
		if (st != C64_OK) {
			c64_run_report_destroy(*out);
			*out = nullptr;
		}
	}
	if (remote.poisoned)
		st = C64_ERR_INTERNAL;
	if (st != C64_OK && *out) {
		c64_run_report_destroy(*out);
		*out = nullptr;
	}
	c64_remote_close(&remote);
	if (st == C64_OK && *out && loader->run.pretranslate == C64_PRETRANSLATE_AOT) {
		pthread_mutex_lock(&loader->cache->lock);
		c64_jit_stats *stats = &(*out)->stats.jit, *prep = &loader->cache->preparation;
		stats->compile_requests += prep->compile_requests;
		stats->aot_requests += prep->aot_requests;
		stats->aot_index_hits += prep->aot_index_hits;
		stats->aot_prepare_ns += prep->aot_prepare_ns;
		*prep = (c64_jit_stats){0};
		pthread_mutex_unlock(&loader->cache->lock);
	}
	if (engine->jit && st == C64_OK) {
		pthread_mutex_lock(&loader->cache->lock);
		if (!loader->cache->available) {
			/* The cached JIT can outlive both this engine and its guest heap. */
			c64_jit_drain_gmalloc(engine->jit, nullptr);
			engine->jit->engine = nullptr;
			loader->cache->available = engine->jit;
			engine->jit = nullptr;
		}
		pthread_mutex_unlock(&loader->cache->lock);
	}
	c64_process_destroy(&p);
	c64_engine_destroy(engine);
	return st;
}

c64_status c64_loader_run(const c64_loader *loader, c64_run_report **out) {
	if (!out)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	if (!loader)
		return C64_ERR_ARGUMENT;
	c64_engine *engine;
	c64_status st = c64_engine_clone(loader->initial, &engine);
	return st == C64_OK ? run_engine(loader, engine, out) : st;
}
c64_status c64_loader_finish(c64_loader **owner, c64_run_report **out) {
	if (!out)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	if (!owner || !*owner)
		return C64_ERR_ARGUMENT;
	c64_loader *loader = *owner;
	*owner = nullptr;
	c64_engine *engine = loader->initial;
	loader->initial = nullptr;
	c64_status st = run_engine(loader, engine, out);
	c64_loader_destroy(loader);
	return st;
}

const uint64_t *c64_loader_functions(const c64_loader *loader, size_t *count) {
	if (!loader || !count)
		return nullptr;
	ensure_analyzed(loader);
	*count = loader->function_count;
	return loader->functions;
}

const c64_guest_range *c64_loader_executable_ranges(const c64_loader *loader, size_t *count) {
	if (!loader || !count)
		return nullptr;
	*count = loader->executable_count;
	return loader->executable;
}

const c64_digest *c64_loader_identity(const c64_loader *loader) {
	if (!loader)
		return nullptr;
	ensure_analyzed(loader);
	return &loader->identity;
}

void c64_loader_destroy(c64_loader *loader) {
	if (!loader)
		return;
	c64_engine_destroy(loader->initial);
	if (loader->root >= 0)
		close(loader->root);
	if (loader->exe_fd >= 0)
		close(loader->exe_fd);
	if (loader->interp_fd >= 0)
		close(loader->interp_fd);
	if (loader->cache) {
		c64_jit_destroy(loader->cache->available);
		c64_bundle_close(&loader->cache->bundle);
		pthread_mutex_destroy(&loader->cache->lock);
		free(loader->cache);
	}
	free(loader->worker_path);
	free(loader->cache_path);
	free(loader->exe_path);
	free(loader->rootfs_path);
	free(loader->executable);
	free(loader);
}
