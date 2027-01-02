#define _GNU_SOURCE
#include "os/linux/desktop/exec_internal.h"
#include "os/linux/desktop_memory.h"
#include "os/linux/vma.h"
#ifdef __linux__
#include "core/base/endian.h"
#include "core/base/format.h"
#include "core/base/monotonic.h"
#include <inttypes.h>
#include "os/format/elf/elf.h"
#include "runtime/jit/jit.h"
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/close_range.h>
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static bool page_in_preserve(const c64_exec_preserve *pr, uint64_t pg) {
	for (unsigned i = 0; i < pr->exec_count; ++i)
		if (pg >= pr->exec_ranges[i].first && pg <= pr->exec_ranges[i].last)
			return true;
	return false;
}

static bool thunks_match_on_preserved(const c64_vm *old_vm, const c64_vm *new_vm,
									const c64_exec_preserve *pr) {
	if (!pr || pr->overflow || !pr->exec_count)
		return false;
	if (old_vm->wall_clock != new_vm->wall_clock ||
		__atomic_load_n(&old_vm->thunk_hooks, __ATOMIC_ACQUIRE) !=
			__atomic_load_n(&new_vm->thunk_hooks, __ATOMIC_ACQUIRE))
		return false;
	for (unsigned i = 0; i < old_vm->libc_thunk_count; ++i) {
		const c64_libc_slot *s = &old_vm->libc_thunks[i];
		if (!page_in_preserve(pr, s->pc / C64_PAGE_SIZE))
			continue;
		bool nf = false;
		uint16_t nk = c64_vm_lookup_libc_thunk(new_vm, s->pc, &nf);
		if (nk != s->kind || nf != s->is_ifunc)
			return false;
	}
	for (unsigned i = 0; i < new_vm->libc_thunk_count; ++i) {
		const c64_libc_slot *s = &new_vm->libc_thunks[i];
		if (!page_in_preserve(pr, s->pc / C64_PAGE_SIZE))
			continue;
		bool of = false;
		uint16_t ok = c64_vm_lookup_libc_thunk(old_vm, s->pc, &of);
		if (ok != s->kind || of != s->is_ifunc)
			return false;
	}
	return true;
}

/* Fast in-process ARM64 ELF execve: skips host fork/execve of the launcher,
	ld-linux-riscv64 startup, and JIT recompilation (retaining CoW c64_memo).
	Returns 0 on success, 1 to fall back to host launcher exec, or <0 errno. */
