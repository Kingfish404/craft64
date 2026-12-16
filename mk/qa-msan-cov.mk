QA_CLANG ?= clang
LLVM_PROFDATA ?= llvm-profdata
LLVM_COV ?= llvm-cov
COVERAGE_HTML ?= 0

THREAD_SAFETY_DIR := $(BUILD_ROOT)/thread-safety
MSAN_DIR := $(BUILD_ROOT)/msan
COV_DIR := $(BUILD_ROOT)/cov
THREAD_SAFETY_FLAGS := -O1 -g -Wthread-safety -Wthread-safety-negative -Werror
MSAN_FLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=memory -fsanitize-memory-track-origins=2 \
	-fPIE -fsanitize=fuzzer-no-link
COV_FLAGS := -O1 -g -fprofile-instr-generate -fcoverage-mapping -fprofile-update=atomic

ifneq ($(filter $(THREAD_SAFETY_DIR) $(THREAD_SAFETY_DIR)/rv64 $(MSAN_DIR) $(COV_DIR),$(BUILD_DIR)),)
$(LIBOBJ) $(CLIOBJ) $(WORKEROBJ) $(TESTOBJ): mk/qa-msan-cov.mk
endif

##@ Clang verification
.PHONY: thread-safety msan coverage
# Check the desktop file-table and thread helpers with their local contracts.
$(addprefix $(THREAD_SAFETY_DIR)/src/os/linux/desktop/,core.o ipc.o thread.o): \
	private COMMON += -include os/linux/linux.h
$(THREAD_SAFETY_DIR)/src/os/linux/desktop/thread.o: private COMMON += -DC64_LINUX_THREAD_ANNOTATIONS

thread-safety: ## Check lock contracts in the runtime, tools and unit tests
	@$(MAKE) --no-print-directory BUILD_DIR="$(THREAD_SAFETY_DIR)" CC="$(QA_CLANG)" \
		CFLAGS="$(THREAD_SAFETY_FLAGS)" all unit
# The host object contains only stubs on non-RV64 machines.
ifneq ($(shell uname -m),riscv64)
	@$(MAKE) --no-print-directory BUILD_DIR="$(THREAD_SAFETY_DIR)/rv64" CC="$(QA_CLANG)" \
		CFLAGS="$(THREAD_SAFETY_FLAGS)" \
		ARCH_FLAGS="--target=riscv64-linux-gnu --sysroot=$(QEMU_LD_PREFIX)" \
		"$(THREAD_SAFETY_DIR)/rv64/src/runtime/jit/shared_rx.o"
endif

# The static loader stub keeps uninstrumented dlopen libraries (notably
# liblzma and libcrypto) out of the test process. Keep interceptors and
# fail-fast reporting enabled. The regular and coverage suites use dlopen.
msan: ## Run MemorySanitizer unit tests and build instrumented fuzz harnesses
	@$(MAKE) --no-print-directory BUILD_DIR="$(MSAN_DIR)" CC="$(QA_CLANG)" \
		CFLAGS="$(MSAN_FLAGS)" LDFLAGS="$(LDFLAGS) -pie" auto_init_flag= \
		UNIT="$(UNIT) src/bridge/thunk/dl_static.c" unit "$(MSAN_DIR)/craft64-rv64-fuzz" \
		$(addprefix $(MSAN_DIR)/,$(FUZZ_TARGETS))
	@echo "MSan unit tests use the static loader stub (optional dlopen tests disabled)"
	@MSAN_OPTIONS="$${MSAN_OPTIONS:+$$MSAN_OPTIONS:}halt_on_error=1" "$(MSAN_DIR)/unit-tests"

ifeq ($(BUILD_DIR),$(MSAN_DIR))
$(HOST_FUZZ_BIN): private COMMON += -pie
$(addprefix $(MSAN_DIR)/tests/fuzz/,$(addsuffix .o,$(FUZZ_TARGETS))): mk/qa-msan-cov.mk
$(addprefix $(MSAN_DIR)/,$(FUZZ_TARGETS)): $(MSAN_DIR)/%: $(MSAN_DIR)/tests/fuzz/%.o $(LIB)
	$(LINK) -fsanitize=fuzzer -o $@ $^ $(LDLIBS)
-include $(addprefix $(MSAN_DIR)/tests/fuzz/,$(addsuffix .d,$(FUZZ_TARGETS)))
endif

coverage: ## Report runtime coverage from unit tests (COVERAGE_HTML=1 for HTML)
	@$(MAKE) --no-print-directory BUILD_DIR="$(COV_DIR)" CC="$(QA_CLANG)" \
		CFLAGS="$(COV_FLAGS)" unit
	@$(RM) "$(COV_DIR)"/unit-*.profraw
	@LLVM_PROFILE_FILE="$(abspath $(COV_DIR))/unit-%p.profraw" "$(COV_DIR)/unit-tests"
	@$(LLVM_PROFDATA) merge -sparse "$(COV_DIR)"/unit-*.profraw -o "$(COV_DIR)/unit.profdata"
	@$(LLVM_COV) report "$(COV_DIR)/unit-tests" -instr-profile="$(COV_DIR)/unit.profdata" src include
ifeq ($(COVERAGE_HTML),1)
	@$(LLVM_COV) show "$(COV_DIR)/unit-tests" -instr-profile="$(COV_DIR)/unit.profdata" \
		-format=html -output-dir="$(COV_DIR)/html" src include
endif
