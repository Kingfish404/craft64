# Each toolchain has a separate object tree. Explicit CC/RV64_CC always win.
.DELETE_ON_ERROR:
BUILD_ROOT ?= build
BUILD_DIR ?= $(if $(PGO),$(BUILD_ROOT)/pgo/$(notdir $(firstword $(CC)))/$(PGO),$(BUILD_ROOT)/host)
CROSS_COMPILE ?= riscv64-linux-gnu-
c23_probe_source = static thread_local int c23_tls; struct c23_probe { alignas(16) int value; }; static_assert(alignof(struct c23_probe) == 16); [[nodiscard]] static bool c23_probe(void) { int one = 1; typeof(one) copy = one; void *pointer = nullptr; return pointer == nullptr && copy == 1 && c23_tls == 0; } int main(void) { return c23_probe() ? 0 : 1; }
c23_probe = $(shell printf '%s\n' '$(c23_probe_source)' | $(1) $(2) -Wall -Wextra -Werror -Wpedantic -x c -c -o /dev/null - >/dev/null 2>&1 && echo yes)
auto_init_flag := -ftrivial-auto-var-init=pattern
probe_auto_init = $(if $(call c23_probe,$(1),$(2) $(auto_init_flag)),$(auto_init_flag))
c23_compiler = $(shell for standard in c23 c2x; do \
	for tool in $(1); do \
		if command -v $$tool >/dev/null 2>&1 && \
			printf '%s\n' '$(c23_probe_source)' | $$tool -std=$$standard -Wall -Wextra -Werror -Wpedantic -x c -c -o /dev/null - >/dev/null 2>&1; then \
			echo $$tool; exit; \
		fi; \
	done; \
	done; echo $(firstword $(1)))
ifneq ($(filter default undefined,$(origin CC)),)
CC := $(call c23_compiler,cc clang gcc gcc-16 gcc-15 gcc-14)
# Exercise a second C23 frontend in the sanitizer gate when one is installed.
SANITIZE_CC ?= $(call c23_compiler,gcc gcc-16 gcc-15 gcc-14 $(CC))
endif
SANITIZE_CC ?= $(CC)
# Prefer the unversioned driver when it accepts C23.
ifeq ($(origin RV64_CC),undefined)
RV64_CC := $(call c23_compiler,$(CROSS_COMPILE)gcc $(CROSS_COMPILE)gcc-16 $(CROSS_COMPILE)gcc-15 $(CROSS_COMPILE)gcc-14)
endif
RV64_AR ?= $(CROSS_COMPILE)ar
RV64_NM ?= $(CROSS_COMPILE)nm
RV64_LTO_AR := $(shell command -v $(CROSS_COMPILE)gcc-ar >/dev/null 2>&1 && echo $(CROSS_COMPILE)gcc-ar || echo $(RV64_AR))
RV64_CFLAGS ?= -march=rv64gc -mabi=lp64d
AARCH64_CROSS_COMPILE ?= aarch64-linux-gnu-
ifeq ($(origin AARCH64_HOST_CC),undefined)
ifeq ($(shell uname -m),aarch64)
AARCH64_HOST_CC := $(CC)
else
AARCH64_HOST_CC := $(call c23_compiler,$(AARCH64_CROSS_COMPILE)gcc $(AARCH64_CROSS_COMPILE)gcc-16 $(AARCH64_CROSS_COMPILE)gcc-15 $(AARCH64_CROSS_COMPILE)gcc-14)
endif
endif
AARCH64_HOST_AR ?= $(if $(filter aarch64,$(shell uname -m)),$(AR),$(AARCH64_CROSS_COMPILE)ar)
AARCH64_HOST_NM ?= $(if $(filter aarch64,$(shell uname -m)),nm,$(AARCH64_CROSS_COMPILE)nm)
aarch64_host_is_clang := $(findstring clang,$(shell $(AARCH64_HOST_CC) --version 2>/dev/null))
AARCH64_HOST_LTO_AR := $(if $(aarch64_host_is_clang),$(shell $(AARCH64_HOST_CC) -print-prog-name=llvm-ar),$(shell command -v $(if $(filter aarch64,$(shell uname -m)),gcc-ar,$(AARCH64_CROSS_COMPILE)gcc-ar) >/dev/null 2>&1 && echo $(if $(filter aarch64,$(shell uname -m)),gcc-ar,$(AARCH64_CROSS_COMPILE)gcc-ar) || echo $(AARCH64_HOST_AR)))
AARCH64_HOST_CFLAGS ?= -march=armv8-a
AARCH64_RUN = $(QEMU_AARCH64) -L $(AARCH64_SYSROOT)
X86_64_CROSS_COMPILE ?= x86_64-linux-gnu-
ifeq ($(origin X86_64_CC),undefined)
ifeq ($(shell uname -m),x86_64)
X86_64_CC := $(CC)
else
X86_64_CC := $(call c23_compiler,$(X86_64_CROSS_COMPILE)gcc $(X86_64_CROSS_COMPILE)gcc-16 $(X86_64_CROSS_COMPILE)gcc-15 $(X86_64_CROSS_COMPILE)gcc-14)
endif
endif
X86_64_AR ?= $(if $(filter x86_64,$(shell uname -m)),$(AR),$(X86_64_CROSS_COMPILE)ar)
X86_64_NM ?= $(if $(filter x86_64,$(shell uname -m)),nm,$(X86_64_CROSS_COMPILE)nm)
x86_64_is_clang := $(findstring clang,$(shell $(X86_64_CC) --version 2>/dev/null))
X86_64_LTO_AR := $(if $(x86_64_is_clang),$(shell $(X86_64_CC) -print-prog-name=llvm-ar),$(shell command -v $(if $(filter x86_64,$(shell uname -m)),gcc-ar,$(X86_64_CROSS_COMPILE)gcc-ar) >/dev/null 2>&1 && echo $(if $(filter x86_64,$(shell uname -m)),gcc-ar,$(X86_64_CROSS_COMPILE)gcc-ar) || echo $(X86_64_AR)))
X86_64_CFLAGS ?= -march=x86-64
QEMU_RISCV64 ?= qemu-riscv64
QEMU_CPU ?= sifive-u54
QEMU_RVA22_CPU ?= rv64,zba=true,zbb=true,zbs=true
QEMU_RVA22_VECTOR_CPU ?= $(QEMU_RVA22_CPU),v=true,vext_spec=v1.0
QEMU_SCALAR_CPU ?= rv64,zba=true,zbb=true,zbs=true,zicond=true
QEMU_VECTOR_CPU ?= $(QEMU_SCALAR_CPU),v=true,vext_spec=v1.0
QEMU_LD_PREFIX ?= /usr/riscv64-linux-gnu
RV64_RUN = $(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) $(if $(QEMU_CPU),-cpu $(QEMU_CPU))

