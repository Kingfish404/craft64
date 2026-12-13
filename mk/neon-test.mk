##@ Cross & Workloads
neon-test: all cross-build ## Validate NEON / RVV kernel output across seven configurations
	@$(MAKE) --no-print-directory -C tests/neon test OUT="$(abspath $(BUILD_ROOT)/neon)" \
	    CC="$(CC)" AARCH64_CC="$(AARCH64_CC)" RV64_CC="$(RV64_CC)" STRICT="$(STRICT)" \
	    QEMU_AARCH64="$(QEMU_AARCH64)" QEMU_RISCV64="$(QEMU_RISCV64)" SYSROOT="$(QEMU_LD_PREFIX)" \
	    VECTOR_CPU="$(QEMU_VECTOR_CPU)" CLI="$(abspath $(BUILD_ROOT)/rv64/craft64)" HOST_CLI="$(abspath $(CLI))"
