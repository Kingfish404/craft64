PACKAGE_DIR ?= $(abspath $(BUILD_ROOT)/package)
BENCH_DIR := $(abspath $(BUILD_ROOT)/bench)
RESULTS_DIR ?= $(BENCH_DIR)/results
EMBENCH_GSF ?= 1
GC_RELEASE := $(abspath $(BUILD_ROOT)/release-rv64gc)
RVA22_RELEASE := $(abspath $(BUILD_ROOT)/release-rva22)
RVA23_RELEASE := $(abspath $(BUILD_ROOT)/release-rva23)
X86_64_RELEASE := $(abspath $(BUILD_ROOT)/release-x86_64)
AARCH64_RELEASE := $(abspath $(BUILD_ROOT)/release-aarch64)
RELEASE_FLAGS := -O3 -DNDEBUG
RELEASE_AR := $(if $(filter 1,$(RELEASE_LTO)),$(RV64_LTO_AR),$(RV64_AR))
X86_64_RELEASE_AR := $(if $(filter 1,$(RELEASE_LTO)),$(X86_64_LTO_AR),$(X86_64_AR))
AARCH64_RELEASE_AR := $(if $(filter 1,$(RELEASE_LTO)),$(AARCH64_HOST_LTO_AR),$(AARCH64_HOST_AR))
PACKAGE_TIERS ?= rv64gc rva22 rva23 x86_64 aarch64
PACKAGE_TIER_DEPS = \
	$(if $(filter rv64gc,$(PACKAGE_TIERS)),rv64-release-gc) \
	$(if $(filter rva22,$(PACKAGE_TIERS)),rv64-release-rva22) \
	$(if $(filter rva23,$(PACKAGE_TIERS)),rv64-release-rva23) \
	$(if $(filter x86_64,$(PACKAGE_TIERS)),x86_64-release) \
	$(if $(filter aarch64,$(PACKAGE_TIERS)),aarch64-release)

.PHONY: rv64-release-gc rv64-release-rva22 rv64-release-rva23 x86_64-release aarch64-release bench-inputs bench package dev-kit deb deb-test release-bundle package-test devkit-test static-cli
rv64-release-gc:
	@$(MAKE) --no-print-directory BUILD_DIR="$(GC_RELEASE)" \
		CC="$(RV64_CC)" AR="$(RELEASE_AR)" CFLAGS="$(RELEASE_FLAGS)" \
		ARCH_FLAGS="$(RV64_CFLAGS)" LTO="$(RELEASE_LTO)" all static-cli

rv64-release-rva22:
	@$(MAKE) --no-print-directory BUILD_DIR="$(RVA22_RELEASE)" \
		CC="$(RV64_CC)" AR="$(RELEASE_AR)" CFLAGS="$(RELEASE_FLAGS)" \
		ARCH_FLAGS="$(RVA22_CFLAGS)" LTO="$(RELEASE_LTO)" all static-cli

rv64-release-rva23:
	@$(MAKE) --no-print-directory BUILD_DIR="$(RVA23_RELEASE)" \
		CC="$(RV64_CC)" AR="$(RELEASE_AR)" CFLAGS="$(RELEASE_FLAGS)" \
		ARCH_FLAGS="$(RVA23_CFLAGS)" LTO="$(RELEASE_LTO)" all static-cli

x86_64-release:
	@$(MAKE) --no-print-directory BUILD_DIR="$(X86_64_RELEASE)" \
		CC="$(X86_64_CC)" AR="$(X86_64_RELEASE_AR)" CFLAGS="$(RELEASE_FLAGS)" \
		ARCH_FLAGS="$(X86_64_CFLAGS)" LTO="$(RELEASE_LTO)" all static-cli

aarch64-release:
	@$(MAKE) --no-print-directory BUILD_DIR="$(AARCH64_RELEASE)" \
		CC="$(AARCH64_HOST_CC)" AR="$(AARCH64_RELEASE_AR)" CFLAGS="$(RELEASE_FLAGS)" \
		ARCH_FLAGS="$(AARCH64_HOST_CFLAGS)" LTO="$(RELEASE_LTO)" all static-cli

