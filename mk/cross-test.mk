AARCH64_SYSROOT ?= /usr/aarch64-linux-gnu
AARCH64_ROOTFS ?= $(BUILD_ROOT)/cross/aarch64-rootfs
FIXTURE_DIR := $(BUILD_ROOT)/cross/aarch64-linux
# The oracle can use a separate C23 frontend for its observer.
AARCH64_FIXTURE_CC ?= $(AARCH64_LINK)
AARCH64_C23_CC ?= $(AARCH64_CC)

.PHONY: fixtures rootfs
rootfs:
	@tools/cross/rootfs.sh "$(abspath $(AARCH64_SYSROOT))" "$(abspath $(AARCH64_ROOTFS))"

##@ Cross & Workloads
fixtures: rootfs ## Build AArch64 guest ELF fixtures and staged rootfs
	@$(MAKE) --no-print-directory -C tests/fixtures/aarch64-linux AARCH64_CC="$(AARCH64_FIXTURE_CC)" \
		AARCH64_C23_CC="$(AARCH64_C23_CC)" OUT_DIR="$(abspath $(FIXTURE_DIR))" AARCH64_ROOTFS="$(abspath $(AARCH64_ROOTFS))" \
		AARCH64_SYSROOT="$(abspath $(AARCH64_SYSROOT))" binaries

cross-test: all cross-build fixtures ## Check ELF fixtures, transports, disk cache and AOT
	@sh tests/integration/fixtures.sh "$(abspath $(FIXTURE_DIR))" "$(AARCH64_ROOTFS)" "$(CLI)" \
	    "$(BUILD_ROOT)/rv64/craft64" "$(QEMU_AARCH64)" $(RV64_RUN)
	@QEMU_RISCV64="$(QEMU_RISCV64)" QEMU_LD_PREFIX="$(QEMU_LD_PREFIX)" sh tests/integration/modes.sh \
	    "$(abspath $(BUILD_ROOT)/rv64/craft64)" "$(abspath $(FIXTURE_DIR))" "$(AARCH64_ROOTFS)" \
	    "$(abspath $(BUILD_ROOT)/rv64/craft64-compiler-worker)" $(RV64_RUN)
	@QEMU_RISCV64="$(QEMU_RISCV64)" QEMU_LD_PREFIX="$(QEMU_LD_PREFIX)" sh tests/integration/modes.sh \
	    "$(abspath $(BUILD_ROOT)/rv64/craft64)" "$(abspath $(FIXTURE_DIR))" "$(AARCH64_ROOTFS)" \
	    "$(abspath $(BUILD_ROOT)/rv64/craft64-compiler-worker)" \
	    $(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=256
	@sh tests/integration/cache.sh "$(abspath $(BUILD_ROOT)/rv64/craft64)" "$(abspath $(FIXTURE_DIR)/hello)" $(RV64_RUN)
	@sh tests/integration/aot.sh "$(abspath $(BUILD_ROOT)/rv64/craft64)" "$(abspath $(WORKER))" \
	    "$(abspath $(FIXTURE_DIR)/abi)" "$(AARCH64_ROOTFS)" $(RV64_RUN)
	@tests/integration/diagnostics.sh "$(abspath $(BUILD_ROOT)/rv64/craft64)" "$(abspath $(FIXTURE_DIR)/hello)" $(RV64_RUN)
