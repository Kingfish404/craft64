#include "cli/options.h"
#include "cli/subcmd.h"
#include "core/base/checked.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

typedef struct { const char *name; const void *value; } enum_choice;
/* Each constant has the destination enum's representation, including with short enums. */
#define ITEM(member, code, text) [code] = {text, &(const typeof(((c64_run_config *)nullptr)->member)){code}}
static const enum_choice engine_choices[] = {
	ITEM(engine, C64_ENGINE_AUTO, "auto"), ITEM(engine, C64_ENGINE_INTERP, "interp"),
	ITEM(engine, C64_ENGINE_JIT, "jit")
};
static const enum_choice compiler_choices[] = {
	ITEM(compiler, C64_COMPILER_LOCAL, "local"), ITEM(compiler, C64_COMPILER_PROCESS, "process")
};
static const enum_choice executor_choices[] = {
	ITEM(executor, C64_EXECUTOR_LOCAL, "local"), ITEM(executor, C64_EXECUTOR_PROCESS, "process")
};
static const enum_choice pretranslate_choices[] = {
	ITEM(pretranslate, C64_PRETRANSLATE_OFF, "off"), ITEM(pretranslate, C64_PRETRANSLATE_ENTRY, "entry"),
	ITEM(pretranslate, C64_PRETRANSLATE_AOT, "aot")
};

typedef enum { FLAG, NEG_FLAG, BOOL_ENV, ACTION, CHOICE, STRING, NONEMPTY, ROOTFS_ENV, RUNNER_ENV, CACHE, DEFAULT_CACHE, BUDGET, U64, U32, BOUNDED_INT } value_kind;
typedef struct { uint64_t min, max; } bounds;
enum {
	CLI_SET_ENGINE = 1u << 0, CLI_SET_PRETRANSLATE = 1u << 1, CLI_SET_ROOTFS = 1u << 2,
	CLI_SET_DESKTOP = 1u << 3, CLI_SET_X86_64_RUNNER = 1u << 4, CLI_SET_I386_RUNNER = 1u << 5,
	CLI_SET_REPLACE_FEX = 1u << 6
};
typedef struct {
	value_kind kind;
	size_t offset;
	const bounds *range;
	c64_cli_action action;
	const enum_choice *choices;
	size_t count, width;
	uint32_t flag_bit;
} binding;

#define FIELD(k, member) .kind = k, .offset = offsetof(c64_cli_options, member)
#define MODE(member) {FIELD(CHOICE, run.member), .choices = member##_choices, .count = COUNT(member##_choices), \
						.width = sizeof(((c64_run_config *)nullptr)->member)}
#define NUMBER(member, lo, hi) {FIELD(_Generic(((c64_cli_options *)nullptr)->member, \
	uint64_t: U64, uint32_t: U32, int: BOUNDED_INT, c64_budget: BUDGET), member), .range = &(const bounds){lo, hi}}