static-cli: $(BUILD_DIR)/craft64-static
STATIC_DLOBJ := $(call objects,src/bridge/thunk/dl_static.c)
$(BUILD_DIR)/craft64-static: $(CLIOBJ) $(CLI_STATIC_SUBCMD_OBJ) $(STATIC_DLOBJ) $(LIB)
	$(LINK) -static -o $@ $^ -lm $(THREAD_FLAGS)

bench-inputs: fixtures
	@$(MAKE) --no-print-directory -C tests/coremark OUT="$(BENCH_DIR)/coremark" \
		AARCH64_CC="$(AARCH64_FIXTURE_CC)" RV64_CC="$(RV64_CC)" build native
	@$(MAKE) --no-print-directory -C tests/embench OUT="$(BENCH_DIR)/embench" \
		AARCH64_CC="$(AARCH64_FIXTURE_CC)" RV64_CC="$(RV64_CC)" build native
	@$(MAKE) --no-print-directory -C tests/neon OUT="$(abspath $(BUILD_ROOT)/neon)" \
		CC="$(CC)" RV64_CC="$(RV64_CC)" AARCH64_CC="$(AARCH64_CC)" STRICT="$(STRICT)" build
	@"$(abspath $(BUILD_ROOT)/neon)/scalar" > "$(abspath $(BUILD_ROOT)/neon)/expected"
	@"$(abspath $(BUILD_ROOT)/neon)/scalar-long" > "$(abspath $(BUILD_ROOT)/neon)/expected-long"

##@ Cross & Workloads
bench: rv64-release-rva23 bench-inputs ## Record standalone RVA23 release benchmark measurements
	@env CRAFT64_BIN="$(RVA23_RELEASE)/craft64" QEMU_RISCV64="$(QEMU_RISCV64)" \
		BENCH_CPU_MODEL="$(QEMU_VECTOR_CPU),vlen=256" QEMU_LD_PREFIX="$(QEMU_LD_PREFIX)" \
		RESULTS_DIR="$(RESULTS_DIR)" BUILD_ROOT="$(abspath $(BUILD_ROOT))" \
		BENCH_RV64_CC="$(RV64_CC)" BENCH_AARCH64_CC="$(AARCH64_FIXTURE_CC)" \
		AARCH64_ROOTFS="$(abspath $(AARCH64_ROOTFS))" EMBENCH_GSF="$(EMBENCH_GSF)" \
		BENCH_FLAGS="$(RELEASE_FLAGS) $(RVA23_CFLAGS)" python3 tests/bench/measure.py all

##@ Install & Packaging
# End-user runtime tarballs (no tests, fixtures, benchmarks or source trees).
package: $(PACKAGE_TIER_DEPS) ## Build end-user runtime tarballs (rv64gc, rva22, rva23, x86_64, aarch64)
	@PACKAGE_KIND=release PACKAGE_TIERS="$(PACKAGE_TIERS)" BUILD_ROOT="$(abspath $(BUILD_ROOT))" PACKAGE_DIR="$(PACKAGE_DIR)" \
		AARCH64_SYSROOT="$(AARCH64_SYSROOT)" RV64_SYSROOT="$(QEMU_LD_PREFIX)" \
		RV64_CC="$(RV64_CC)" RV64_CFLAGS="$(RV64_CFLAGS)" \
		RVA22_CFLAGS="$(RVA22_CFLAGS)" RVA23_CFLAGS="$(RVA23_CFLAGS)" \
		X86_64_CC="$(X86_64_CC)" X86_64_CFLAGS="$(X86_64_CFLAGS)" \
		AARCH64_HOST_CC="$(AARCH64_HOST_CC)" AARCH64_HOST_CFLAGS="$(AARCH64_HOST_CFLAGS)" \
		RELEASE_FLAGS="$(RELEASE_FLAGS)" \
		tools/cross/package.sh

