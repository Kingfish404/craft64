WEIXIN_DIR := $(abspath $(BUILD_ROOT)/weixin)
WEIXIN_URL ?= https://dldir1v6.qq.com/weixin/Universal/Linux/WeChatLinux_arm64.AppImage
.PHONY: weixin-fetch weixin-test
weixin-fetch:
	@$(MAKE) --no-print-directory -C tests/weixin OUT="$(WEIXIN_DIR)" WEIXIN_URL="$(WEIXIN_URL)" \
	    AARCH64_CC="$(AARCH64_FIXTURE_CC)" QEMU_AARCH64="$(QEMU_AARCH64)" prepare

##@ Cross & Workloads
weixin-test: all cross-build rootfs weixin-fetch ## Verify WeChat Linux ARM64 AppImage parity across four tiers
	@AARCH64_CC="$(AARCH64_FIXTURE_CC)" sh tests/integration/desktop.sh "$(CLI)"
	@python3 -B tests/weixin/parity.py --weixin "$(WEIXIN_DIR)" --rootfs "$(abspath $(AARCH64_ROOTFS))" \
	    --host "$(abspath $(CLI))" --rv64 "$(abspath $(BUILD_ROOT)/rv64/craft64)" \
	    --arm-runner "$(QEMU_AARCH64)" --rv-runner "$(QEMU_RISCV64)" --rv-prefix "$(QEMU_LD_PREFIX)" \
	    --gc "$(QEMU_CPU)" --vector "$(QEMU_VECTOR_CPU),vlen=256"