typedef struct { const char *name, *parameter, *description; binding value; } option;
static const option option_table[] = {
	{"--engine", "auto|interp|jit", "Execution engine (default auto)", {FIELD(CHOICE, run.engine), .choices = engine_choices, .count = COUNT(engine_choices), .width = sizeof(((c64_run_config *)nullptr)->engine), .flag_bit = CLI_SET_ENGINE}},
	{"--rootfs", "PATH", "Guest filesystem root", {FIELD(NONEMPTY, image.rootfs), .flag_bit = CLI_SET_ROOTFS}},
	{"--desktop", nullptr, "Full Linux compatibility mode (default)", {FIELD(FLAG, run.desktop), .flag_bit = CLI_SET_DESKTOP}},
	{"--sandbox", nullptr, "Single-task deterministic sandbox mode", {FIELD(NEG_FLAG, run.desktop), .flag_bit = CLI_SET_DESKTOP}},
	{"--x86-64-runner", "PATH|off", "Native runner for x86-64 ELF programs", {FIELD(RUNNER_ENV, run.x86_64_runner), .flag_bit = CLI_SET_X86_64_RUNNER}},
	{"--i386-runner", "PATH|off", "Native runner for 32-bit x86 ELF programs", {FIELD(RUNNER_ENV, run.i386_runner), .flag_bit = CLI_SET_I386_RUNNER}},
	{"--replace-fex", nullptr, "Redirect FEX launches to --x86-64-runner", {FIELD(FLAG, run.replace_fex), .flag_bit = CLI_SET_REPLACE_FEX}},
	{"--argv0", "NAME", "Override guest argv[0]", {FIELD(NONEMPTY, argv0)}},
	{"--max-instructions", "N", "Instruction budget (zero stops at entry)", NUMBER(run.budget, 0, UINT64_MAX)},
	{"--jit-pretranslate", "off|entry|aot", "Native pretranslation mode (default entry)", {FIELD(CHOICE, run.pretranslate), .choices = pretranslate_choices, .count = COUNT(pretranslate_choices), .width = sizeof(((c64_run_config *)nullptr)->pretranslate), .flag_bit = CLI_SET_PRETRANSLATE}},
	{"--jit-stats", nullptr, "Collect exact JIT counters", {FIELD(FLAG, run.jit_stats)}},
	{"--compiler", "local|process", "Compiler transport (default local)", MODE(compiler)},
	{"--compiler-workers", "N", "Worker count from 1 to 64", NUMBER(run.compiler_workers, 1, 64)},
	{"--compiler-worker", "PATH", "Process compiler executable", {FIELD(NONEMPTY, run.compiler_worker)}},
	{"--executor", "local|process", "Executor transport (default local)", MODE(executor)},
	{"--artifact-cache", "PATH|off", "Artifact directory or off", {FIELD(CACHE, run)}},
	{"--loader-repeat", "N", "Fresh runs using one prepared image (default 1)", NUMBER(run.loader_repeat, 1, UINT64_MAX)},
	{"--loader-timing", nullptr, "Report preparation and run timings", {FIELD(FLAG, run.loader_timing)}},
	{"--help", nullptr, "Show usage", {FIELD(ACTION, action), .action = C64_CLI_HELP}},
	{"--version", nullptr, "Show version", {FIELD(ACTION, action), .action = C64_CLI_VERSION}},
	{"--craft64-internal-image-fd", "FD", nullptr, NUMBER(image_fd, 3, INT_MAX)},
	{"--craft64-internal-launcher", "PATH", nullptr, {FIELD(NONEMPTY, run.launcher_path)}},
	{"--craft64-internal-executor-control-fd", "FD", nullptr, NUMBER(executor_fd, 0, INT_MAX)},
	{"--craft64-internal-executor-generation", "N", nullptr, NUMBER(executor_generation, 1, UINT64_MAX)}
};

