.DEFAULT_GOAL := build
OUT ?= $(abspath ../../build/bench/embench)
SNAPSHOT := 2026-02-13T17:41:01Z
COMMIT := 09c2ed8c3b7008c95d08b038de4a3f6dc103ed70
SHA256 := 715bd9f368564cebb2694c555d35d58028fe0293ac7635a2528863fde57f0480
UPSTREAM := embench/embench-iot
SOURCE_CACHE ?= $(or $(XDG_CACHE_HOME),$(HOME)/.cache)/craft64/bench/embench
include ../../mk/bench-source.mk

AARCH64_CC ?= aarch64-linux-gnu-gcc
RV64_CC ?= riscv64-linux-gnu-gcc
QEMU_AARCH64 ?= qemu-aarch64
# Apply the RV64 model override only to the RV64 runner.
unexport QEMU_CPU
SCONS ?= scons
EMBENCH_GSF ?= 1
EMBENCH_CFLAGS ?= -std=gnu17 -O2 -fno-tree-vectorize -fno-tree-slp-vectorize -fno-tree-loop-distribute-patterns \
                  -fno-builtin -fdata-sections -ffunction-sections
EMBENCH_LDFLAGS ?= -Wl,--gc-sections
BOARD := $(abspath linux-host)
WORKLOADS := $(shell cat workloads.txt)

.PHONY: build native test
build: ARCH := aarch64
build: PORT_CC := $(AARCH64_CC)
native: ARCH := rv64
native: PORT_CC := $(RV64_CC)
# SCons duplicates upstream inputs into its variant tree. Stage only finished
# executables into OUT. Independent invocations get separate working directories.
build native: $(STAMP) verify
	@set -eu; bd=$$(mktemp -d); trap 'rm -rf -- "$$bd"' EXIT; \
	    mkdir -p "$$bd/config" "$$bd/support/dummy-benchmark"; \
	    for n in $(WORKLOADS); do mkdir -p "$$bd/src/$$n"; done; \
	    cd "$(SOURCE)"; $(SCONS) -s -Q -f sconstruct.py --config-dir="$(BOARD)" --build-dir="$$bd" \
	        cc="$(PORT_CC)" ld="$(PORT_CC)" cflags="$(EMBENCH_CFLAGS)" ldflags="$(EMBENCH_LDFLAGS)" \
	        user_libs="" gsf="$(EMBENCH_GSF)"; \
	    for n in $(WORKLOADS); do mkdir -p "$(OUT)/$(ARCH)/src/$$n"; \
	        install -m755 "$$bd/src/$$n/$$n" "$(OUT)/$(ARCH)/src/$$n/$$n"; done

test: build
	@set -eu; count=0; for name in $(WORKLOADS); do \
	    bin="$(OUT)/aarch64/src/$$name/$$name"; arm=0; jit=0; \
	    $(QEMU_AARCH64) -L "$(AARCH64_ROOTFS)" "$$bin" || arm=$$?; \
	    $(RV64_RUN) "$(CRAFT64_BIN)" --engine jit --jit-stats --rootfs "$(AARCH64_ROOTFS)" -- \
	        "$$bin" 2>"$(OUT)/$$name.stats" || jit=$$?; \
	    cat "$(OUT)/$$name.stats"; printf '%s AArch64=%d RV64-JIT=%d\n' "$$name" "$$arm" "$$jit"; \
	    test "$$jit" -eq "$$arm" && test "$$jit" -eq 0 || exit 1; \
	    grep -Eq 'compiled_blocks=[1-9][0-9]* ' "$(OUT)/$$name.stats"; count=$$((count+1)); \
	done; test "$$count" -eq 19; echo "Embench: $$count/19 self-checks passed"
