FORMAL_CHECK := $(BUILD_DIR)/formal-check
FUZZ_DIR := $(BUILD_ROOT)/fuzz
FUZZ_CC ?= $(if $(findstring clang,$(shell $(CC) --version 2>/dev/null)),$(CC),$(shell command -v clang >/dev/null 2>&1 && echo clang || echo $(CC)))
FUZZ_SMOKE_TIME ?= 3
FUZZ_TARGETS := $(basename $(notdir $(shell find tests/fuzz -maxdepth 1 -type f -name 'fuzz_*.c' | LC_ALL=C sort)))
RV64_FUZZ_BIN := $(BUILD_ROOT)/rv64/craft64-rv64-fuzz
HOST_FUZZ_BIN := $(BUILD_DIR)/craft64-rv64-fuzz

.PHONY: formal fuzz-build fuzz-smoke rv64-fuzz-bin rv64-fuzz-smoke

$(FORMAL_CHECK): tests/formal/check_impl.c $(LIB)
	@mkdir -p $(@D)
	$(CC) $(COMMON) $< $(LIB) -o $@ $(LDLIBS)

##@ Formal & Fuzzing
formal: $(FORMAL_CHECK) ## Run dual-solver SMT (Z3 + cvc5) proofs and C impl checks
	@python3 tests/formal/prove.py
	@$(RUNNER) $(FORMAL_CHECK)

$(HOST_FUZZ_BIN): tests/fuzz/rv64_diff_fuzz.c tests/fuzz/fuzz_gen.h tests/fuzz/fuzz_gen_ext.h $(LIB)
	@mkdir -p $(@D)
	$(CC) $(COMMON) $< $(LIB) -o $@ $(LDLIBS)

rv64-fuzz-bin: cross-build ## Build native RV64 + RVV differential fuzzer
	@mkdir -p $(dir $(RV64_FUZZ_BIN))
	$(RV64_CC) -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -O2 -g $(RV64_CFLAGS) \
		-std=c23 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wsign-conversion \
		-Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations \
		-Wold-style-definition -Wredundant-decls -Wnested-externs -Wundef -Wvla \
		-Wimplicit-fallthrough -Wformat=2 -Wformat-security -Wlogical-op \
		-Wduplicated-cond -Wduplicated-branches -fno-common \
		tests/fuzz/rv64_diff_fuzz.c $(BUILD_ROOT)/rv64/libcraft64.a -o $(RV64_FUZZ_BIN) $(LDLIBS)
	@echo "Built $(RV64_FUZZ_BIN)"

rv64-fuzz-smoke: rv64-fuzz-bin ## Run native RV64 + RVV differential fuzzer smoke
	@rm -rf $(BUILD_ROOT)/rv64/fuzz-smoke
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=256 \
		$(RV64_FUZZ_BIN) -t 2 -m mixed -d $(BUILD_ROOT)/rv64/fuzz-smoke/mixed --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=256 \
		$(RV64_FUZZ_BIN) -t 2 -m cfg -d $(BUILD_ROOT)/rv64/fuzz-smoke/cfg --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=256 \
		$(RV64_FUZZ_BIN) -t 2 -m exc -d $(BUILD_ROOT)/rv64/fuzz-smoke/exc --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=256 \
		$(RV64_FUZZ_BIN) -t 2 -m irq -d $(BUILD_ROOT)/rv64/fuzz-smoke/irq --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=256 \
		$(RV64_FUZZ_BIN) -t 2 -m mt -d $(BUILD_ROOT)/rv64/fuzz-smoke/mt --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=512 \
		$(RV64_FUZZ_BIN) -t 2 -m mixed -d $(BUILD_ROOT)/rv64/fuzz-smoke/v512-mixed --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=512 \
		$(RV64_FUZZ_BIN) -t 2 -m exc -d $(BUILD_ROOT)/rv64/fuzz-smoke/v512-exc --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=1024 \
		$(RV64_FUZZ_BIN) -t 2 -m mixed -d $(BUILD_ROOT)/rv64/fuzz-smoke/v1024-mixed --seconds 3 --report-sec 3
	@$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=1024 \
		$(RV64_FUZZ_BIN) -t 2 -m cfg -d $(BUILD_ROOT)/rv64/fuzz-smoke/v1024-cfg --seconds 3 --report-sec 3

fuzz-build:
	@if ! $(FUZZ_CC) -fsanitize=fuzzer -x c /dev/null -o /dev/null >/dev/null 2>&1 && \
		! $(FUZZ_CC) --version 2>/dev/null | grep -qi clang; then \
		echo "fuzz-build requires Clang with libFuzzer (FUZZ_CC=$(FUZZ_CC))"; exit 1; fi
	@$(MAKE) --no-print-directory BUILD_DIR=$(FUZZ_DIR) CC="$(FUZZ_CC)" \
		CFLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all" \
		$(FUZZ_DIR)/libcraft64.a
	@set -e; for t in $(FUZZ_TARGETS); do \
		$(FUZZ_CC) -D_POSIX_C_SOURCE=200809L -std=c23 -Wall -Wextra -Werror -Wpedantic \
			-Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes \
			-Wmissing-prototypes -Wmissing-declarations -Wold-style-definition \
			-Wredundant-decls -Wnested-externs -Wundef -Wvla -Wimplicit-fallthrough \
			-Wformat=2 -Wformat-security -fno-common -Iinclude -Isrc -O1 -g \
			-fno-omit-frame-pointer -fsanitize=fuzzer,address,undefined \
			-fno-sanitize-recover=all tests/fuzz/$$t.c $(FUZZ_DIR)/libcraft64.a \
			$(LDLIBS) -o $(FUZZ_DIR)/$$t; \
	done
	@echo "Built libFuzzer targets in $(FUZZ_DIR)"

fuzz-smoke: fuzz-build ## Run ASan + UBSan libFuzzer smoke across all fuzz harnesses
	@set -e; for t in $(FUZZ_TARGETS); do \
		echo "Running libFuzzer smoke: $$t ($(FUZZ_SMOKE_TIME)s)"; \
		ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
			$(FUZZ_DIR)/$$t -max_total_time=$(FUZZ_SMOKE_TIME) -print_final_stats=1 \
			-artifact_prefix=$(FUZZ_DIR)/ >/dev/null 2>&1 || { \
				echo "FAIL: $$t found a crash/UB"; \
				ls -la $(FUZZ_DIR)/crash-* 2>/dev/null || true; \
				exit 1; \
			}; \
	done
	@echo "libFuzzer smoke passed ($(FUZZ_TARGETS), $(FUZZ_SMOKE_TIME)s each, 0 findings)"