# Developer offline qualification and benchmark kits (separate from end-user releases).
dev-kit: rv64-release-gc rv64-release-rva22 rv64-release-rva23 bench-inputs ## Build developer offline qualification and benchmark kits
	@PACKAGE_KIND=devkit PACKAGE_TIERS="rv64gc rva22 rva23" BUILD_ROOT="$(abspath $(BUILD_ROOT))" PACKAGE_DIR="$(PACKAGE_DIR)" \
		AARCH64_ROOTFS="$(abspath $(AARCH64_ROOTFS))" RV64_SYSROOT="$(QEMU_LD_PREFIX)" \
		RV64_CC="$(RV64_CC)" AARCH64_CC="$(AARCH64_FIXTURE_CC)" RV64_CFLAGS="$(RV64_CFLAGS)" \
		RVA22_CFLAGS="$(RVA22_CFLAGS)" RVA23_CFLAGS="$(RVA23_CFLAGS)" \
		RELEASE_FLAGS="$(RELEASE_FLAGS)" EMBENCH_GSF="$(EMBENCH_GSF)" \
		tools/cross/package.sh --devkit

# End-user Debian/Ubuntu packages (no tests, fixtures or benchmarks).
deb: $(PACKAGE_TIER_DEPS) ## Build reproducible Debian packages (.deb for riscv64, amd64, arm64)
	@PACKAGE_TIERS="$(PACKAGE_TIERS)" BUILD_ROOT="$(abspath $(BUILD_ROOT))" PACKAGE_DIR="$(PACKAGE_DIR)" \
		AARCH64_SYSROOT="$(AARCH64_SYSROOT)" tools/cross/deb.sh

release-bundle: package deb ## Build multi-arch kits, .deb packages, source archive and SHA256SUMS
	@set -eu; version=$$(awk '/^#define C64_VERSION / {gsub(/"/,"",$$3); print $$3}' include/craft64/version.h); \
		src="craft64-$$version-src.tar.gz"; \
		tar --sort=name --format=gnu --mtime="@$${SOURCE_DATE_EPOCH:-0}" --owner=0 --group=0 --numeric-owner \
			--transform="s|^|craft64-$$version/|" -cf - \
			Makefile .github README.md CONTRIBUTING.md SECURITY.md CITATION.cff LICENSE app include mk packaging src tests tools docs | \
			gzip -n -9 > "$(PACKAGE_DIR)/$$src"; \
		./tools/check/names.sh --archive "$(PACKAGE_DIR)/$$src"; \
		(cd "$(PACKAGE_DIR)" && sha256sum "$$src" > "$$src.sha256" && \
		 files=""; \
		 for tier in $(PACKAGE_TIERS); do files="$$files craft64-$$version-$$tier.tar.gz"; done; \
		 files="$$files $$src"; \
		 for tier in $(PACKAGE_TIERS); do \
			case "$$tier" in \
				rv64gc) files="$$files craft64_$${version}_riscv64.deb" ;; \
				rva22) files="$$files craft64-rva22_$${version}_riscv64.deb" ;; \
				rva23) files="$$files craft64-rva23_$${version}_riscv64.deb" ;; \
				x86_64) files="$$files craft64_$${version}_amd64.deb" ;; \
				aarch64) files="$$files craft64_$${version}_arm64.deb" ;; \
			esac; \
		 done; \
		 sha256sum $$files > SHA256SUMS); \
		echo "Release bundle ready in $(PACKAGE_DIR) (version $$version, tiers: $(PACKAGE_TIERS))"

package-test: package deb fixtures ## Verify offline multi-arch kits and Debian packages in isolation
	@PACKAGE_TIERS="$(PACKAGE_TIERS)" QEMU_RISCV64="$(QEMU_RISCV64)" QEMU_AARCH64="$(QEMU_AARCH64)" \
		AARCH64_SYSROOT="$(AARCH64_SYSROOT)" GC_CPU="$(QEMU_CPU)" \
		RVA22_CPU="$(QEMU_RVA22_VECTOR_CPU),vlen=256" \
		RVA23_CPU="$(QEMU_VECTOR_CPU),vlen=256" \
		GUEST_FIXTURE="$(abspath $(BUILD_ROOT)/cross/aarch64-linux/hello-stdio)" \
		tests/integration/package.sh "$(PACKAGE_DIR)"

devkit-test: dev-kit ## Verify developer offline kits in isolation
	@QEMU_RISCV64="$(QEMU_RISCV64)" GC_CPU="$(QEMU_CPU)" \
		RVA22_CPU="$(QEMU_RVA22_VECTOR_CPU),vlen=256" \
		RVA23_CPU="$(QEMU_VECTOR_CPU),vlen=256" \
		tests/integration/package.sh --devkit "$(PACKAGE_DIR)"