typedef struct { const char *name, *description; binding value; const char *error; } env_option;
static const env_option env_table[] = {
	{"CRAFT64_ROOTFS", "Default guest rootfs, off, or empty to disable auto-discovery", .value = {FIELD(ROOTFS_ENV, image), .flag_bit = CLI_SET_ROOTFS}},
	{"CRAFT64_ENGINE", "Default execution engine (auto|interp|jit)", .value = {FIELD(CHOICE, run.engine), .choices = engine_choices, .count = COUNT(engine_choices), .width = sizeof(((c64_run_config *)nullptr)->engine), .flag_bit = CLI_SET_ENGINE}, .error = "invalid execution engine"},
	{"CRAFT64_JIT_PRETRANSLATE", "Default pretranslation mode (off|entry|aot)", .value = {FIELD(CHOICE, run.pretranslate), .choices = pretranslate_choices, .count = COUNT(pretranslate_choices), .width = sizeof(((c64_run_config *)nullptr)->pretranslate), .flag_bit = CLI_SET_PRETRANSLATE}, .error = "invalid pretranslation mode"},
	{"CRAFT64_ARTIFACT_CACHE", "Cache directory, off, or empty to disable", .value = {FIELD(CACHE, run)}},
	{"CRAFT64_ARTIFACT_CACHE_BYTES", "Storage budget (default 268435456)", .value = NUMBER(run.cache_bytes, 0, UINT64_MAX)},
	{"XDG_RUNTIME_DIR", "Parent of the default private cache", .value = {.kind = DEFAULT_CACHE}},
	{"CRAFT64_JIT_REGION_DIAGNOSTICS", "Enable region compilation diagnostics", .value = {FIELD(FLAG, run.region_diagnostics)}},
	{"CRAFT64_JIT_HOT_MESH_DIAGNOSTICS", "Enable hot-mesh diagnostics", .value = {FIELD(FLAG, run.hot_mesh_diagnostics)}},
	{"CRAFT64_JIT_PERF_MAP", "Enable perf address maps", .value = {FIELD(FLAG, run.perf_map)}},
	{"CRAFT64_JIT_PERF_DUMP", "Include code dumps with perf maps", .value = {FIELD(FLAG, run.perf_dump)}},
	{"CRAFT64_SYSCALL_TRACE", "Trace guest system calls", .value = {FIELD(FLAG, run.syscall_trace)}},
	{"CRAFT64_DESKTOP", "Full Linux compatibility mode (1|0, default 1)", .value = {FIELD(BOOL_ENV, run.desktop), .flag_bit = CLI_SET_DESKTOP}},
	{"CRAFT64_X86_64_RUNNER", "Native runner for x86-64 ELF programs (PATH, command, or off)", .value = {FIELD(RUNNER_ENV, run.x86_64_runner), .flag_bit = CLI_SET_X86_64_RUNNER}},
	{"CRAFT64_I386_RUNNER", "Native runner for 32-bit x86 ELF programs (PATH, command, or off)", .value = {FIELD(RUNNER_ENV, run.i386_runner), .flag_bit = CLI_SET_I386_RUNNER}},
	{"CRAFT64_REPLACE_FEX", "Redirect FEX/FEXInterpreter launches to x86-64 runner (1|0)", .value = {FIELD(BOOL_ENV, run.replace_fex), .flag_bit = CLI_SET_REPLACE_FEX}},
	{"CRAFT64_COMPILER_FD", "Internal worker channel", NUMBER(compiler_fd, 0, INT_MAX), "invalid compiler descriptor"},
	{"CRAFT64_TEST_WORKER", "Test worker executable override", .value = {FIELD(STRING, test_worker)}}
};

const char *c64_cli_engine_name(c64_engine_mode mode) {
	return (unsigned)mode < COUNT(engine_choices) ? engine_choices[mode].name : "unknown";
}

void c64_cli_usage(FILE *stream) {
	fputs("Usage: craft64 [OPTIONS] [--] PROGRAM [ARG ...]\n", stream);
	fputs("       craft64 <subcmd> [ARG ...]\n\n", stream);
	for (size_t i = 0; i < COUNT(option_table); ++i) {
		const option *opt = &option_table[i];
		if (opt->description)
			fprintf(stream, "  %-20s %-16s %s\n", opt->name, opt->parameter ? opt->parameter : "", opt->description);
	}
	fputs("  --                                    End launcher options\n", stream);
	c64_cli_subcmd_usage(stream);
	fputs("\nEnvironment\n", stream);
	for (size_t i = 0; i < COUNT(env_table); ++i)
		fprintf(stream, "  %-33s %s\n", env_table[i].name, env_table[i].description);
}

static bool apply_value(c64_cli_options *out, const binding *b, const char *text) {
	void *field = (char *)out + b->offset;
	uint64_t n = 0;
	if (b->range && !c64_decimal(text, b->range->min, b->range->max, &n)) return false;
	switch (b->kind) {
	case FLAG: *(bool *)field = true; break;
	case NEG_FLAG: *(bool *)field = false; break;
	case BOOL_ENV: {
		bool off = strcmp(text, "0") == 0 || strcmp(text, "off") == 0 || strcmp(text, "false") == 0;
		*(bool *)field = !off;
		break;
	}
	case ACTION: *(c64_cli_action *)field = b->action; break;
	case U64: *(uint64_t *)field = n; break;
	case U32: *(uint32_t *)field = (uint32_t)n; break;
	case BOUNDED_INT: *(int *)field = (int)n; break;
	case BUDGET: *(c64_budget *)field = (c64_budget){.present = true, .instructions = n}; break;
	case CHOICE:
		for (size_t i = 0; i < b->count; ++i) {
			const enum_choice *choice = &b->choices[i];
			if (choice->name && strcmp(text, choice->name) == 0) {
				memcpy(field, choice->value, b->width);
				return true;
			}
		}
		return false;
	case NONEMPTY:
		if (!*text) return false;
		[[fallthrough]];
	case STRING: *(const char **)field = text; break;
	case ROOTFS_ENV: {
		bool off = !*text || strcmp(text, "off") == 0;
		out->rootfs_disabled = off;
		out->image.rootfs = off ? nullptr : text;
		break;
	}
	case RUNNER_ENV: {
		bool off = !*text || strcmp(text, "off") == 0;
		*(const char **)field = off ? nullptr : text;
		break;
	}
	case CACHE: {
		c64_run_config *run = field;
		bool off = !*text || strcmp(text, "off") == 0;
		run->cache_mode = off ? C64_CACHE_OFF : C64_CACHE_DIRECTORY;
		run->cache_directory = off ? nullptr : text;
		break;
	}
	case DEFAULT_CACHE: c64_cli_default_cache(out, text); break;
	}
	return true;
}

