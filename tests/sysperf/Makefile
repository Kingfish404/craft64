OUT ?= $(abspath ../../build/bench/sysperf)
AARCH64_CC ?= aarch64-linux-gnu-gcc
RV64_CC ?= riscv64-linux-gnu-gcc-14
X86_64_CC ?= gcc
FLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror -pthread
LIBS := -ldl -lm

.PHONY: all build aarch64 rv64 x86_64 native test clean
all: build
build: aarch64 $(if $(shell command -v $(firstword $(RV64_CC))),rv64,native)
aarch64: $(OUT)/sysperf-aarch64
rv64: $(OUT)/sysperf-rv64
x86_64: $(OUT)/sysperf-x86_64
native: $(OUT)/sysperf-native

clean:
	rm -rf "$(OUT)"

$(OUT):
	mkdir -p "$@"

$(OUT)/sysperf-aarch64: sysperf_bench.c Makefile | $(OUT)
	$(AARCH64_CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) $< $(LDFLAGS) $(LDLIBS) $(LIBS) -o "$@"

$(OUT)/sysperf-rv64: sysperf_bench.c Makefile | $(OUT)
	$(RV64_CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) $< $(LDFLAGS) $(LDLIBS) $(LIBS) -o "$@"

$(OUT)/sysperf-x86_64: sysperf_bench.c Makefile | $(OUT)
	$(X86_64_CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) $< $(LDFLAGS) $(LDLIBS) $(LIBS) -o "$@"

$(OUT)/sysperf-native: sysperf_bench.c Makefile | $(OUT)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) $< $(LDFLAGS) $(LDLIBS) $(LIBS) -o "$@"

test: native
	"$(OUT)/sysperf-native" --quick
