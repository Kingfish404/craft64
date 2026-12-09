.DEFAULT_GOAL := build
OUT ?= $(abspath ../../build/bench/coremark)
SNAPSHOT := 2025-05-01T16:38:50Z
COMMIT := b56889a7bd9d5624fbeff2a73ba69878e6a9c146
SHA256 := 90dfd158397b0398464ebc468727da1be1e429d8c86b3b3eb00de1af9540d66f
UPSTREAM := eembc/coremark
include ../../mk/bench-source.mk

AARCH64_CC ?= aarch64-linux-gnu-gcc
RV64_CC ?= riscv64-linux-gnu-gcc
BIN := $(OUT)/aarch64/coremark.exe
COREMARK_ITERATIONS ?= 0
.PHONY: build source-check test
source-check: $(STAMP) verify
	cd "$(SOURCE)" && md5sum -c coremark.md5

build: $(BIN)
.PHONY: native
native: $(OUT)/rv64/coremark.exe
$(BIN): PORT_CC := $(AARCH64_CC)
$(OUT)/rv64/coremark.exe: PORT_CC := $(RV64_CC)
$(BIN) $(OUT)/rv64/coremark.exe: $(STAMP) Makefile | source-check
	@mkdir -p "$(@D)"
	$(MAKE) --no-print-directory -C "$(SOURCE)" PORT_DIR=linux CC="$(PORT_CC)" \
	    OPATH="$(@D)/" ITERATIONS=0 XCFLAGS='-DMEM_LOCATION=mem_name[MEM_METHOD]' compile

test: build
	$(RV64_RUN) "$(CRAFT64_BIN)" --engine jit --jit-stats --rootfs "$(AARCH64_ROOTFS)" -- \
	    "$(BIN)" 0 0 0x66 $(COREMARK_ITERATIONS) 7 1 2000 >"$(OUT)/result.txt" 2>"$(OUT)/stats.txt" || \
	    { cat "$(OUT)/stats.txt" >&2; exit 1; }
	@cat "$(OUT)/result.txt" "$(OUT)/stats.txt"
	@awk '/^seedcrc / {s=($$NF=="0xe9f5")} /crclist / {l=($$NF=="0xe714")} \
	    /crcmatrix / {m=($$NF=="0x1fd7")} /crcstate / {t=($$NF=="0x8e3a")} \
	    /^Iterations / && $$1 == "Iterations" && $$2 == ":" {n=$$NF} /crcfinal / {f=$$NF} \
	    /^Total ticks / {valid_ticks=($$NF>=10000)} /^Correct operation validated/ {ok=1} \
	    END {exit !(s && l && m && t && ok && valid_ticks && n>0 && (n!=50000 || f=="0xa14c"))}' "$(OUT)/result.txt"
	@grep -Eq 'compiled_blocks=[1-9][0-9]* ' "$(OUT)/stats.txt"
