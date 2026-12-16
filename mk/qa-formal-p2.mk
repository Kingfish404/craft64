##@ Formal & Fuzzing
.PHONY: genmc-check cbmc-check fault-inject-test qa-p2

GENMC ?= genmc
CBMC ?= cbmc
P2_TSAN_CC ?= $(FUZZ_CC)
P2_MODELS := shared_rx_epoch shm_publish code_inval_ring
P2_STRESS := $(BUILD_ROOT)/genmc
P2_BOUNDED := $(BUILD_DIR)/cbmc
P2_FAULT := $(BUILD_ROOT)/fault-inject
P2_DEBUG := -O1 -g -fno-omit-frame-pointer -UNDEBUG
P2_CBMC_FLAGS := --object-bits 12 --bounds-check --pointer-check --pointer-overflow-check --signed-overflow-check \
	--undefined-shift-check --div-by-zero-check --unwinding-assertions --slice-formula

$(P2_STRESS)/%: tests/formal/genmc/%.c tests/formal/genmc/stress.h mk/qa-formal-p2.mk
	@mkdir -p $(@D)
	$(P2_TSAN_CC) $(filter-out $(GCC_STRICT),$(COMMON)) $(P2_DEBUG) -fsanitize=thread $(THREAD_FLAGS) $< -o $@

genmc-check: $(addprefix $(P2_STRESS)/,$(P2_MODELS)) ## Stress publication under TSan and explore weak memory with GenMC when available
	@set -e; for test in $^; do \
		echo "TSan $$test"; TSAN_OPTIONS=halt_on_error=1 "$$test"; \
	done
	@set -e; if command -v "$(GENMC)" >/dev/null 2>&1; then \
		models=rc11; \
		if "$(GENMC)" --help | grep -q -- '--imm'; then models="$$models imm"; fi; \
		if "$(GENMC)" --help | grep -q -- '--rvwmo'; then models="$$models rvwmo"; fi; \
		status=0; for model in $$models; do for name in $(P2_MODELS); do \
			echo "GenMC $$model $$name"; \
			"$(GENMC)" --$$model --disable-estimation -- -D__GENMC__ tests/formal/genmc/$$name.c || status=$$?; \
		done; done; exit $$status; \
	else echo "GenMC unavailable, completed native TSan stress only"; fi

$(P2_BOUNDED)/%: tests/formal/cbmc/%.c tests/formal/cbmc/check.h $(LIB) mk/qa-formal-p2.mk
	@mkdir -p $(@D)
	$(CC) $(COMMON) -UNDEBUG $< $(LIB) -o $@ $(LDLIBS)

# CBMC's C11 parser does not accept C23 attributes. Keep the production
# headers and layout assertions, removing only nodiscard after preprocessing.
cbmc-check: $(P2_BOUNDED)/rvc_cbmc $(P2_BOUNDED)/codec_cbmc ## Check RVC and artifact bounds natively and with CBMC when available
	@set -e; for test in $^; do "$$test"; done
	@set -e; if command -v "$(CBMC)" >/dev/null 2>&1; then \
		for name in rvc_cbmc codec_cbmc; do \
			echo "CBMC $$name"; file="$(P2_BOUNDED)/$$name"; \
			"$(CBMC)" --preprocess --verbosity 0 --c11 -D__CPROVER__ -Iinclude -Isrc \
				tests/formal/cbmc/$$name.c > "$$file.pp"; \
			sed 's/\[\[nodiscard\]\]//g' "$$file.pp" > "$$file.i"; \
			if test "$$name" = codec_cbmc; then flags="--unwind 3 --unwindset c64_host_map_valid.0:33,memcmp.0:33 --unsigned-overflow-check"; \
			else flags="--unwind 6"; fi; \
			"$(CBMC)" $(P2_CBMC_FLAGS) $$flags "$$file.i"; \
		done; \
	else echo "CBMC unavailable, completed deterministic bounded checks only"; fi

$(BUILD_DIR)/fault-inject: $(BUILD_DIR)/tests/formal/fault_inject.o $(LIB)
	$(LINK) -Wl,--gc-sections,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=aligned_alloc \
		-o $@ $^ $(LDLIBS)

fault-inject-test: ## Sweep allocation failures and check rollback with ASan, LSan and UBSan
	@$(MAKE) --no-print-directory BUILD_DIR="$(P2_FAULT)" LTO=0 \
		CFLAGS="$(P2_DEBUG) -ffunction-sections -fsanitize=address,undefined -fno-sanitize-recover=all" \
		"$(P2_FAULT)/fault-inject"
	@ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$(P2_FAULT)/fault-inject"

-include $(BUILD_DIR)/tests/formal/fault_inject.d

qa-p2: genmc-check cbmc-check fault-inject-test ## Run weak-memory, bounded C and allocation failure checks
