##@ Cross & Workloads
.PHONY: mt-test ipc-test concurrency-test
concurrency-test: mt-test ipc-test ## Run both pthread and IPC smoke suites

mt-test ipc-test: %-test: all rootfs cross-build ## Verify pthread and IPC benchmarks on host and RV64
	@$(MAKE) --no-print-directory -C tests/$* OUT="$(abspath $(BUILD_ROOT)/bench/$*)" \
	    CC="$(CC)" AARCH64_CC="$(AARCH64_FIXTURE_CC)" smoke-binaries
	@python3 tests/concurrency/bench.py $* --build-root "$(BUILD_ROOT)" --rootfs "$(AARCH64_ROOTFS)" \
	    --craft64 "$(abspath $(CLI))" --rv64-run "$(RV64_RUN)" --rv64-prefix "$(QEMU_LD_PREFIX)" \
	    --qemu-aarch64 "$(QEMU_AARCH64)"
