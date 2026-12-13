AARCH64_CXX ?= aarch64-linux-gnu-g++
APP_DIR := $(abspath $(BUILD_ROOT)/apps)

.PHONY: app-build app-test
app-build:
	@$(MAKE) --no-print-directory -C tests/apps OUT="$(APP_DIR)" AARCH64_CC="$(AARCH64_FIXTURE_CC)" \
	    AARCH64_C23_CC="$(AARCH64_C23_CC)" AARCH64_CXX="$(AARCH64_CXX)" STRICT="$(STRICT)" build

##@ Cross & Workloads
app-test: all cross-build rootfs app-build ## Compare dynamic applications on four execution tiers
	@python3 -B tests/apps/parity.py --out "$(APP_DIR)" --rootfs "$(abspath $(AARCH64_ROOTFS))" \
	    --host "$(abspath $(CLI))" --rv64 "$(abspath $(BUILD_ROOT)/rv64/craft64)" \
	    --arm-runner "$(QEMU_AARCH64)" --rv-runner "$(QEMU_RISCV64)" --rv-prefix "$(QEMU_LD_PREFIX)" \
	    --gc "$(QEMU_CPU)" --vector "$(QEMU_VECTOR_CPU),vlen=256"
