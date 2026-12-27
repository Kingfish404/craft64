#define _POSIX_C_SOURCE 200809L
#include "runtime/executor/executor.h"
#include "core/base/monotonic.h"
#include "cli/options.h"
#include "cli/profile_ini.h"
#include "cli/subcmd.h"
#include "core/base/format.h"
#include "craft64/darwin.h"
#include "craft64/version.h"
#include "os/darwin/darwin.h"
#include "os/linux/personality.h"
#include "os/loader/warm.h"
#include "compile/artifact/artifact.h"
#include "core/host/linux/host.h"
#include "core/host/linux/rx_mem.h"
#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/auxv.h>
#endif

extern char **environ;

static size_t stream_output(void *opaque, unsigned fd, c64_byte_span bytes) {
	(void)opaque;
	ssize_t n;
	do
		n = write((int)fd, bytes.data, bytes.size);
	while (n < 0 && errno == EINTR);
	return n > 0 ? (size_t)n : 0;
}

static int outcome(c64_report_view v) {
	if ((v.stdout_bytes.size &&
		fwrite(v.stdout_bytes.data, 1, v.stdout_bytes.size, stdout) != v.stdout_bytes.size) ||
		(v.stderr_bytes.size &&
		fwrite(v.stderr_bytes.data, 1, v.stderr_bytes.size, stderr) != v.stderr_bytes.size) ||
		fflush(stdout) != 0 || fflush(stderr) != 0)
		return 125;
	if (v.kind == C64_EXIT_PROCESS)
		return v.process_status;
	static const struct { const char *reason; int status; } exits[] = {
		[C64_EXIT_LIMIT] = {"instruction_limit", 124}, [C64_EXIT_UNSUPPORTED] = {"unsupported_instruction", 132},
		[C64_EXIT_EXCEPTION] = {"illegal_instruction", 132}, [C64_EXIT_FAULT] = {"guest_fault", 139},
		[C64_EXIT_INTERNAL] = {"internal_error", 125}, [C64_EXIT_BREAKPOINT] = {"breakpoint", 133}
	};
	unsigned kind = (unsigned)v.kind;
	if (kind >= sizeof(exits) / sizeof(exits[0]) || !exits[kind].reason) kind = C64_EXIT_INTERNAL;
	char encoding[32] = "", fault[64] = "";
	if (v.has_instruction && !c64_format(encoding, sizeof(encoding), " encoding=0x%08" PRIx32, v.encoding))
		return 125;
	if (v.kind == C64_EXIT_FAULT && !c64_format(fault, sizeof(fault), " address=0x%" PRIx64 " access=%u",
												v.fault.address.value, (unsigned)v.fault.access))
		return 125;
	c64_diagnostic("error=%s pc=0x%" PRIx64 " instructions=%" PRIu64 "%s%s",
					exits[kind].reason, v.pc.value, v.instructions, encoding, fault);
	return exits[kind].status;
}

/* Expand the same ordered counters into printf labels and their arguments. */
#define JIT_COUNTERS(F, ALIAS) \
	F(compiled_blocks) F(pretranslated_blocks) F(cache_hits) F(cache_misses) F(negative_hits) \
	F(unsupported_blocks) F(invalidations) F(executed_blocks) F(native_instructions) F(fallbacks) \
	F(fallback_instructions) F(tlb_hits) F(tlb_misses) F(code_bytes) F(fault_points) F(loads) F(stores) \
	F(branches) F(jumps) F(native_faults) F(syscall_exits) ALIAS(memory_helper_calls, s->tlb_misses + s->direct_slow) \
	F(instruction_helper_calls) ALIAS(guest_code_insns, s->guest_code_instructions) \
	ALIAS(body_host_insns, s->body_host_instructions) ALIAS(measured_host_insns, s->measured_host_instructions) \
	F(frame_spills) F(frame_reloads) F(trampoline_calls) F(direct_loads) F(direct_stores) F(direct_faults) \
	F(direct_slow) F(chain_hits) F(chain_misses) F(ras_hits) F(ras_mismatches) F(ras_overflows) F(ras_underflows)
#define LOADER_COUNTERS(F) \
	F(compile_requests) F(pack_hits) F(pack_writes) F(aot_requests) F(aot_index_hits) F(aot_installs) \
	F(aot_prepare_ns) F(vector_instructions) F(vector_configs) F(resident_blocks) F(resident_code_bytes) \
	F(aot_index_entries) F(artifact_cache_bytes)