static int exec_arm64_in_process(c64_process *p, int fd, const char *path, const c64_exec_strings *args,
								const c64_exec_strings *env) {
	bool timing = p->run.loader_timing;
	uint64_t started = timing ? c64_monotonic_ns() : 0;
	c64_thread *cur = c64_current_thread;
	if (!cur || cur->engine != p->engine || cur->engine->shared_vm || p->vm->remote)
		return c64_exec_fallback(p, "engine");
	if (p->run.budget.present || p->run.engine == C64_ENGINE_INTERP)
		return c64_exec_fallback(p, "run_mode");
	size_t host_arg_len = c64_exec_host_argv_len();
	if (!host_arg_len)
		return c64_exec_fallback(p, "host_argv");
	pthread_mutex_lock(&p->thread_lock);
	bool single = __atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) == 1;
	pthread_mutex_unlock(&p->thread_lock);
	if (!single)
		return c64_exec_fallback(p, "threads");
	if (args->count > C64_STACK_ARGS_MAX / 8 || env->count > C64_STACK_ARGS_MAX / 8)
		return c64_exec_fallback(p, "arguments");
	char *cmdline_buf = malloc(host_arg_len);
	if (!cmdline_buf)
		return -ENOMEM;
	int new_cmdline_fd = -1;
	size_t cmdline_used = c64_exec_format_host_cmdline(cmdline_buf, host_arg_len, p, path, args);
	if (!cmdline_used) {
		size_t full_cap = strlen(path) + 128;
		for (size_t i = 0; i < args->count; ++i)
			full_cap += strlen(args->v[i]) + 1;
		char *full_buf = malloc(full_cap);
		size_t full_used = full_buf ? c64_exec_format_host_cmdline(full_buf, full_cap, p, path, args) : 0;
		if (!full_used) {
			free(full_buf);
			free(cmdline_buf);
			return c64_exec_fallback(p, "cmdline");
		}
		int mfd = memfd_create("c64-cmdline", MFD_CLOEXEC);
		if (mfd >= 0) {
			int high = fcntl(mfd, F_DUPFD_CLOEXEC, C64_FD_LIMIT);
			if (high >= 0) {
				close(mfd);
				mfd = high;
			}
			size_t written = 0;
			while (written < full_used) {
				ssize_t nw = write(mfd, full_buf + written, full_used - written);
				if (nw < 0 && errno == EINTR)
					continue;
				if (nw <= 0)
					break;
				written += (size_t)nw;
			}
			if (written == full_used && lseek(mfd, 0, SEEK_SET) == 0)
				new_cmdline_fd = mfd;
			else
				close(mfd);
		}
		free(full_buf);
		if (new_cmdline_fd >= 0) {
			const char *lpath = p->launcher_path ? p->launcher_path : "craft64";
			const char *base = strrchr(lpath, '/');
			const char *prog = base ? base + 1 : lpath;
			char fdnum[16];
			snprintf(fdnum, sizeof(fdnum), "%d", new_cmdline_fd);
			size_t pos = 0;
			const char *toks[4] = {prog, "--desktop", "--cmdline-fd", fdnum};
			bool ok = true;
			for (unsigned ti = 0; ti < 4; ++ti) {
				size_t tl = strlen(toks[ti]) + 1;
				if (pos + tl > host_arg_len) {
					ok = false;
					break;
				}
				memcpy(cmdline_buf + pos, toks[ti], tl);
				pos += tl;
			}
			if (ok)
				cmdline_used = pos;
			else if ((!p->launcher_path || access(p->launcher_path, X_OK) != 0) && host_arg_len > 1) {
				/* Inside a binfmt_misc(F) container the host launcher path is unreachable;
					keep in-process execve working even when initial host argv was short. */
				size_t pl = strnlen(prog, host_arg_len - 1);
				memcpy(cmdline_buf, prog, pl);
				cmdline_buf[pl] = 0;
				cmdline_used = pl + 1;
			}
		}
		if (!cmdline_used) {
			if (new_cmdline_fd >= 0)
				close(new_cmdline_fd);
			free(cmdline_buf);
			return c64_exec_fallback(p, "cmdline_fd");
		}
	}
	uint8_t *main_bytes = nullptr;
	size_t main_size = 0;
	bool main_mapped = false;
	int err = c64_exec_read_fd_all(fd, &main_bytes, &main_size, &main_mapped);
	if (err) {
		if (new_cmdline_fd >= 0)
			close(new_cmdline_fd);
		free(cmdline_buf);
		return err;
	}
	c64_elf main_elf = {0}, interp_elf = {0};
	c64_elf *interp_ptr = nullptr;
	c64_vm *new_vm = nullptr;
	c64_byte_span *spans = nullptr;
	char *new_exe_path = nullptr;
	int new_exe_fd = -1;
	int interp_fd = -1;
	c64_status st = c64_elf_parse((c64_byte_span){main_bytes, main_size}, C64_PIE_BASE, &main_elf);
	if (st != C64_OK) {
		err = st == C64_ERR_NOMEM ? -ENOMEM : -ENOEXEC;
		goto fail;
	}
	if (main_elf.interpreter) {
		c64_byte_span interp_span = {0};
		err = c64_exec_load_cached_interp(p, main_elf.interpreter, &interp_span, &interp_fd);
		if (err)
			goto fail;
		st = c64_elf_parse(interp_span, c64_elf_interp_bias(&main_elf), &interp_elf);
		if (st != C64_OK) {
			err = st == C64_ERR_NOMEM ? -ENOMEM : -ENOEXEC;
			goto fail;
		}
		interp_ptr = &interp_elf;
	}
	st = c64_vm_create(cur->engine->profile.va_bits, &new_vm);
	if (st != C64_OK) {
		err = -ENOMEM;
		goto fail;
	}
	c64_image_info img = {0};
	st = c64_elf_map_fd(new_vm, &main_elf, fd, interp_ptr, interp_fd, &img);
	if (interp_fd >= 0) {
		close(interp_fd);
		interp_fd = -1;
	}
	if (st == C64_OK)
		st = c64_vm_map(new_vm, (c64_guest_range){{C64_STACK_TOP}, {C64_PAGE_SIZE}}, C64_PERM_READ);
	if (st != C64_OK) {
		err = st == C64_ERR_NOMEM ? -ENOMEM : -ENOEXEC;
		goto fail;
	}
	if (!p->services.clock) {
		if (interp_ptr)
			c64_vm_register_libc_memory(new_vm, interp_ptr->file.data, interp_ptr->file.size,
										interp_ptr->bias);
		img.vdso = C64_VDSO_BASE;
		static int vdso_thunks_cached = -1;
		int vt = __atomic_load_n(&vdso_thunks_cached, __ATOMIC_RELAXED);
		if (vt < 0) {
			const char *ht = getenv("CRAFT64_HOST_THUNKS");
			vt = !(ht && (!strcmp(ht, "0") || !strcmp(ht, "off") || !strcmp(ht, "false"))) ? 1 : 0;
			__atomic_store_n(&vdso_thunks_cached, vt, __ATOMIC_RELAXED);
		}
		if (vt) {
			c64_vm_register_thunk_pc(new_vm, C64_VDSO_BASE + C64_VDSO_CLOCK_GETTIME_OFF,
									C64_LIBC_CLOCK_GETTIME, false);
			c64_vm_register_thunk_pc(new_vm, C64_VDSO_BASE + C64_VDSO_GETTIMEOFDAY_OFF,
									C64_LIBC_GETTIMEOFDAY, false);
			c64_vm_register_thunk_pc(new_vm, C64_VDSO_BASE + C64_VDSO_CLOCK_GETRES_OFF,
									C64_LIBC_CLOCK_GETRES, false);
		}
	}
	size_t total_spans = args->count + env->count;
	spans = calloc(total_spans ? total_spans : 1u, sizeof(*spans));
	if (!spans) {
		err = -ENOMEM;
		goto fail;
	}
	for (size_t i = 0; i < args->count; ++i)
		spans[i] = (c64_byte_span){(const uint8_t *)args->v[i], strnlen(args->v[i], C64_STACK_STR_MAX)};
	for (size_t i = 0; i < env->count; ++i)
		spans[args->count + i] =
			(c64_byte_span){(const uint8_t *)env->v[i], strnlen(env->v[i], C64_STACK_STR_MAX)};
	img.desktop_hwcap = true;
	img.sparse_stack = true;
	img.use_creds = true;
	img.uid = (uint32_t)getuid();
	img.euid = (uint32_t)geteuid();
	img.gid = (uint32_t)getgid();
	img.egid = (uint32_t)getegid();
	img.execfn = path;
	uint8_t rand16[16];
	if (!c64_random_bytes(p, rand16, sizeof(rand16))) {
		err = -EIO;
		goto fail;
	}
	uint64_t new_sp = 0, rand_addr = 0;
	st = c64_elf_stack(new_vm, &img, spans, args->count, spans + args->count, env->count, rand16,
						&new_sp, &rand_addr);
	if (st != C64_OK) {
		err = st == C64_ERR_CAPACITY ? 1 : st == C64_ERR_NOMEM ? -ENOMEM : -E2BIG;
		goto fail;
	}
	new_exe_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	if (new_exe_fd < 0) {
		err = -errno;
		goto fail;
	}
	new_exe_path = strdup(path);
	if (!new_exe_path) {
		err = -ENOMEM;
		goto fail;
	}
	uint64_t staged = timing ? c64_monotonic_ns() : 0;
	/* Point of no return: commit the new guest image in place. */
	if (p->cmdline_fd >= 0)
		close(p->cmdline_fd);
	p->cmdline_fd = new_cmdline_fd;
	c64_exec_write_host_argv(cmdline_buf, cmdline_used);
	free(cmdline_buf);
	free(spans);
	c64_elf_destroy(&interp_elf);
	c64_elf_destroy(&main_elf);
	if (main_mapped)
		munmap(main_bytes, main_size);
	else
		free(main_bytes);
	pthread_mutex_lock(&p->fd_lock);
	c64_fd_slot *slots = c64_fd_slots(p);
	for (unsigned k = 0; k < C64_FD_LIMIT; ++k) {
		if (slots[k].file && slots[k].cloexec) {
			c64_file *f = slots[k].file;
			slots[k] = (c64_fd_slot){0};
			c64_file_release(p, f);
		}
	}
	pthread_mutex_unlock(&p->fd_lock);
	c64_sparse_destroy(p);
	c64_desktop_reset_host_signals(p, true);
	for (unsigned s = 0; s < 64; ++s)
		if (c64_load_le64(p->actions[s]) > 1)
			memset(p->actions[s], 0, sizeof(p->actions[s]));
	memset(p->altstack, 0, sizeof(p->altstack));
	p->altstack[8] = 2;
	memset(cur->altstack, 0, sizeof(cur->altstack));
	cur->altstack[8] = 2;
	p->sigreturn_pc = 0;
	p->robust_head = 0;
	cur->clear_child_tid = 0;
	cur->robust_head = 0;
	cur->rseq_area = 0;
	cur->rseq_sig = 0;
	memset(cur->futex_cache_epoch, 0, sizeof(cur->futex_cache_epoch));
	memset(cur->futex_cache_page, 0, sizeof(cur->futex_cache_page));
	if (p->owns_exe_fd && p->exe_fd >= 0)
		close(p->exe_fd);
	p->exe_fd = new_exe_fd;
	p->owns_exe_fd = true;
	if (p->owns_exe_path)
		free((void *)p->exe_path);
	p->exe_path = new_exe_path;
	p->owns_exe_path = true;
	const char *slash = strrchr(path, '/');
	const char *base = slash && slash[1] ? slash + 1 : path;
	size_t nlen = strnlen(base, sizeof(p->name) - 1);
	memcpy(p->name, base, nlen);
	p->name[nlen] = 0;
	(void)prctl(PR_SET_NAME, p->name, 0, 0, 0);
	p->heap_floor = img.heap;
	p->brk = img.heap;
	p->brk_anon_id = 0;
	if (__atomic_load_n(&p->mdwe_flags, __ATOMIC_ACQUIRE) & 2u) /* PR_MDWE_NO_INHERIT */
		__atomic_store_n(&p->mdwe_flags, 0, __ATOMIC_RELEASE);
	if (!cur->sve_vl_inherit && !cur->sve_vl_onexec)
		cur->sve_vl_inherit = false;
	cur->sve_vl_onexec = false;
	uint64_t mmap_base = img.mmap_base ? img.mmap_base : c64_elf_mmap_base(img.heap, 0);
	p->mmap_floor = mmap_base;
	p->mmap_cursor = mmap_base;
	p->fork_keep_slice = false;
	if (p->fork_pool_stale) {
		for (unsigned pi = 0; pi < p->jit_pool_count; ++pi) {
			c64_jit_destroy_detached(p->jit_pool[pi]);
			p->jit_pool[pi] = nullptr;
		}
		p->jit_pool_count = 0;
		p->fork_pool_stale = false;
		(void)c64_arena_pool_trim(0);
	}
	c64_jit *j = cur->engine->jit;
	new_vm->prefer_wide_aperture = p->vm->prefer_wide_aperture;
	new_vm->prefer_64g_aperture = p->vm->prefer_64g_aperture;
	new_vm->wall_clock = p->vm->wall_clock;
	new_vm->before_direct_unmap = p->vm->before_direct_unmap;
	new_vm->before_direct_unmap_ctx = p->vm->before_direct_unmap_ctx;
	new_vm->anon_alloc = c64_desktop_gmalloc_alloc;
	new_vm->anon_free = c64_desktop_gmalloc_free;
	new_vm->anon_ctx = p;
	for (size_t ei = 0; env && ei < env->count; ++ei)
		if (env->v[ei] && !strncmp(env->v[ei], "LD_PRELOAD=", 11) && env->v[ei][11])
			new_vm->custom_malloc = true;
	__atomic_store_n(&new_vm->no_fault_sig, true, __ATOMIC_RELEASE);
	unsigned old_va_flags = p->vm->direct.flags;
	uintptr_t old_va_bias = p->vm->direct.bias;
	bool try_rebind = j && !j->exact && p->vm->direct.mapping && !p->vfork_share_vm;
	uint64_t transfer_start = timing ? c64_monotonic_ns() : 0;
	bool rebound = false;
	c64_exec_preserve preserved = {0};
	bool transferred = try_rebind && c64_direct_transfer_exec_ex(p->vm, new_vm, &preserved);
	bool preserve_ok = transferred && thunks_match_on_preserved(p->vm, new_vm, &preserved);
	uint64_t transfer_end = timing ? c64_monotonic_ns() : 0;
	if (j && !try_rebind)
		c64_jit_reset_exec(j);
	c64_vm *old_vm = p->vm;
	new_vm->monitor = &cur->engine->reservation;
	__atomic_store_n(&p->vm, new_vm, __ATOMIC_RELEASE);
	cur->engine->vm = new_vm;
	c64_vm_destroy(old_vm);
	p->vfork_share_vm = false;
	if (p->vfork_pipe_fd >= 0) {
		close(p->vfork_pipe_fd);
		p->vfork_pipe_fd = -1;
	}
	c64_process_capture_auxv(p, new_sp);
	c64_vma_seed_from_vm(p);
	uint64_t released = timing ? c64_monotonic_ns() : 0;
	c64_engine_reset_interp_cache(cur->engine);
	cur->engine->context = (c64_guest_context){.pc = {img.pc}, .sp = new_sp};
	c64_clear_monitor(cur->engine);
	if (j) {
		if (try_rebind) {
			if (!transferred)
				c64_direct_open(new_vm, j->va_mode);
			if (new_vm->direct.mapping && new_vm->direct.flags == old_va_flags &&
				new_vm->direct.bias == old_va_bias) {
				bool cold_exec = p->fork_child;
				p->fork_child = false;
				c64_jit_rebind_exec_preserved(cur->engine, j, cold_exec,
											preserve_ok ? &preserved : nullptr);
				rebound = true;
			} else {
				c64_jit_reset_exec(j);
				c64_chain_sync(cur->engine);
			}
		} else {
			c64_chain_sync(cur->engine);
		}
	} else if (!c64_native_available() && p->run.va_mode != C64_VA_PORTABLE && !new_vm->remote) {
		if (p->desktop)
			new_vm->prefer_wide_aperture = true;
		c64_direct_open(new_vm, p->run.va_mode);
	}
	if (timing) {
		uint64_t ready = c64_monotonic_ns();
		if (j)
			j->exec_ready_time = ready;
		c64_diagnostic("desktop_exec=%d image_ns=%" PRIu64 " transfer_ns=%" PRIu64
						" release_ns=%" PRIu64 " transferred=%u rebound=%u exec_ready_ns=%" PRIu64,
						(int)getpid(), staged - started, transfer_end - transfer_start,
						released - transfer_end, (unsigned)transferred, (unsigned)rebound,
						ready - started);
	}
	return 0;
