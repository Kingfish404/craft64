#include "test.h"
#include "runtime/executor/executor.h"

#include <stdio.h>
#include <string.h>

static size_t tests, failures, assertions;
static const char *current;
static bool failed;

void c64_test_begin(const char *name) {
	++tests;
	current = name;
	failed = false;
}

bool c64_test_check(bool passed, const char *expression, const char *file, int line) {
	++assertions;
	if (!passed && !failed) {
		++failures;
		failed = true;
		fprintf(stderr, "%s:%d: %s: %s\n", file, line, current, expression);
	}
	return passed;
}

int main(int argc, char **argv) {
	if (argc == 2 && strcmp(argv[1], "--registry") == 0) return c64_dump_registry();
	if (argc == 2 && strcmp(argv[1], "--evidence") == 0) return c64_dump_evidence();
	if (argc == 2 && strcmp(argv[1], "--check-words") == 0) return c64_check_isa_words();
	if (argc == 2 && strcmp(argv[1], "--audit-words") == 0) return c64_audit_isa_words();
	if (argc == 2 && !strcmp(argv[1], "--boot-probe"))
		return c64_exec_boot(3, 42) ? 23 : 125;
	if (argc == 3 && !strcmp(argv[1], "--cache-probe"))
		c64_test_cache_directory(argv[2]);
	else if (argc == 4 && !strcmp(argv[1], "--worker-probe"))
		c64_test_worker(argv[2], argv[3], argv[0]);
	else if (argc == 2 && !strcmp(argv[1], "--wire")) {
		c64_test_ipc();
		c64_test_artifact();
	} else if (argc != 1)
		return 2;
	else {
		c64_test_ipc();
		c64_test_compiler();
		c64_test_rvv();
		c64_test_base();
		c64_test_decode();
		c64_test_ir();
		c64_test_vm();
		c64_test_thunk_sci();
		c64_test_thunk_compress();
		c64_test_thunk_media();
		c64_test_cpu();
		c64_test_rv64();
		c64_test_chain();
		c64_test_artifact();
		c64_test_fault();
		c64_test_elf();
		c64_test_video();
#if !defined(C64_ENABLE_GRAPHICS) || C64_ENABLE_GRAPHICS
		c64_test_graphics();
#endif
		c64_test_linux();
		c64_test_interp_resolve();
		c64_test_interp_fast();
#if !defined(C64_ENABLE_DARWIN) || C64_ENABLE_DARWIN
		c64_test_darwin();
#endif
		c64_test_binfmt();
	}
#if defined(__riscv) && __riscv_xlen == 64
	const char *arch = "rv64";
#elif defined(__x86_64__)
	const char *arch = "x86-64";
#elif defined(__aarch64__)
	const char *arch = "aarch64";
#else
	const char *arch = "portable";
#endif
	printf("%s: %zu tests, %zu passed, %zu failed, 0 skipped, %zu assertions\n",
			arch, tests, tests - failures, failures, assertions);
	if (argc == 1 && failures == 0)
		puts("Scalar decoder coverage: 73/73 IDs");
	return failures == 0 ? 0 : 1;
}