#define LABEL(name) " " #name "=%" PRIu64
#define ALIAS_LABEL(name, value) " " #name "=%" PRIu64
#define ARG(name) , s->name
#define ALIAS_ARG(name, value) , (value)

static void print_stats(const c64_jit_stats *s) {
	c64_diagnostic("jit_stats" JIT_COUNTERS(LABEL, ALIAS_LABEL) " codegen_abi_id=%u"
					JIT_COUNTERS(ARG, ALIAS_ARG), (unsigned)C64_NATIVE_ABI);
}

#define CACHE_LABEL(name) \
	" " #name "_lookups=%" PRIu64 " " #name "_rejects=%" PRIu64 " " #name "_installs=%" PRIu64
#define CACHE_ARG(id) c[id].lookups, c[id].rejects, c[id].installs
static void print_loader_run(uint64_t run, uint64_t ns, const c64_jit_totals *totals) {
	const c64_jit_stats *s = &totals->jit;
	const c64_cache_counts *c = totals->cache.source;
	c64_diagnostic("loader_run=%" PRIu64 " run_ns=%" PRIu64 LOADER_COUNTERS(LABEL)
					CACHE_LABEL(shm) CACHE_LABEL(memo) CACHE_LABEL(bundle) CACHE_LABEL(pack),
					run, ns LOADER_COUNTERS(ARG), CACHE_ARG(C64_SHM), CACHE_ARG(C64_MEMO),
					CACHE_ARG(C64_BUNDLE), CACHE_ARG(C64_PACK));
}

static c64_binfmt_context detect_binfmt(void) {
	c64_binfmt_context ctx = {0};
#ifdef __linux__
	unsigned long flags = getauxval(AT_FLAGS);
	unsigned long execfd = getauxval(AT_EXECFD);
	ctx.preserve_argv0 = (flags & 1UL) != 0;
	if (execfd > 0 && execfd <= (unsigned long)INT_MAX) {
		ctx.has_execfd = true;
		ctx.execfd = (int)execfd;
		(void)fcntl(ctx.execfd, F_SETFD, FD_CLOEXEC);
	}
#endif
	return ctx;
}

#if defined(C64_ENABLE_DARWIN) && C64_ENABLE_DARWIN
static bool try_read_macho_image(const c64_image_config *image, uint8_t **out_buf, size_t *out_len) {
	*out_buf = nullptr;
	*out_len = 0;
	if (image == nullptr)
		return false;
	int fd = -1;
	bool owned = false;
	if (image->use_program_fd && image->program_fd >= 0) {
		fd = image->program_fd;
	} else {
		const char *path =
			image->program ? image->program
						: (image->argc > 0 && image->argv ? image->argv[0] : nullptr);
		if (!path || !*path)
			return false;
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			return false;
		owned = true;
	}
	uint8_t head[4] = {0};
	ssize_t n = pread(fd, head, sizeof(head), 0);
	if (n != 4 || !c64_macho_is_file((c64_byte_span){head, 4})) {
		if (owned)
			close(fd);
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4 ||
		(uint64_t)st.st_size > 256u * 1024u * 1024u) {
		if (owned)
			close(fd);
		return false;
	}
	size_t total = (size_t)st.st_size;
	uint8_t *buf = malloc(total);
	if (!buf) {
		if (owned)
			close(fd);
		return false;
	}
	memcpy(buf, head, 4);
	size_t pos = 4;
	while (pos < total) {
		ssize_t r = pread(fd, buf + pos, total - pos, (off_t)pos);
		if (r <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			free(buf);
			if (owned)
				close(fd);
			return false;
		}
		pos += (size_t)r;
	}
	if (owned)
		close(fd);
	*out_buf = buf;
	*out_len = total;
	return true;
}
#endif

static bool desktop_route1_gpu_active(void) {
	const char *gt = getenv("CRAFT64_GRAPHICS_THUNKS");
	if (gt && (!strcmp(gt, "0") || !strcmp(gt, "off") || !strcmp(gt, "false")))
		return false;
	const char *sw = getenv("LIBGL_ALWAYS_SOFTWARE");
	if (sw && !strcmp(sw, "1"))
		return false;
	const char *gal = getenv("GALLIUM_DRIVER");
	if (gal && (!strcmp(gal, "virpipe") || !strcmp(gal, "llvmpipe") || !strcmp(gal, "softpipe")))
		return false;
	return access("/dev/dri/renderD128", R_OK | W_OK) == 0;
}