C23_STD := $(if $(call c23_probe,$(CC),-std=c23),-std=c23,$(if $(call c23_probe,$(CC),-std=c2x),-std=c2x,))
ifneq ($(strip $(if $(MAKECMDGOALS),$(filter-out help clean uninstall install-binfmt uninstall-binfmt,$(MAKECMDGOALS)),all)),)
ifeq ($(strip $(C23_STD)),)
$(error CC='$(CC)' cannot compile the C23 features required by CRaft64 with -std=c23 or -std=c2x)
endif
endif
cc_is_clang := $(findstring clang,$(shell $(CC) --version 2>/dev/null))
GCC_STRICT := $(if $(cc_is_clang),,-Wlogical-op -Wduplicated-cond -Wduplicated-branches)
STRICT := $(C23_STD) -Wall -Wextra -Werror -Wpedantic -Wconversion -Wsign-conversion \
	-Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations \
	-Wold-style-definition -Wredundant-decls -Wnested-externs -Wundef -Wvla \
	-Wimplicit-fallthrough -Wformat=2 -Wformat-security $(GCC_STRICT) -fno-common
CFLAGS ?= -O2 -g
LTO ?= 0
RELEASE_LTO := $(if $(filter command line environment,$(origin LTO)),$(LTO),1)
# Omit 'v' from host C codegen so auto-vectorization cannot emit unaligned
# vle{16,32,64}.v instructions that trap SIGBUS on strict-alignment RVV cores.
# Generated JIT code probes Zba/Zbb/Zbs/Zicond and RVV 1.0 dynamically at runtime.
RVA22_CFLAGS ?= -march=rv64gc_zba_zbb_zbs -mabi=lp64d
RVA23_CFLAGS ?= -march=rv64gc_zba_zbb_zbs_zicond -mabi=lp64d
ifeq ($(shell uname -m),riscv64)
ARCH_FLAGS ?= $(shell tools/rv64/detect-isa.sh --cflags)
endif
ifneq ($(PGO),)
ifneq ($(PGO),gen)
ifneq ($(PGO),use)
$(error PGO must be gen or use)
endif
endif
PGO_DIR ?= $(abspath $(BUILD_ROOT)/pgo/$(notdir $(firstword $(CC)))/profiles)
override LTO := 1
pgo_clang := $(findstring clang,$(shell $(CC) --version))
pgo_path := $(abspath $(PGO_DIR))
ifeq ($(PGO),gen)
pgo_flags := -fprofile-generate=$(pgo_path) -fprofile-update=atomic
else ifneq ($(pgo_clang),)
pgo_flags := -fprofile-use=$(pgo_path)/craft64.profdata
pgo_inputs := $(pgo_path)/craft64.profdata
else
pgo_flags := -fprofile-use=$(pgo_path) -fprofile-correction
pgo_inputs := $(wildcard $(pgo_path)/*.gcda)
endif
ifeq ($(pgo_clang),)
# GCC otherwise embeds the object's full path when BUILD_DIR is absolute.
# Use a stable, unique translation-unit name in both object trees.
pgo_flags += -fprofile-prefix-path=$(CURDIR)
pgo_object = -dumpdir c64- -dumpbase $(subst /,+,$*)
endif
pgo_flags += -O3
endif
lto_clang := $(findstring clang,$(shell $(CC) --version))
LTO_FLAG := $(if $(filter 1,$(LTO)),$(if $(lto_clang),-flto,-flto=auto))
ifeq ($(LTO),1)
ifneq ($(filter default undefined,$(origin AR)),)
# Index bitcode with the selected compiler's archiver plugin.
lto_archiver := $(if $(findstring clang,$(shell $(CC) --version)),llvm-ar,gcc-ar)
AR := $(shell $(CC) -print-prog-name=$(lto_archiver))
endif
endif
ENABLE_GRAPHICS ?= 1
ENABLE_DARWIN ?= 1
COMMON := -D_POSIX_C_SOURCE=200809L -DC64_ENABLE_GRAPHICS=$(ENABLE_GRAPHICS) -DC64_ENABLE_DARWIN=$(ENABLE_DARWIN) $(CPPFLAGS) -Iinclude -Isrc $(CFLAGS) $(CRAFT64_CFLAGS) $(ARCH_FLAGS) $(LTO_FLAG) $(pgo_flags) $(STRICT)
ifeq ($(filter -O3 -DNDEBUG,$(COMMON)),)
COMMON += $(call probe_auto_init,$(CC),$(C23_STD) $(ARCH_FLAGS))
endif
LINK = $(CC) $(CFLAGS) $(ARCH_FLAGS) $(LTO_FLAG) $(pgo_flags) $(if $(PGO),-Werror) $(LDFLAGS)

include mk/modules.mk
UNIT_EXCLUDE := $(if $(filter 0,$(ENABLE_GRAPHICS)),tests/unit/graphics.c) \
	$(if $(filter 0,$(ENABLE_DARWIN)),tests/unit/darwin.c)
UNIT := $(filter-out $(UNIT_EXCLUDE),$(shell find tests/unit -type f -name '*.c' | LC_ALL=C sort)) \
	tests/oracle/manifest.c tests/oracle/observe.c
objects = $(addprefix $(BUILD_DIR)/,$(1:.c=.o))
LIBOBJ := $(call objects,$(LIBSRC))
CLIOBJ := $(call objects,$(CLI_OPTIONS) src/cli/main.c)
CLI_SUBCMD_OBJ := $(call objects,src/cli/subcmd.c src/cli/binfmt_cmd.c src/cli/shell_cmd.c src/cli/profile_ini.c)
CLI_STATIC_SUBCMD_OBJ := $(call objects,src/cli/subcmd_static.c src/cli/profile_ini_static.c)
WORKEROBJ := $(call objects,$(WORKER_SRC))
TESTOBJ := $(call objects,$(UNIT) $(CLI_OPTIONS) src/cli/subcmd.c src/cli/binfmt_cmd.c src/cli/shell_cmd.c src/cli/profile_ini.c)
LIB := $(BUILD_DIR)/libcraft64.a
CLI := $(BUILD_DIR)/craft64
TEST := $(BUILD_DIR)/unit-tests
WORKER := $(BUILD_DIR)/craft64-compiler-worker
REVISION_H := $(BUILD_DIR)/src/cli/revision.h
THREAD_FLAGS ?= -pthread
LDLIBS += -lm -ldl $(THREAD_FLAGS)

$(BUILD_DIR)/src/isa/aarch64/exec/fp.o: COMMON += -fno-fast-math -frounding-math -ffp-contract=off

.PHONY: all check unit run-tests sanitize release tsan cross-build aarch64-build rv64-test aarch64-test clean doc-check rv64-install rv64-pgo install install-files uninstall install-binfmt uninstall-binfmt arch-check-host arch-check-rv64 arch-check-aarch64

##@ Build
all: $(LIB) $(CLI) $(WORKER) ## Build the library, launcher and compiler worker
	@echo "Built $(LIB), $(CLI) and $(WORKER)"

$(BUILD_DIR)/%.o: %.c Makefile $(pgo_inputs)
	@mkdir -p $(@D)
	$(CC) $(COMMON) $(pgo_object) -MMD -MP -MT '$(abspath $@) $(patsubst $(CURDIR)/%,%,$(abspath $@))' -MF $(@:.o=.d) -c $< -o $@

# HEAD and worktree changes need not touch a source file. Only rebuild the
# launcher when the revision string itself changes.
.PHONY: FORCE_REVISION
$(REVISION_H): FORCE_REVISION
	@mkdir -p "$(@D)"
	@set -eu; rev=$$(sh tools/lib/build-revision.sh); \
		tmp=$$(mktemp "$@.XXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
		printf '#define C64_BUILD_SUFFIX "%s"\n' "$${rev:+ $$rev}" > "$$tmp"; \
		cmp -s "$$tmp" "$@" || mv -f "$$tmp" "$@"

$(BUILD_DIR)/src/cli/main.o: $(REVISION_H)
$(BUILD_DIR)/src/cli/main.o: COMMON += -include $(REVISION_H)

$(LIB): $(LIBOBJ)
	@$(RM) $@.tmp
	$(AR) rcs $@.tmp $^
	@mv $@.tmp $@

$(CLI): $(CLIOBJ) $(CLI_SUBCMD_OBJ) $(LIB)
	$(LINK) -o $@ $^ $(LDLIBS)

$(WORKER): $(WORKEROBJ)
	$(LINK) -o $@ $^ $(THREAD_FLAGS)

$(TEST): $(TESTOBJ) $(LIB)
	$(LINK) -o $@ $^ $(LDLIBS)

unit: $(TEST)

run-tests: $(TEST) $(CLI) $(WORKER)
	@$(RUNNER) $(TEST)
	@sh tests/cli.sh $(CLI) $(RUNNER)
	@sh tests/integration/binfmt.sh $(CLI) $(RUNNER)
	@bash tests/integration/app_shell.sh $(CLI)
	@sh tests/integration/worker.sh $(abspath $(TEST)) $(abspath $(WORKER)) $(RUNNER)
	@sh tests/integration/cache.sh --unit $(abspath $(TEST)) $(RUNNER)

release: ## Build optimized release artifacts (-O3 -DNDEBUG, LTO=1)
	@$(MAKE) --no-print-directory BUILD_DIR=$(BUILD_ROOT)/release$(if $(filter 1,$(RELEASE_LTO)),-lto)$(if $(PGO),-$(PGO)) \
		CFLAGS="-O3 -DNDEBUG" LTO="$(RELEASE_LTO)" all

cross-build: ## Cross-compile RV64GC library, CLI, worker and unit tests
	@$(MAKE) --no-print-directory BUILD_DIR=$(BUILD_ROOT)/rv64 CC="$(RV64_CC)" AR="$(RV64_AR)" \
		ARCH_FLAGS="$(RV64_CFLAGS)" all unit

aarch64-build: ## Cross-compile AArch64 host library, CLI, worker and unit tests
	@$(MAKE) --no-print-directory BUILD_DIR=$(BUILD_ROOT)/aarch64 CC="$(AARCH64_HOST_CC)" AR="$(AARCH64_HOST_AR)" \
		ARCH_FLAGS="$(AARCH64_HOST_CFLAGS)" all unit

##@ Test & Verification
arch-check-host: all ## Check host architecture layers, SCCs and worker symbol closure
	@python3 -B tools/check/layers.py --build-dir "$(BUILD_DIR)" --label host --check-physical-zero
	@python3 -B tools/check/symbols.py --build-dir "$(BUILD_DIR)" --label host

arch-check-rv64: cross-build ## Check RV64 architecture layers, SCCs and worker symbol closure
	@python3 -B tools/check/layers.py --build-dir "$(BUILD_ROOT)/rv64" --label rv64 --nm "$(RV64_NM)" --check-physical-zero
	@python3 -B tools/check/symbols.py --build-dir "$(BUILD_ROOT)/rv64" --label rv64 --nm "$(RV64_NM)"

arch-check-aarch64: aarch64-build ## Check AArch64 host architecture layers, SCCs and worker symbol closure
	@python3 -B tools/check/layers.py --build-dir "$(BUILD_ROOT)/aarch64" --label aarch64 --nm "$(AARCH64_HOST_NM)" --check-physical-zero
	@python3 -B tools/check/symbols.py --build-dir "$(BUILD_ROOT)/aarch64" --label aarch64 --nm "$(AARCH64_HOST_NM)"

check: run-tests ## Run host unit, CLI, transport, corpus and name checks
	@sh tests/integration/build-revision.sh
	@./tests/oracle/check-corpus.sh
	@./tests/integration/wire.sh $(TEST)
	@./tools/check/isa-coverage.sh
	@python3 -B tools/check/layers.py --build-dir "$(BUILD_DIR)" --label host --check-physical-zero
	@python3 -B tools/check/symbols.py --build-dir "$(BUILD_DIR)" --label host
	@./tools/check/names.sh

sanitize: ## Run host test suite under ASan + UBSan
	@ASAN_OPTIONS=detect_stack_use_after_return=1:strict_string_checks=1:check_initialization_order=1:strict_init_order=1:detect_invalid_pointer_pairs=2:halt_on_error=1 \
		UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
		$(MAKE) --no-print-directory BUILD_DIR=$(BUILD_ROOT)/sanitize CC="$(SANITIZE_CC)" \
		CFLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all" run-tests

tsan: ## Run host, desktop and shared_rx tests under ThreadSanitizer
	@TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1:history_size=7 \
		$(MAKE) --no-print-directory --keep-going BUILD_DIR=$(BUILD_ROOT)/tsan \
		CFLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=thread" run-tests desktop-test shared_rx-smoke

.PHONY: desktop-test shared_rx-smoke rv64-desktop-test
desktop-test: $(CLI) ## Verify --desktop runtime on the host
	@AARCH64_CC="$(AARCH64_FIXTURE_CC)" sh tests/integration/desktop.sh "$(CLI)"

# Keep host sanitizer flags out of the AArch64 guest and native reference builds.
shared_rx-smoke: $(CLI) rootfs ## Run the threaded shared_rx guest on the host
	@$(MAKE) --no-print-directory -C tests/shared_rx OUT="$(BENCH_DIR)/shared_rx" \
		CC="$(CC)" AARCH64_CC="$(AARCH64_FIXTURE_CC)" CFLAGS= smoke-binaries
	@timeout 120 "$(CLI)" --desktop --artifact-cache off --rootfs "$(abspath $(AARCH64_ROOTFS))" \
		-- "$(BENCH_DIR)/shared_rx/shared_rx-aarch64" 2 256 2 16 4000

RV64_TEST_VLENS ?= 128 256 512 1024
RV64_DESKTOP_VLENS ?= 256 512 1024

rv64-test: export CRAFT64_STALE_WORKER := $(abspath $(WORKER))
rv64-test: cross-build $(TEST) $(WORKER) ## Execute RV64GC, RVA22, RVA23 and RVV 1.0 unit/CLI suites
	@echo "Testing RV64GC on $(QEMU_CPU)"
	@CRAFT64_TEST_ISA=gc $(RV64_RUN) $(BUILD_ROOT)/rv64/unit-tests
	@echo "Testing RVA22 scalar (Zba, Zbb, Zbs) on $(QEMU_RVA22_CPU)"
	@CRAFT64_TEST_ISA=rva22 CRAFT64_TEST_RVV=off $(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_RVA22_CPU) $(BUILD_ROOT)/rv64/unit-tests
	@echo "Testing RVA23 scalar (Zba, Zbb, Zbs, Zicond) on $(QEMU_SCALAR_CPU)"
	@CRAFT64_TEST_ISA=rva23 CRAFT64_TEST_RVV=off $(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_SCALAR_CPU) $(BUILD_ROOT)/rv64/unit-tests
	@set -e; for vl in $(RV64_TEST_VLENS); do \
		echo "Testing RVA23 RVV 1.0 VLEN=$$vl"; \
		CRAFT64_TEST_ISA=rva23 CRAFT64_EXPECT_VLEN=$$vl $(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) \
			-cpu $(QEMU_VECTOR_CPU),vlen=$$vl $(BUILD_ROOT)/rv64/unit-tests; done
	@CRAFT64_TEST_ISA=rva23 sh tests/cli.sh $(BUILD_ROOT)/rv64/craft64 $(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_SCALAR_CPU)
	@sh tests/cli.sh $(BUILD_ROOT)/rv64/craft64 $(RV64_RUN)
	@$(TEST) --registry > $(BUILD_DIR)/registry.tsv
	@$(RV64_RUN) $(BUILD_ROOT)/rv64/unit-tests --registry > $(BUILD_ROOT)/rv64/registry.tsv
	@cmp $(BUILD_DIR)/registry.tsv $(BUILD_ROOT)/rv64/registry.tsv
	@echo "Host and RV64 registry observations match (73 scalar IDs)"
	@python3 -B tools/check/layers.py --build-dir "$(BUILD_ROOT)/rv64" --label rv64 --nm "$(RV64_NM)" --check-physical-zero
	@python3 -B tools/check/symbols.py --build-dir "$(BUILD_ROOT)/rv64" --label rv64 --nm "$(RV64_NM)"

rv64-desktop-test: cross-build ## Verify --desktop runtime under RV64GC and RVA23 + RVV
	@CRAFT64_ENGINE=jit QEMU_LD_PREFIX="$(QEMU_LD_PREFIX)" AARCH64_CC="$(AARCH64_FIXTURE_CC)" \
		sh tests/integration/desktop.sh "$(BUILD_ROOT)/rv64/craft64" $(RV64_RUN)
	@set -e; for vl in $(RV64_DESKTOP_VLENS); do \
		echo "Testing --desktop on RVA23 RVV 1.0 VLEN=$$vl"; \
		CRAFT64_ENGINE=jit QEMU_LD_PREFIX="$(QEMU_LD_PREFIX)" AARCH64_CC="$(AARCH64_FIXTURE_CC)" \
			sh tests/integration/desktop.sh "$(BUILD_ROOT)/rv64/craft64" \
			$(QEMU_RISCV64) -L $(QEMU_LD_PREFIX) -cpu $(QEMU_VECTOR_CPU),vlen=$$vl; done

aarch64-test: aarch64-build $(TEST) ## Execute AArch64 host unit/CLI suites and architecture checks
	@echo "Testing AArch64 host build via $(AARCH64_RUN)"
	@$(AARCH64_RUN) $(BUILD_ROOT)/aarch64/unit-tests
	@sh tests/cli.sh $(BUILD_ROOT)/aarch64/craft64 $(AARCH64_RUN)
	@$(TEST) --registry > $(BUILD_DIR)/registry.tsv
	@$(AARCH64_RUN) $(BUILD_ROOT)/aarch64/unit-tests --registry > $(BUILD_ROOT)/aarch64/registry.tsv
	@cmp $(BUILD_DIR)/registry.tsv $(BUILD_ROOT)/aarch64/registry.tsv
	@echo "Host and AArch64 registry observations match (73 scalar IDs)"
	@python3 -B tools/check/layers.py --build-dir "$(BUILD_ROOT)/aarch64" --label aarch64 --nm "$(AARCH64_HOST_NM)" --check-physical-zero
	@python3 -B tools/check/symbols.py --build-dir "$(BUILD_ROOT)/aarch64" --label aarch64 --nm "$(AARCH64_HOST_NM)"

doc-check: all unit cross-build package ## Check local links and execute documented examples
	@python3 -B tools/check/apps.py
	@BUILD_ROOT="$(abspath $(BUILD_ROOT))" HOST_CLI="$(abspath $(CLI))" \
		RV64_CLI="$(abspath $(BUILD_ROOT)/rv64/craft64)" RV64_RUN="$(RV64_RUN)" \
		PACKAGE_DIR="$(PACKAGE_DIR)" AARCH64_ROOTFS="$(abspath $(AARCH64_ROOTFS))" python3 tools/check/docs.py

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
LIBEXECDIR ?= $(PREFIX)/libexec/craft64
LIBDIR ?= $(PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
DATADIR ?= $(PREFIX)/share/craft64
BASHCOMPDIR ?= $(PREFIX)/share/bash-completion/completions
ZSHCOMPDIR ?= $(PREFIX)/share/zsh/site-functions
FISHCOMPDIR ?= $(PREFIX)/share/fish/completions
PKGCONFIGDIR ?= $(LIBDIR)/pkgconfig
BINFMTDIR ?= $(if $(filter /usr,$(PREFIX)),/usr/lib/binfmt.d,$(PREFIX)/lib/binfmt.d)
CRAFT64_VERSION := $(shell sed -n 's/^.define C64_VERSION "\([^"]*\)"/\1/p' include/craft64/version.h)
INSTALL_BUILD_DIR := $(if $(filter command line environment,$(origin BUILD_DIR)),$(BUILD_DIR),$(BUILD_ROOT)/release$(if $(filter 1,$(RELEASE_LTO)),-lto)$(if $(PGO),-$(PGO)))
INSTALL_CFLAGS := $(if $(filter command line environment,$(origin CFLAGS)),$(CFLAGS),-O3 -DNDEBUG)

##@ Install & Packaging
install: ## Build release and install binaries, headers, pkg-config and binfmt.d
	@$(MAKE) --no-print-directory BUILD_DIR="$(INSTALL_BUILD_DIR)" CFLAGS="$(INSTALL_CFLAGS)" LTO="$(RELEASE_LTO)" install-files

install-files: all
	@install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(LIBEXECDIR)" "$(DESTDIR)$(LIBDIR)" \
		"$(DESTDIR)$(INCLUDEDIR)/craft64" "$(DESTDIR)$(DATADIR)" "$(DESTDIR)$(PKGCONFIGDIR)" \
		"$(DESTDIR)$(BINFMTDIR)" "$(DESTDIR)$(BASHCOMPDIR)" "$(DESTDIR)$(ZSHCOMPDIR)" \
		"$(DESTDIR)$(FISHCOMPDIR)"
	@install -m755 "$(CLI)" "$(WORKER)" "$(DESTDIR)$(BINDIR)/"
	@if [ -x "$(BUILD_DIR)/craft64-static" ]; then install -m755 "$(BUILD_DIR)/craft64-static" "$(DESTDIR)$(BINDIR)/"; fi
	@install -m755 tools/app/craft64-app "$(DESTDIR)$(LIBEXECDIR)/craft64-app"
	@install -m644 "$(LIB)" "$(DESTDIR)$(LIBDIR)/"
	@install -m644 include/craft64/*.h "$(DESTDIR)$(INCLUDEDIR)/craft64/"
	@install -m644 app/schema.json "$(DESTDIR)$(DATADIR)/app-schema.json"
	@install -m644 tools/app/craft64_app_pkg.py "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py"
	@install -m644 tools/completions/craft64.bash "$(DESTDIR)$(BASHCOMPDIR)/craft64"
	@install -m644 tools/completions/_craft64 "$(DESTDIR)$(ZSHCOMPDIR)/_craft64"
	@install -m644 tools/completions/craft64.fish "$(DESTDIR)$(FISHCOMPDIR)/craft64.fish"
	@sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@LIBDIR@|$(LIBDIR)|g' \
		-e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' -e 's|@VERSION@|$(CRAFT64_VERSION)|g' \
		packaging/craft64.pc.in > "$(DESTDIR)$(PKGCONFIGDIR)/craft64.pc"
	@chmod 644 "$(DESTDIR)$(PKGCONFIGDIR)/craft64.pc"
	@if [ "$$(uname -m)" != "aarch64" ]; then \
		install -d "$(DESTDIR)$(BINFMTDIR)"; \
		sed 's|/usr/bin/craft64|$(BINDIR)/craft64|g' packaging/binfmt/craft64-aarch64.conf \
			> "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"; \
		chmod 644 "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"; \
	fi
	@echo "Installed craft64 $(CRAFT64_VERSION) to $(DESTDIR)$(PREFIX)"

uninstall: ## Remove installed binaries, headers, pkg-config and binfmt.d
	@rm -f "$(DESTDIR)$(BINDIR)/craft64" "$(DESTDIR)$(BINDIR)/craft64-static" \
		"$(DESTDIR)$(BINDIR)/craft64-compiler-worker" \
		"$(DESTDIR)$(LIBEXECDIR)/craft64-app" \
		"$(DESTDIR)$(DATADIR)/app-schema.json" "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py" \
		"$(DESTDIR)$(BASHCOMPDIR)/craft64" "$(DESTDIR)$(ZSHCOMPDIR)/_craft64" \
		"$(DESTDIR)$(FISHCOMPDIR)/craft64.fish" \
		"$(DESTDIR)$(LIBDIR)/libcraft64.a" "$(DESTDIR)$(PKGCONFIGDIR)/craft64.pc" \
		"$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"
	@rm -rf "$(DESTDIR)$(INCLUDEDIR)/craft64"

install-binfmt: ## Register craft64 with Linux binfmt_misc (root)
	@cli="$(BINDIR)/craft64"; if [ ! -x "$$cli" ]; then cli="$(CLI)"; fi; \
		interp="$(BINDIR)/craft64"; if [ ! -x "$$interp" ] && [ -x "$(BINDIR)/craft64-static" ]; then interp="$(BINDIR)/craft64-static"; fi; \
		"$$cli" binfmt register --interpreter "$$interp" --flags POCF --systemd

uninstall-binfmt: ## Unregister craft64 from Linux binfmt_misc (root)
	@cli="$(BINDIR)/craft64"; if [ ! -x "$$cli" ]; then cli="$(CLI)"; fi; \
		"$$cli" binfmt unregister --systemd

rv64-install: ## Build, verify and deploy to an RV64 Linux host (RV64_HOST)
	@tools/rv64/install.sh

rv64-pgo: ## Train and rebuild natively with PGO + LTO on RV64 Linux
	+@CC="$(CC)" BUILD_ROOT="$(abspath $(BUILD_ROOT))" tools/rv64/pgo.sh

.PHONY: oracle cross-test
include mk/oracle.mk
include mk/cross-test.mk
include mk/app-test.mk
include mk/game-test.mk
include mk/weixin-test.mk
include mk/concurrency-test.mk

##@ Cross & Workloads
.PHONY: coremark-test embench-test unixbench-test
coremark-test embench-test unixbench-test: cross-build fixtures ## Validate pinned CoreMark, Embench-IoT and UnixBench workloads
	@$(MAKE) --no-print-directory -C tests/$(patsubst %-test,%,$@) test \
		OUT="$(abspath $(BUILD_ROOT)/bench/$(patsubst %-test,%,$@))" AARCH64_CC="$(AARCH64_FIXTURE_CC)" \
		AARCH64_ROOTFS="$(abspath $(AARCH64_ROOTFS))" CRAFT64_BIN="$(abspath $(BUILD_ROOT)/rv64/craft64)" \
		QEMU_AARCH64="$(QEMU_AARCH64)" RV64_RUN="$(RV64_RUN)"

.PHONY: neon-test compiler-throughput
include mk/neon-test.mk
include mk/compiler-throughput.mk
include mk/formal-fuzz.mk
# The RV64 harness compiles outside COMMON. Its cross-build probes CC separately.
rv64-fuzz-bin: private override RV64_CFLAGS += $(call probe_auto_init,$(RV64_CC),-std=c23)

include mk/distribution.mk
-include $(sort $(wildcard mk/qa-*.mk))

##@ Maintenance
.PHONY: help
help: ## Show available Make targets and descriptions
	@awk 'BEGIN { sec = "" } \
		/^##@ / { \
			sec = substr($$0, 5); \
			if (!(sec in seen_sec)) { seen_sec[sec] = 1; secs[++nsec] = sec } \
			next \
		} \
		/^[a-zA-Z0-9_.-]+([[:space:]]+[a-zA-Z0-9_.-]+)*:.*## / { \
			colon = index($$0, ":"); \
			mark = index($$0, "## "); \
			t = substr($$0, 1, colon - 1); \
			gsub(/[[:space:]]+/, " / ", t); \
			if (sec == "") { \
				sec = "Targets"; \
				if (!(sec in seen_sec)) { seen_sec[sec] = 1; secs[++nsec] = sec } \
			} \
			n = ++cnt[sec]; \
			name[sec, n] = t; \
			desc[sec, n] = substr($$0, mark + 3) \
		} \
		END { \
			printed = 0; \
			for (pass = 0; pass < 2; ++pass) \
				for (i = 1; i <= nsec; ++i) { \
					s = secs[i]; \
					if ((s == "Maintenance") != pass) continue; \
					if (printed++) printf "\n"; \
					printf "%s:\n", s; \
					for (j = 1; j <= cnt[s]; ++j) \
						printf "  %-30s %s\n", name[s, j], desc[s, j] \
				} \
		}' $(filter-out %.d,$(MAKEFILE_LIST))

clean: ## Remove the selected build tree
	$(RM) -r -- $(BUILD_ROOT)

-include $(sort $(LIBOBJ:.o=.d) $(CLIOBJ:.o=.d) $(TESTOBJ:.o=.d)) \
	$(BUILD_DIR)/src/cli/worker_main.d $(BUILD_DIR)/tests/compiler/throughput.d