fail:
	if (interp_fd >= 0)
		close(interp_fd);
	if (new_cmdline_fd >= 0)
		close(new_cmdline_fd);
	free(cmdline_buf);
	if (new_exe_fd >= 0)
		close(new_exe_fd);
	free(new_exe_path);
	free(spans);
	c64_vm_destroy(new_vm);
	c64_elf_destroy(&interp_elf);
	c64_elf_destroy(&main_elf);
	if (main_mapped)
		munmap(main_bytes, main_size);
	else
		free(main_bytes);
	return err == 1 ? c64_exec_fallback(p, "stack") : err;
}

static bool path_is_shebang(const char *path) {
	if (!path || !*path)
		return false;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return false;
	unsigned char b[2] = {0};
	ssize_t n = pread(fd, b, sizeof(b), 0);
	close(fd);
	return n == 2 && b[0] == '#' && b[1] == '!';
}

static bool runner_is_box(const char *runner_path) {
	if (!runner_path)
		return false;
	const char *slash = strrchr(runner_path, '/');
	const char *base = slash ? slash + 1 : runner_path;
	return strstr(base, "box64") != nullptr || strstr(base, "box32") != nullptr ||
		strstr(base, "Box64") != nullptr || strstr(base, "Box32") != nullptr;
}

static const char *x86_env_find(const c64_x86_env *env, const char *key) {
	size_t klen = strlen(key);
	for (size_t i = 0; i < env->count; ++i) {
		const char *e = env->v[i];
		if (e && strncmp(e, key, klen) == 0 && e[klen] == '=')
			return e + klen + 1;
	}
	return nullptr;
}