static bool is_appimage_elf(const c64_cli_options *options) {
	unsigned char hdr[16] = {0};
	ssize_t n = -1;
	if (options->image.use_program_fd && options->image.program_fd >= 0) {
		n = pread(options->image.program_fd, hdr, sizeof(hdr), 0);
	} else {
		const char *path =
			options->image.program
				? options->image.program
				: (options->image.argc > 0 && options->image.argv ? options->image.argv[0] : nullptr);
		if (path && *path) {
			int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
			if (fd >= 0) {
				n = pread(fd, hdr, sizeof(hdr), 0);
				close(fd);
			}
		}
	}
	return n >= 11 && hdr[0] == 0x7fu && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
			hdr[8] == 'A' && hdr[9] == 'I' && (hdr[10] == 1u || hdr[10] == 2u);
}

static void apply_desktop_env_defaults(c64_cli_options *options) {
	if (!options || !options->run.desktop)
		return;
	bool changed = false;
	if (!getenv("GSETTINGS_SCHEMA_DIR") && options->image.rootfs) {
		char dir[4096], probe[4096];
		struct stat st;
		const char *sep = strcmp(options->image.rootfs, "/") == 0 ? "" : "/";
		if (c64_format(dir, sizeof(dir), "%s%susr/share/glib-2.0/schemas", options->image.rootfs,
						sep) &&
			c64_format(probe, sizeof(probe), "%s/gschemas.compiled", dir) &&
			stat(probe, &st) == 0 && S_ISREG(st.st_mode) &&
			setenv("GSETTINGS_SCHEMA_DIR", dir, 0) == 0)
			changed = true;
	}
	const char *dpy = getenv("DISPLAY");
	if (dpy && *dpy && !getenv("XAUTHORITY")) {
		const char *home = getenv("HOME");
		char xauth[4096];
		if (home && home[0] == '/' &&
			c64_format(xauth, sizeof(xauth), "%s/.Xauthority", home) &&
			access(xauth, R_OK) == 0 && setenv("XAUTHORITY", xauth, 0) == 0)
			changed = true;
	}
	const char *wl = getenv("WAYLAND_DISPLAY");
	const char *gdk_be = getenv("GDK_BACKEND");
	const char *qt_qpa = getenv("QT_QPA_PLATFORM");
	if (dpy && *dpy && !getenv("CRAFT64_WAYLAND") &&
		(!gdk_be || strcmp(gdk_be, "wayland") != 0) &&
		(!qt_qpa || strncmp(qt_qpa, "wayland", 7) != 0)) {
		if (wl && *wl && unsetenv("WAYLAND_DISPLAY") == 0)
			changed = true;
		const char *st = getenv("XDG_SESSION_TYPE");
		if (st && strcmp(st, "wayland") == 0 && setenv("XDG_SESSION_TYPE", "x11", 1) == 0)
			changed = true;
		if (!gdk_be && setenv("GDK_BACKEND", "x11", 0) == 0)
			changed = true;
		static const char *const wl_vars[] = {
			"SDL_VIDEODRIVER",
			"SDL_VIDEO_DRIVER",
			"WINIT_UNIX_BACKEND",
			"CLUTTER_BACKEND",
		};
		for (size_t i = 0; i < sizeof(wl_vars) / sizeof(wl_vars[0]); ++i) {
			const char *v = getenv(wl_vars[i]);
			if (v && strcmp(v, "wayland") == 0 && setenv(wl_vars[i], "x11", 1) == 0)
				changed = true;
		}
	}
	if (!getenv("LIBGL_KOPPER_DISABLE") && setenv("LIBGL_KOPPER_DISABLE", "1", 0) == 0)
		changed = true;
	if (!getenv("QTWEBENGINE_DISABLE_SANDBOX") &&
		setenv("QTWEBENGINE_DISABLE_SANDBOX", "1", 0) == 0)
		changed = true;
	if (!getenv("ELECTRON_DISABLE_SANDBOX") &&
		setenv("ELECTRON_DISABLE_SANDBOX", "1", 0) == 0)
		changed = true;
	if (!getenv("APPIMAGE_EXTRACT_AND_RUN") && is_appimage_elf(options) &&
		setenv("APPIMAGE_EXTRACT_AND_RUN", "1", 0) == 0)
		changed = true;
	if (desktop_route1_gpu_active()) {
		if (!getenv("QT_XCB_GL_INTEGRATION") &&
			setenv("QT_XCB_GL_INTEGRATION", "xcb_egl", 0) == 0)
			changed = true;
		if (!getenv("QT_OPENGL") && setenv("QT_OPENGL", "es2", 0) == 0)
			changed = true;
		if (!getenv("ANGLE_DEFAULT_PLATFORM") &&
			setenv("ANGLE_DEFAULT_PLATFORM", "opengles", 0) == 0)
			changed = true;
	}
	if (changed && !options->guest_environment)
		options->image.envp = environ;
}