static const char *environment(char *const envp[], const char *name) {
	if (!envp) return nullptr;
	size_t length = strlen(name);
	for (; *envp; ++envp)
		if (strncmp(*envp, name, length) == 0 && (*envp)[length] == '=') return *envp + length + 1;
	return nullptr;
}

static const env_option *apply_environment(c64_cli_options *out, char *const envp[], uint32_t cli_set) {
	const env_option *invalid = nullptr;
	for (size_t i = 0; i < COUNT(env_table); ++i) {
		const env_option *opt = &env_table[i];
		value_kind kind = opt->value.kind;
		if (opt->value.flag_bit && (cli_set & opt->value.flag_bit)) continue;
		if ((kind == CACHE || kind == DEFAULT_CACHE) && out->run.cache_mode != C64_CACHE_DEFAULT) continue;
		const char *text = environment(envp, opt->name);
		if ((text || kind == DEFAULT_CACHE) && !apply_value(out, &opt->value, text) && opt->error)
			invalid = opt;
	}
	out->run.perf_dump = out->run.perf_map && out->run.perf_dump;
	return invalid;
}

static int fail(c64_cli_options *out, int code, const char *name, const char *message) {
	out->error_option = name;
	out->error = message;
	return code;
}

static bool set_guest_environment(c64_cli_options *out, char *const envp[]) {
	out->image.envp = envp;
	if (out->compiler_fd < 0 && out->test_worker == nullptr) return true;
	size_t count = 0, bytes;
	while (envp[count] != nullptr) ++count;
	if (!c64_mul_size(count + 1, sizeof(char *), &bytes)) return false;
	char **guest = malloc(bytes);
	if (guest == nullptr) return false;
	size_t kept = 0;
	for (size_t i = 0; i < count; ++i) {
		if (strncmp(envp[i], "CRAFT64_COMPILER_FD=", sizeof("CRAFT64_COMPILER_FD=") - 1) != 0 &&
			strncmp(envp[i], "CRAFT64_TEST_WORKER=", sizeof("CRAFT64_TEST_WORKER=") - 1) != 0)
			guest[kept++] = envp[i];
	}
	guest[kept] = nullptr;
	out->guest_environment = guest;
	out->image.envp = guest;
	return true;
}

static bool set_guest_argv0(c64_cli_options *out, char *const argv[], int start, int argc) {
	size_t count = (size_t)(argc - start), bytes;
	if (!c64_mul_size(count + 1, sizeof(char *), &bytes)) return false;
	char **guest = malloc(bytes);
	if (guest == nullptr) return false;
	guest[0] = (char *)out->argv0;
	for (size_t j = 1; j < count; ++j)
		guest[j] = argv[start + (int)j];
	guest[count] = nullptr;
	out->guest_argv = guest;
	out->image.program = argv[start];
	out->image.argc = count;
	out->image.argv = guest;
	return true;
}

void c64_cli_options_destroy(c64_cli_options *options) {
	if (options == nullptr) return;
	for (size_t i = 0; i < options->profile_owned_count; ++i)
		free(options->profile_owned[i]);
	free(options->profile_owned);
	options->profile_owned = nullptr;
	options->profile_owned_count = 0;
	free(options->guest_argv);
	options->guest_argv = nullptr;
	free(options->guest_environment);
	options->guest_environment = nullptr;
	options->image.argv = nullptr;
	options->image.envp = nullptr;
}

