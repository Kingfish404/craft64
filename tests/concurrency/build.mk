OUT ?= ../../build/bench/$(BENCH)
AARCH64_CC ?= aarch64-linux-gnu-gcc
RV64_CC ?= riscv64-linux-gnu-gcc-14
X86_64_CC ?= gcc
flags := -std=c11 -O2 -Wall -Wextra -Werror $(CFLAGS) $(BENCH_FLAGS)
inputs := $(BENCH)_bench.c ../concurrency/bench.h Makefile ../concurrency/build.mk

.PHONY: all smoke-binaries x86_64
all: smoke-binaries $(OUT)/$(BENCH)-rv64
smoke-binaries: $(OUT)/$(BENCH)-aarch64 $(OUT)/$(BENCH)-native
x86_64: $(OUT)/$(BENCH)-x86_64

$(OUT):
	mkdir -p "$@"

$(OUT)/$(BENCH)-aarch64: $(inputs) | $(OUT)
	$(AARCH64_CC) $(flags) $< -o "$@"

$(OUT)/$(BENCH)-rv64: $(inputs) | $(OUT)
	$(RV64_CC) $(flags) $< -o "$@"

$(OUT)/$(BENCH)-x86_64: $(inputs) | $(OUT)
	$(X86_64_CC) $(flags) $< -o "$@"

$(OUT)/$(BENCH)-native: $(inputs) | $(OUT)
	$(CC) $(flags) $< -o "$@"