static c64_status rootfs_errno_status(int error) {
	if (error == 0 || error == ENOENT || error == ENOTDIR)
		return C64_ERR_NOT_FOUND;
	if (error == EACCES || error == EPERM || error == ELOOP)
		return C64_ERR_PERMISSION;
	if (error == ENOMEM)
		return C64_ERR_NOMEM;
	if (error == ENOEXEC || error == ENAMETOOLONG || error == EISDIR || error == EINVAL)
		return C64_ERR_FORMAT;
	return C64_ERR_INTERNAL;
}

int main(int argc, char **argv) {
	c64_set_host_argv(argc, argv);
	c64_cli_options options;
	c64_binfmt_context binfmt = detect_binfmt();
	int sub_status = 0;
	if (c64_cli_try_subcmd(argc, argv, &binfmt, &sub_status)) {
		if (binfmt.has_execfd)
			close(binfmt.execfd);
		return sub_status;
	}
	int code = c64_cli_parse_binfmt(argc, argv, environ, c64_host_capabilities().available_cpus,
									&binfmt, &options);
	if (code != 0) {
		if (binfmt.has_execfd)
			close(binfmt.execfd);
		c64_diagnostic("error=%s option=%s detail=\"%s\"",
						code == 2 ? "usage" : "launch", options.error_option, options.error);
		if (code == 2)
			fputs("Try 'craft64 --help' for usage.\n", stderr);
		return code;
	}
	if (options.action == C64_CLI_HELP) {
		c64_cli_usage(stdout);
		return 0;
	}
	if (options.action == C64_CLI_VERSION) {
		puts("craft64 " C64_VERSION " (" C64_CALVER ")" C64_BUILD_SUFFIX);
		return 0;
	}
	if (options.image_fd >= 0)
		(void)fcntl(options.image_fd, F_SETFD, FD_CLOEXEC);
	(void)c64_cli_apply_binfmt_profile(&options);
	c64_guest_probe probe;
	c64_cli_probe_binary(&options.image, &probe);
	bool auto_rootfs_failed = false;
	if (!options.image.rootfs && !options.rootfs_disabled) {
		if (!c64_cli_default_rootfs_for(&options, argv[0], &probe))
			auto_rootfs_failed = true;
	}
	apply_desktop_env_defaults(&options);
	if (options.run.loader_repeat == 1 && !options.run.desktop)
		options.run.services.output = stream_output;
#if defined(C64_ENABLE_DARWIN) && C64_ENABLE_DARWIN
	uint8_t *macho_buf = nullptr;
	size_t macho_len = 0;
	if (options.executor_fd < 0 && probe.abi == C64_GUEST_MACHO &&
		try_read_macho_image(&options.image, &macho_buf, &macho_len)) {
		if (binfmt.has_execfd)
			close(binfmt.execfd);
		if (options.image_fd >= 0)
			close(options.image_fd);
		c64_guest_profile profile = c64_profile_default();
		profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		c64_engine *eng = nullptr;
		c64_status mst = c64_engine_create(&profile, &eng);
		c64_macho_info minfo = {0};
		if (mst == C64_OK)
			mst = c64_engine_set_zva(eng, 64u);
		if (mst == C64_OK)
			mst = c64_engine_configure(eng, &options.run);
		if (mst == C64_OK) {
			c64_darwin_register_macho_hooks();
			mst = c64_macho_load(c64_engine_memory(eng), (c64_byte_span){macho_buf, macho_len},
								&minfo);
		}
		free(macho_buf);
		if (mst == C64_ERR_ENGINE_UNAVAILABLE) {
			c64_diagnostic("error=engine_unavailable engine=jit requires=rv64gc-linux");
			code = 125;
		} else if (mst != C64_OK) {
			code = mst == C64_ERR_NOMEM || mst == C64_ERR_INTERNAL || mst == C64_ERR_UNSUPPORTED
					? 125
					: 126;
			c64_diagnostic("error=%s detail=%s", code == 126 ? "load" : "launch",
							c64_status_string(mst));
		} else {
			size_t envc = 0;
			if (options.image.envp)
				while (options.image.envp[envc])
					++envc;
			c64_darwin_config dcfg = {
				.argv = (const char *const *)options.image.argv,
				.argc = options.image.argc,
				.envp = (const char *const *)options.image.envp,
				.envc = envc,
				.budget = options.run.budget,
				.services = options.run.services,
				.desktop = options.run.desktop,
			};
			c64_report_view dv = {0};
			mst = c64_darwin_run(eng, &minfo, &dcfg, &dv);
			code = mst == C64_OK ? outcome(dv) : 125;
			if (options.run.jit_stats) {
				c64_jit_stats js = c64_engine_jit_stats(eng);
				print_stats(&js);
			}
		}
		c64_engine_destroy(eng);
		c64_cli_options_destroy(&options);
		return code;
	}
#endif
	c64_loader *loader = nullptr;
	uint64_t started = c64_monotonic_ns();
	c64_status st;
	if (options.executor_fd >= 0 && !c64_exec_boot(options.executor_fd, options.executor_generation)) {
		st = C64_ERR_UNSUPPORTED;
	} else if (options.run.desktop && options.run.executor == C64_EXECUTOR_PROCESS) {
		st = C64_ERR_UNSUPPORTED;
	} else if (auto_rootfs_failed && probe.interp[0] == '/') {
		st = rootfs_errno_status(options.rootfs_probe_errno);
		if (options.run.loader_timing && options.rootfs_probe_errno)
			c64_diagnostic("rootfs_probe_errno=%d", options.rootfs_probe_errno);
	} else {
		st = c64_loader_prepare(&options.image, &options.run, &loader);
	}
	if (binfmt.has_execfd)
		close(binfmt.execfd);
	if (options.image_fd >= 0)
		close(options.image_fd);
	if (st == C64_ERR_ENGINE_UNAVAILABLE) {
		c64_diagnostic("error=engine_unavailable engine=jit requires=rv64gc-linux");
		code = 125;
	} else if (st != C64_OK) {
		code =
			st == C64_ERR_NOMEM || st == C64_ERR_INTERNAL || st == C64_ERR_UNSUPPORTED ? 125 : 126;
		c64_diagnostic("error=%s detail=%s", code == 126 ? "load" : "launch", c64_status_string(st));
		if (st == C64_ERR_FORMAT && options.binfmt_active && probe.elf_machine != 0u &&
			probe.elf_machine != 183u) {
			c64_diagnostic(
				"hint=binfmt_wrong_arch e_machine=%u expected=183 action=check_/proc/sys/fs/binfmt_misc/craft64-aarch64",
				(unsigned)probe.elf_machine);
		}
		if (st == C64_ERR_INTERNAL && c64_icache_syscall_blocked() && c64_icache_syscall_errno()) {
			c64_diagnostic(
				"hint=riscv_flush_icache_blocked errno=%d action=allow_riscv_flush_icache_and_riscv_hwprobe_in_seccomp",
				c64_icache_syscall_errno());
		}
	} else {
		if (options.run.loader_timing)
			c64_diagnostic("loader_prepare_ns=%" PRIu64, c64_monotonic_ns() - started);
		for (uint64_t remaining = options.run.loader_repeat; remaining; --remaining) {
			c64_run_report *report;
			started = c64_monotonic_ns();
			st = remaining == 1 ? c64_loader_finish(&loader, &report) : c64_loader_run(loader, &report);
			if (st != C64_OK) {
				c64_diagnostic("error=run detail=%s", c64_status_string(st));
				if (st == C64_ERR_INTERNAL && c64_icache_syscall_blocked() &&
					c64_icache_syscall_errno()) {
					c64_diagnostic(
						"hint=riscv_flush_icache_blocked errno=%d action=allow_riscv_flush_icache_and_riscv_hwprobe_in_seccomp",
						c64_icache_syscall_errno());
				}
				code = 125;
				break;
			}
			c64_report_view v = c64_run_report_view(report);
			if (remaining == 1 || v.kind != C64_EXIT_PROCESS)
				code = outcome(v);
			const c64_jit_totals *stats = c64_report_totals(report);
			if (options.run.jit_stats)
				print_stats(&stats->jit);
			if (options.run.jit_stats || options.run.loader_timing)
				print_loader_run(options.run.loader_repeat - remaining + 1, c64_monotonic_ns() - started, stats);
			c64_run_report_destroy(report);
			if (v.kind != C64_EXIT_PROCESS)
				break;
		}
	}
	c64_loader_destroy(loader);
	c64_cli_options_destroy(&options);
	return code;
}