static int exec_via_x86_runner(c64_process *p, c64_elf_arch x86_arch, const char *target_path,
								const char *interp_arg, const char *script_path,
								const c64_exec_strings *args, size_t arg_start, const c64_exec_strings *env,
								int image_fd, bool from_fex) {
	const char *runner_path = nullptr;
	int runner_fd = -1;
	if (x86_arch == C64_ELF_X86_64) {
		runner_path = p->x86_64_runner_path;
		runner_fd = p->x86_64_runner_fd;
	} else if (x86_arch == C64_ELF_I386) {
		if (p->i386_runner_path) {
			runner_path = p->i386_runner_path;
			runner_fd = p->i386_runner_fd;
		} else if (from_fex) {
			runner_path = p->x86_64_runner_path;
			runner_fd = p->x86_64_runner_fd;
		}
	}
	if (!runner_path && runner_fd < 0)
		return -ENOENT;
	c64_x86_env senv = {0};
	int err = c64_x86_sanitize_env(p, runner_path, env->v, env->count, from_fex, &senv);
	if (err)
		return err;
	const char *box_bash = nullptr;
	if (from_fex && image_fd < 0 && (!script_path || !*script_path) && runner_is_box(runner_path) &&
		path_is_shebang(target_path)) {
		const char *cand = x86_env_find(&senv, "BOX64_BASH");
		if (cand && *cand && access(cand, X_OK) == 0)
			box_bash = cand;
	}
	size_t tail = args->count > arg_start ? args->count - arg_start : 0;
	char **v = calloc(tail + 7u, sizeof(*v));
	if (!v) {
		c64_x86_env_destroy(&senv);
		return -ENOMEM;
	}
	char fd_target[32];
	size_t k = 0;
	/* Preserve full runner path in argv[0]: box64 resolves itself from argv[0]
		when invoked from outside PATH. */
	v[k++] = (char *)(runner_path ? runner_path : "x86-runner");
	if (box_bash)
		v[k++] = (char *)box_bash;
	v[k++] = image_fd >= 0 ? fd_target : (char *)target_path;
	if (interp_arg && *interp_arg)
		v[k++] = (char *)interp_arg;
	if (script_path && *script_path)
		v[k++] = (char *)script_path;
	for (size_t j = arg_start; j < args->count; ++j)
		v[k++] = args->v[j];
	err = c64_exec_run_host(p, runner_path, v, senv.v, image_fd, image_fd >= 0 ? fd_target : nullptr,
					runner_fd, false);
	free(v);
	c64_x86_env_destroy(&senv);
	return err;
}

