GAME_DIR := $(abspath $(BUILD_ROOT)/games)
.PHONY: game-build game-native game-test
game-build game-native:
	@$(MAKE) --no-print-directory -C tests/games OUT="$(GAME_DIR)" AARCH64_CC="$(AARCH64_FIXTURE_CC)" \
	    AARCH64_C23_CC="$(AARCH64_C23_CC)" RV64_CC="$(RV64_CC)" STRICT="$(STRICT)" \
	    $(if $(filter game-native,$@),native,build)

##@ Cross & Workloads
game-test: all cross-build rootfs game-build ## Compare headless DOOM and Vice on four execution tiers
	@python3 -B tests/games/parity.py --games "$(GAME_DIR)" --rootfs "$(abspath $(AARCH64_ROOTFS))" \
	    --host "$(abspath $(CLI))" --rv64 "$(abspath $(BUILD_ROOT)/rv64/craft64)" \
	    --arm-runner "$(QEMU_AARCH64)" --rv-runner "$(QEMU_RISCV64)" --rv-prefix "$(QEMU_LD_PREFIX)" \
	    --gc "$(QEMU_CPU)" --vector "$(QEMU_VECTOR_CPU),vlen=256"