int c64_cli_parse_binfmt(int argc, char *const argv[], char *const envp[], uint32_t available,
						const c64_binfmt_context *binfmt, c64_cli_options *out) {
	if (out == nullptr) return 2;
	*out = (c64_cli_options){
		.run = c64_run_config_default(), .executor_fd = -1, .compiler_fd = -1, .image_fd = -1
	};
#ifdef __linux__
	out->run.desktop = true;
#endif
	if (argc < 1 || argv == nullptr) return fail(out, 2, "argv", "missing launcher name");
	bool kernel_binfmt = binfmt != nullptr && (binfmt->preserve_argv0 || binfmt->has_execfd);
	uint32_t cli_set = 0;
	int i = 1;
	if (!kernel_binfmt) {
		while (i < argc && argv[i][0] == '-') {
			const char *name = argv[i++];
			if (strcmp(name, "--") == 0) break;
			const option *opt = nullptr;
			for (size_t j = 0; j < COUNT(option_table); ++j) {
				if (strcmp(option_table[j].name, name) == 0) { opt = &option_table[j]; break; }
			}
			if (opt == nullptr) return fail(out, 2, "argv", "unknown launcher option");
			const char *value = nullptr;
			if (opt->parameter != nullptr) {
				if (i == argc) return fail(out, 2, name, "missing option value");
				value = argv[i++];
			}
			if (!apply_value(out, &opt->value, value)) return fail(out, 2, name, "invalid option value");
			cli_set |= opt->value.flag_bit;
			if (out->action != C64_CLI_RUN) return 0;
		}
	} else {
		out->binfmt_active = true;
	}
	if (i == argc || argv[i] == nullptr || *argv[i] == '\0')
		return fail(out, 2, "argv", "missing guest program");
	if ((out->executor_fd >= 0) != (out->executor_generation != 0))
		return fail(out, 2, "--executor", "incomplete executor control pair");
	if (out->executor_fd >= 0 && out->run.executor == C64_EXECUTOR_PROCESS)
		return fail(out, 125, "--executor", "recursive process executor");
	const env_option *invalid = apply_environment(out, envp, cli_set);
	if (invalid) return fail(out, 2, invalid->name, invalid->error);
	bool explicit_desktop = (cli_set & CLI_SET_DESKTOP) != 0 || environment(envp, "CRAFT64_DESKTOP") != nullptr;
	if (!explicit_desktop && out->run.executor == C64_EXECUTOR_PROCESS)
		out->run.desktop = false;
	if (out->run.compiler_workers == 0)
		out->run.compiler_workers = c64_worker_count(out->run.pretranslate, available);
	if (c64_run_config_validate(&out->run) != C64_OK)
		return fail(out, 2, "--compiler-worker", "worker path requires a process compiler");
	if (out->run.compiler == C64_COMPILER_PROCESS && out->run.compiler_worker == nullptr &&
		!c64_cli_default_worker(out, argv[0]))
		return fail(out, 125, "--compiler-worker", "cannot resolve sibling worker");
	if (kernel_binfmt) {
		out->image.program = argv[1];
		if (binfmt->has_execfd) {
			if (binfmt->execfd < 0)
				return fail(out, 125, "binfmt", "invalid executable descriptor");
			out->image.use_program_fd = true;
			out->image.program_fd = binfmt->execfd;
		}
		int guest_start = (binfmt->preserve_argv0 && argc >= 3) ? 2 : 1;
		out->image.argc = (size_t)(argc - guest_start);
		out->image.argv = argv + guest_start;
	} else if (out->argv0 != nullptr) {
		if (!set_guest_argv0(out, argv, i, argc))
			return fail(out, 125, "--argv0", "cannot allocate guest arguments");
	} else {
		out->image.argc = (size_t)(argc - i);
		out->image.argv = argv + i;
	}
	if (out->image_fd >= 0) {
		if (!out->run.desktop || kernel_binfmt)
			return fail(out, 2, "--craft64-internal-image-fd", "requires a desktop launch");
		out->image.use_program_fd = true;
		out->image.program_fd = out->image_fd;
	}
	if (!set_guest_environment(out, envp)) {
		c64_cli_options_destroy(out);
		return fail(out, 125, "environment", "cannot allocate guest environment");
	}
	return 0;
}

int c64_cli_parse(int argc, char *const argv[], char *const envp[], uint32_t available,
					c64_cli_options *out) {
	return c64_cli_parse_binfmt(argc, argv, envp, available, nullptr, out);
}