static const char *env_find_val(const c64_exec_strings *env, const char *key) {
	size_t klen = strlen(key);
	for (size_t i = 0; i < env->count; ++i) {
		const char *e = env->v[i];
		if (e && !strncmp(e, key, klen) && e[klen] == '=')
			return e + klen + 1;
	}
	return nullptr;
}

static bool env_is_off(const char *v) {
	return v && (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false"));
}

static void strings_append_literal(c64_exec_strings *s, const char *lit) {
	char *dup = strdup(lit);
	if (!dup)
		return;
	char **nv = realloc(s->v, (s->count + 2u) * sizeof(*nv));
	if (!nv) {
		free(dup);
		return;
	}
	s->v = nv;
	s->v[s->count++] = dup;
	s->v[s->count] = nullptr;
}

/* When Route 1 host EGL/GLES 3.2 thunks are active on an EGL/GLES-native RV64 host,
	Chromium/Electron/CEF gpu-process children that did not specify an ANGLE backend
	(or defaulted to desktop GL/GLX) fail without a guest Mesa DRM driver. Steer
	them transparently onto ANGLE OpenGL ES over EGL while respecting explicit
	--disable-gpu / --use-gl=disabled / software / virpipe selections. */
static void maybe_inject_gpu_process_args(c64_exec_strings *args, const c64_exec_strings *env) {
	bool is_gpu = false, is_chromium_child = false, has_use_gl = false, has_use_angle = false;
	bool has_ignore_bl = false, has_no_sandbox = false;
	bool has_disable_gpu_sb = false, has_disable_seccomp = false;
	bool skip_gpu = false;
	size_t gl_idx = SIZE_MAX, angle_idx = SIZE_MAX;
	for (size_t i = 1; i < args->count; ++i) {
		const char *a = args->v[i];
		if (!a)
			continue;
		if (!strcmp(a, "--type=gpu-process")) {
			is_gpu = true;
			is_chromium_child = true;
		} else if (!strcmp(a, "--type=utility") || !strcmp(a, "--type=renderer") ||
					!strcmp(a, "--type=zygote")) {
			is_chromium_child = true;
		} else if (!strcmp(a, "--disable-gpu") || !strcmp(a, "--use-gl=disabled") ||
				!strcmp(a, "--use-gl=swiftshader") || !strcmp(a, "--use-angle=swiftshader") ||
				!strcmp(a, "--use-angle=swiftshader-webgl") || !strcmp(a, "--use-angle=vulkan"))
			skip_gpu = true;
		else if (!strncmp(a, "--use-gl=", 9)) {
			has_use_gl = true;
			if (!strcmp(a, "--use-gl=desktop") || !strcmp(a, "--use-gl=egl"))
				gl_idx = i;
		} else if (!strncmp(a, "--use-angle=", 12)) {
			has_use_angle = true;
			if (!strcmp(a, "--use-angle=gl") || !strcmp(a, "--use-angle=gl-egl") ||
				!strcmp(a, "--use-angle=default"))
				angle_idx = i;
		} else if (!strcmp(a, "--ignore-gpu-blocklist"))
			has_ignore_bl = true;
		else if (!strcmp(a, "--no-sandbox"))
			has_no_sandbox = true;
		else if (!strcmp(a, "--disable-gpu-sandbox"))
			has_disable_gpu_sb = true;
		else if (!strcmp(a, "--disable-seccomp-filter-sandbox"))
			has_disable_seccomp = true;
	}
	if (!is_chromium_child)
		return;
	const char *el_sb = env_find_val(env, "ELECTRON_DISABLE_SANDBOX");
	if (!has_no_sandbox && el_sb && !strcmp(el_sb, "1"))
		has_no_sandbox = true;
	if (has_no_sandbox && !has_disable_seccomp)
		strings_append_literal(args, "--disable-seccomp-filter-sandbox");
	if (is_gpu && has_no_sandbox && !has_disable_gpu_sb)
		strings_append_literal(args, "--disable-gpu-sandbox");
	if (!is_gpu)
		return;
	const char *tr = env_find_val(env, "CRAFT64_GFX_TRACE");
	bool trace = tr && !strcmp(tr, "1");
	if (trace) {
		fprintf(stderr, "[c64-gfx] gpu-process exec skip=%d gl=%d angle=%d:", (int)skip_gpu,
				(int)has_use_gl, (int)has_use_angle);
		for (size_t i = 1; i < args->count; ++i)
			if (args->v[i] && (!strncmp(args->v[i], "--use-", 6) ||
								!strncmp(args->v[i], "--disable-", 10) ||
								!strncmp(args->v[i], "--ignore-", 9)))
				fprintf(stderr, " %s", args->v[i]);
		fprintf(stderr, "\n");
	}
	if (skip_gpu)
		return;
	if (env_is_off(env_find_val(env, "CRAFT64_AUTO_GLES_EGL")) ||
		env_is_off(env_find_val(env, "CRAFT64_GRAPHICS_THUNKS")))
		return;
	const char *sw = env_find_val(env, "LIBGL_ALWAYS_SOFTWARE");
	if (sw && !strcmp(sw, "1"))
		return;
	const char *gal = env_find_val(env, "GALLIUM_DRIVER");
	if (gal && (!strcmp(gal, "virpipe") || !strcmp(gal, "llvmpipe") || !strcmp(gal, "softpipe")))
		return;
	if (access("/dev/dri/renderD128", R_OK | W_OK) != 0)
		return;
	if (gl_idx != SIZE_MAX) {
		char *rep = strdup("--use-gl=angle");
		if (rep) {
			free(args->v[gl_idx]);
			args->v[gl_idx] = rep;
		}
	} else if (!has_use_gl) {
		strings_append_literal(args, "--use-gl=angle");
	}
	if (angle_idx != SIZE_MAX) {
		char *rep = strdup("--use-angle=gles-egl");
		if (rep) {
			free(args->v[angle_idx]);
			args->v[angle_idx] = rep;
		}
	} else if (!has_use_angle) {
		strings_append_literal(args, "--use-angle=gles-egl");
	}
	if (!has_ignore_bl)
		strings_append_literal(args, "--ignore-gpu-blocklist");
	if (trace)
		fprintf(stderr, "[c64-gfx] gpu-process steered to --use-gl=angle --use-angle=gles-egl (argc=%zu)\n",
				args->count);
}

static bool exec_fd_is_appimage(int fd) {
	unsigned char hdr[16] = {0};
	ssize_t n = pread(fd, hdr, sizeof(hdr), 0);
	return n >= 11 && hdr[0] == 0x7fu && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
			hdr[8] == 'A' && hdr[9] == 'I' && (hdr[10] == 1u || hdr[10] == 2u);
}

static int64_t exec_call(c64_desktop_call *c, const uint64_t a[6], bool at) {
	c64_process *p = c->p;
	unsigned i = at ? 1 : 0;
	char orig_path[C64_PATH_LIMIT], path[C64_PATH_LIMIT];
	if (at && (a[4] & ~(uint64_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)))
		return -EINVAL;
	int err = c64_guest_path(p->vm, a[i], orig_path);
	if (err)
		return -err;
	err = c64_desktop_path(c, at ? a[0] : C64_AT_FDCWD, a[i], !at || !(a[4] & AT_SYMLINK_NOFOLLOW), path);
	if (err)
		return err;
	int fd = -1;
	bool arm = false;
	if (!at && c64_exec_is_bin_path(path)) {
		char rootfs_resolved[C64_PATH_LIMIT];
		fd = c64_exec_open_rootfs_arm64(p, path, rootfs_resolved);
		if (fd >= 0) {
			memcpy(path, rootfs_resolved, strlen(rootfs_resolved) + 1);
			arm = true;
		}
	}
	if (fd < 0) {
		int dir = at ? c64_desktop_dir(c, a[0], path) : AT_FDCWD;
		fd = at && !*path && (a[4] & AT_EMPTY_PATH)
				? fcntl(dir, F_DUPFD_CLOEXEC, 3)
				: openat(dir, path,
							O_RDONLY | O_CLOEXEC | O_NONBLOCK |
								(at && (a[4] & AT_SYMLINK_NOFOLLOW) ? O_NOFOLLOW : 0));
		if (fd < 0)
			return -errno;
	}
	char proc[64];
	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
	if ((fcntl(fd, F_GETFL) & O_PATH) != 0) {
		int readable = open(proc, O_RDONLY | O_CLOEXEC);
		if (readable >= 0) {
			close(fd);
			fd = readable;
			snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
		}
	}
	ssize_t n = readlink(proc, path, sizeof(path));
	c64_elf_arch elf_arch = arm ? C64_ELF_AARCH64 : c64_classify_elf_fd(fd);
	arm = elf_arch == C64_ELF_AARCH64;
	if (n <= 0 || (size_t)n >= sizeof(path)) {
		close(fd);
		return -ENOENT;
	}
	path[n] = 0;
	struct stat opened, named;
	bool path_matches = stat(path, &named) == 0 && fstat(fd, &opened) == 0 &&
						named.st_dev == opened.st_dev && named.st_ino == opened.st_ino;
	bool by_fd = at || !path_matches;
	if (faccessat(AT_FDCWD, proc, X_OK, AT_EACCESS) < 0) {
		err = -errno;
		close(fd);
		return err;
	}
	bool shebang_arm = false;
	c64_elf_arch shebang_x86 = C64_ELF_OTHER;
	int interp_fd = -1;
	char interp[256] = {0}, interp_arg[256] = {0}, interp_path[C64_PATH_LIMIT] = {0};
	if (elf_arch == C64_ELF_OTHER && c64_exec_parse_shebang(fd, interp, interp_arg)) {
		int ifd = c64_exec_open_rootfs_arm64(p, interp, interp_path);
		if (ifd >= 0) {
			interp_fd = ifd;
			shebang_arm = true;
		} else if (interp[0] == '/') {
			ifd = open(interp, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
			if (ifd >= 0) {
				c64_elf_arch iarch = c64_classify_elf_fd(ifd);
				if (iarch == C64_ELF_AARCH64) {
					memcpy(interp_path, interp, strlen(interp) + 1);
					interp_fd = ifd;
					shebang_arm = true;
				} else if (path_matches &&
							((iarch == C64_ELF_X86_64 && p->x86_64_runner_path) ||
							(iarch == C64_ELF_I386 && p->i386_runner_path))) {
					memcpy(interp_path, interp, strlen(interp) + 1);
					shebang_x86 = iarch;
					close(ifd);
				} else {
					close(ifd);
				}
			}
		}
	}
	c64_exec_strings args = {0}, env = {0};
	err = c64_exec_read_strings(p, a[i + 1], &args);
	if (!err)
		err = c64_exec_read_strings(p, a[i + 2], &env);
	if (!err && arm && !shebang_arm && p->run.replace_fex && p->x86_64_runner_path) {
		size_t fex_tidx = 0;
		c64_elf_arch fex_arch = C64_ELF_OTHER;
		char fex_target[C64_PATH_LIMIT];
		if (c64_x86_match_fex(p, path, args.v, args.count, &fex_tidx, &fex_arch, fex_target)) {
			err = exec_via_x86_runner(p, fex_arch, fex_target, nullptr, nullptr, &args,
									fex_tidx + 1u, &env, -1, true);
			close(fd);
			c64_exec_free_strings(&args);
			c64_exec_free_strings(&env);
			return err;
		}
	}
	if (!err && ((elf_arch == C64_ELF_X86_64 && p->x86_64_runner_path) ||
				(elf_arch == C64_ELF_I386 && p->i386_runner_path))) {
		err = exec_via_x86_runner(p, elf_arch, path, nullptr, nullptr, &args, 1u, &env,
								by_fd ? fd : -1, false);
		close(fd);
		c64_exec_free_strings(&args);
		c64_exec_free_strings(&env);
		return err;
	}
	if (!err && shebang_x86 != C64_ELF_OTHER) {
		err = exec_via_x86_runner(p, shebang_x86, interp_path, interp_arg,
								!at && orig_path[0] ? orig_path : path, &args, 1u, &env, -1, false);
		close(fd);
		c64_exec_free_strings(&args);
		c64_exec_free_strings(&env);
		return err;
	}
	int script_gfd = -1;
	char script_fd_path[64] = {0};
	if (!err && shebang_arm && !path_matches) {
		/* Unlinked or memfd-backed scripts (e.g. Alpine apk triggers via fexecve)
			cannot be reopened by pathname; expose a non-CLOEXEC dup via /proc/self/fd/N. */
		int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
		if (dup_fd < 0) {
			err = -errno;
		} else {
			(void)lseek(dup_fd, 0, SEEK_SET);
			int64_t gfd = c64_desktop_install(p, dup_fd, false, 0);
			if (gfd < 0) {
				err = (int)gfd;
			} else {
				script_gfd = (int)gfd;
				snprintf(script_fd_path, sizeof(script_fd_path), "/proc/self/fd/%d", script_gfd);
			}
		}
	}
	if (!err && shebang_arm && interp_fd >= 0) {
		size_t extra = interp_arg[0] ? 3u : 2u;
		size_t tail = args.count > 1 ? args.count - 1 : 0;
		c64_exec_strings sargs = {.v = calloc(extra + tail + 1, sizeof(*sargs.v)), .count = extra + tail};
		if (sargs.v) {
			size_t k = 0;
			sargs.v[k++] = interp;
			if (interp_arg[0])
				sargs.v[k++] = interp_arg;
			sargs.v[k++] = script_fd_path[0] ? script_fd_path
											: (!at && orig_path[0] ? orig_path : path);
			for (size_t j = 1; j < args.count; ++j)
				sargs.v[k++] = args.v[j];
			int inproc = exec_arm64_in_process(p, interp_fd, interp_path, &sargs, &env);
			free(sargs.v);
			if (inproc <= 0) {
				if (inproc < 0 && script_gfd >= 0) {
					pthread_mutex_lock(&p->fd_lock);
					c64_fd_slot *slots = c64_fd_slots(p);
					c64_file *sf = slots[script_gfd].file;
					slots[script_gfd] = (c64_fd_slot){0};
					pthread_mutex_unlock(&p->fd_lock);
					if (sf)
						c64_file_release(p, sf);
				}
				close(interp_fd);
				close(fd);
				c64_exec_free_strings(&args);
				c64_exec_free_strings(&env);
				return inproc;
			}
		}
	}
	if (interp_fd >= 0)
		close(interp_fd);
	if (!err && arm && !shebang_arm) {
		maybe_inject_gpu_process_args(&args, &env);
		if (!env_find_val(&env, "APPIMAGE_EXTRACT_AND_RUN") && exec_fd_is_appimage(fd))
			strings_append_literal(&env, "APPIMAGE_EXTRACT_AND_RUN=1");
	}
	if (!err && arm && !shebang_arm) {
		int inproc = exec_arm64_in_process(p, fd, path, &args, &env);
		if (inproc <= 0) {
			close(fd);
			c64_exec_free_strings(&args);
			c64_exec_free_strings(&env);
			return inproc;
		}
	}
	if (!err && (arm || shebang_arm)) {
		char **v = calloc(args.count + 24, sizeof(*v));
		if (!p->launcher_path && p->launcher_fd < 0)
			err = -ENOENT;
		else if (!v)
			err = -ENOMEM;
		else {
			size_t k = 0;
			const char *lpath = p->launcher_path ? p->launcher_path : "craft64";
			const char *base = strrchr(lpath, '/');
			v[k++] = (char *)(base ? base + 1 : lpath);
			v[k++] = "--desktop";
			if (p->run.cache_mode != C64_CACHE_DEFAULT) {
				v[k++] = "--artifact-cache";
				v[k++] = p->run.cache_mode == C64_CACHE_OFF ? "off" : (char *)p->run.cache_directory;
			}
			if (p->rootfs_path && access(p->rootfs_path, R_OK | X_OK) == 0) {
				v[k++] = "--rootfs";
				v[k++] = (char *)p->rootfs_path;
			}
			if (p->x86_64_runner_path) {
				v[k++] = "--x86-64-runner";
				v[k++] = p->x86_64_runner_path;
			}
			if (p->i386_runner_path) {
				v[k++] = "--i386-runner";
				v[k++] = p->i386_runner_path;
			}
			if (p->run.replace_fex)
				v[k++] = "--replace-fex";
			char number[32];
			if (arm && by_fd) {
				v[k++] = "--craft64-internal-image-fd";
				v[k++] = number;
			}
			if (shebang_arm) {
				v[k++] = "--argv0";
				v[k++] = interp;
				v[k++] = "--";
				v[k++] = interp_path;
				if (interp_arg[0])
					v[k++] = interp_arg;
				v[k++] = script_fd_path[0] ? script_fd_path : (orig_path[0] ? orig_path : path);
				for (size_t j = 1; j < args.count; ++j)
					v[k++] = args.v[j];
				err = c64_exec_run_host(p, p->launcher_path, v, env.v, -1, nullptr, p->launcher_fd, true);
			} else {
				v[k++] = "--argv0";
				v[k++] = args.count ? args.v[0] : path;
				v[k++] = "--";
				v[k++] = path;
				for (size_t j = 1; j < args.count; ++j)
					v[k++] = args.v[j];
				err = c64_exec_run_host(p, p->launcher_path, v, env.v, by_fd ? fd : -1, number, p->launcher_fd, true);
			}
		}
		free(v);
	} else if (!err)
		err = c64_exec_run_host(p, by_fd ? nullptr : path, args.v, env.v, by_fd ? fd : -1, nullptr, -1, false);
	if (script_gfd >= 0) {
		pthread_mutex_lock(&p->fd_lock);
		c64_fd_slot *slots = c64_fd_slots(p);
		c64_file *sf = slots[script_gfd].file;
		slots[script_gfd] = (c64_fd_slot){0};
		pthread_mutex_unlock(&p->fd_lock);
		if (sf)
			c64_file_release(p, sf);
	}
	close(fd);
	c64_exec_free_strings(&args);
	c64_exec_free_strings(&env);
	return err;
}

int64_t c64_desktop_exec(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	struct rusage usage = {0};
	switch (nr) {
	case 221:
	case 281:
		return exec_call(c, a, nr == 281);
	case 129:
		if ((pid_t)a[0] == -1 && (int)a[1] != 0)
			return -EPERM;
		return c64_host_result(kill((pid_t)a[0], (int)a[1]));
	case 260: {
		int status = 0;
		int64_t pid;
		C64_RETRY_INTR(pid, c->p, wait4((pid_t)a[0], &status, (int)a[2], &usage));
		if (pid > 0 && ((a[1] && c64_copyout(c->p, a[1], &status, sizeof(status))) ||
						(a[3] && c64_copyout(c->p, a[3], &usage, sizeof(usage)))))
			return -EFAULT;
		return pid;
	}
	case 95: {
		uint64_t id = a[1];
#ifdef P_PIDFD
		const unsigned p_pidfd = (unsigned)P_PIDFD;
#else
		const unsigned p_pidfd = 3u;
#endif
		if ((unsigned)a[0] == p_pidfd) {
			int pfd = c64_desktop_fd(c, a[1]);
			if (pfd < 0)
				return -EBADF;
			id = (uint64_t)(unsigned)pfd;
		}
		siginfo_t si = {0};
		int64_t ret;
		C64_RETRY_INTR(ret, c->p, syscall(SYS_waitid, a[0], id, &si, a[3], &usage));
		if (ret < 0)
			return ret;
		if ((a[2] && c64_copyout(c->p, a[2], &si, sizeof(si))) ||
			(a[4] && c64_copyout(c->p, a[4], &usage, sizeof(usage))))
			return -EFAULT;
		return 0;
	}
	default:
		*handled = false;
		return 0;
	}
}
#endif
