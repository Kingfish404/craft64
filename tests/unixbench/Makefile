.DEFAULT_GOAL := build
OUT ?= $(abspath ../../build/bench/unixbench)
SNAPSHOT := 2026-11-23T03:15:38Z
COMMIT := 357c27188a54d3963bc4372dc7bf5c545e89e0fd
SHA256 := cb238d9c5e866e8da3be52dfcd9717c8681b754c407907dcb51a1cd02aebff74
UPSTREAM := kdlucas/byte-unixbench
SOURCE_CACHE ?= $(or $(XDG_CACHE_HOME),$(HOME)/.cache)/craft64/bench/unixbench
include ../../mk/bench-source.mk

AARCH64_CC ?= aarch64-linux-gnu-gcc
RV64_CC ?= riscv64-linux-gnu-gcc
X86_64_CC ?= gcc
UNIXBENCH_CFLAGS ?= -O3 -ffast-math -std=gnu89
UNIXBENCH_DURATION ?= 1
PROGRAMS := dhry2reg whetstone-double syscall context1 pipe spawn execl fstime looper
TEST_PROGRAMS := dhry2reg whetstone-double syscall context1 pipe spawn execl fstime

.PHONY: all build native x86_64 shared test
all: build native shared

build: ARCH := aarch64
build: PORT_CC := $(AARCH64_CC)
native: ARCH := rv64
native: PORT_CC := $(RV64_CC)
x86_64: ARCH := x86_64
x86_64: PORT_CC := $(X86_64_CC)

shared: $(STAMP) verify
	@mkdir -p "$(OUT)/shared"
	@install -m755 "$(SOURCE)/UnixBench/pgms/multi.sh" "$(OUT)/shared/multi.sh"
	@install -m755 "$(SOURCE)/UnixBench/pgms/tst.sh" "$(OUT)/shared/tst.sh"
	@install -m644 "$(SOURCE)/UnixBench/pgms/index.base" "$(OUT)/shared/index.base"
	@install -m644 "$(SOURCE)/UnixBench/testdir/sort.src" "$(OUT)/shared/sort.src"

build native x86_64: $(STAMP) verify
	@set -eu; bd=$$(mktemp -d); trap 'rm -rf -- "$$bd"' EXIT; \
		cp -a "$(SOURCE)/UnixBench/." "$$bd/"; \
		$(MAKE) --no-print-directory -C "$$bd" CC="$(PORT_CC)" \
			UB_GCC_OPTIONS="$(UNIXBENCH_CFLAGS)" \
			$(addprefix pgms/,$(PROGRAMS)); \
		mkdir -p "$(OUT)/$(ARCH)"; \
		for p in $(PROGRAMS); do \
			install -m755 "$$bd/pgms/$$p" "$(OUT)/$(ARCH)/$$p"; \
		done

test: build shared
	@set -eu; td=$$(mktemp -d); trap 'rm -rf -- "$$td"' EXIT; \
		dur="$(UNIXBENCH_DURATION)"; \
		run_one() { \
			name="$$1"; shift; \
			UB_BINDIR="$(OUT)/aarch64" $(RV64_RUN) "$(CRAFT64_BIN)" --desktop --engine jit \
				--loader-timing --artifact-cache off --rootfs "$(AARCH64_ROOTFS)" -- \
				"$(OUT)/aarch64/$$name" "$$@" >"$$td/$$name.out" 2>"$$td/$$name.err" || \
				{ cat "$$td/$$name.out" "$$td/$$name.err" >&2; exit 1; }; \
			grep -Eq '^COUNT\|[1-9][0-9]*(\.[0-9]+)?\|' "$$td/$$name.err" || \
				grep -Eq '^COUNT\|[1-9][0-9]*(\.[0-9]+)?\|' "$$td/$$name.out" || \
				{ echo "UnixBench $$name missing COUNT" >&2; cat "$$td/$$name.out" "$$td/$$name.err" >&2; exit 1; }; \
			grep -Eq 'compile_requests=[1-9][0-9]* ' "$$td/$$name.err" || \
				{ echo "UnixBench $$name did not JIT" >&2; cat "$$td/$$name.err" >&2; exit 1; }; \
			printf 'UnixBench %-16s %s\n' "$$name" "$$(grep -hE '^COUNT\|' "$$td/$$name.err" "$$td/$$name.out" | tail -n1)"; \
		}; \
		run_one dhry2reg "$$dur"; \
		run_one whetstone-double; \
		run_one syscall "$$dur"; \
		run_one pipe "$$dur"; \
		run_one context1 "$$dur"; \
		run_one spawn "$$dur"; \
		run_one fstime -c -t "$$dur" -d "$$td" -b 1024 -m 2000; \
		if [ -z "$(RV64_RUN)" ]; then \
			run_one execl "$$dur"; \
			echo "UnixBench: 8/8 binary self-checks passed"; \
		else \
			echo "UnixBench: 7/7 QEMU binary self-checks passed"; \
		fi
