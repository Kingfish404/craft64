OUT ?= ../../build/neon
QEMU_RISCV64 ?= qemu-riscv64
QEMU_AARCH64 ?= qemu-aarch64
NEON_VLENS ?= 128 256 512 1024
STRICT ?= -std=c2x
FLAGS := -O2 $(STRICT)
.PHONY: test build steady
probes := scalar guest native scalar-rv64
build: $(addprefix $(OUT)/,$(probes) $(addsuffix -long,$(probes)))
steady: $(addprefix $(OUT)/,scalar-steady guest-steady native-steady)
$(addprefix $(OUT)/,$(addsuffix -long,$(probes))): FLAGS += -DC64_NEON_BENCH
$(addprefix $(OUT)/,scalar-steady guest-steady native-steady): FLAGS += -DC64_NEON_ROUNDS=20480
$(OUT)/scalar-rv64 $(OUT)/scalar-rv64-long: scalar.c inputs.h | $(OUT)
	$(RV64_CC) $(FLAGS) -march=rv64gc -mabi=lp64d $< -o "$@"
$(OUT):
	mkdir -p "$@"
$(OUT)/scalar $(OUT)/scalar-long $(OUT)/scalar-steady: scalar.c inputs.h | $(OUT)
	$(CC) $(FLAGS) $< -o "$@"
$(OUT)/guest $(OUT)/guest-long $(OUT)/guest-steady: guest_neon.c inputs.h Makefile ../fixtures/aarch64-linux/linker.ld | $(OUT)
	$(AARCH64_CC) $(FLAGS) -fno-tree-vectorize -fno-tree-slp-vectorize -ffreestanding -nostdlib -static \
	    -Wl,--build-id=none,-T,../fixtures/aarch64-linux/linker.ld $< -o "$@"
$(OUT)/native $(OUT)/native-long $(OUT)/native-steady: native_rvv.c inputs.h | $(OUT)
	$(RV64_CC) $(FLAGS) -march=rv64gcv -mabi=lp64d $< -o "$@"
test: $(OUT)/scalar $(OUT)/guest $(OUT)/native
	@set -eu; unset QEMU_CPU; "$(OUT)/scalar" > "$(OUT)/expected"; \
	$(QEMU_AARCH64) "$(OUT)/guest" > "$(OUT)/arm"; \
	"$(HOST_CLI)" --engine interp "$(OUT)/guest" > "$(OUT)/interp"; \
	$(QEMU_RISCV64) -L "$(SYSROOT)" -cpu sifive-u54 "$(CLI)" --engine jit --artifact-cache off --jit-stats \
	    "$(OUT)/guest" > "$(OUT)/gc" 2>"$(OUT)/gc.stats"; \
	grep -q 'vector_instructions=0 ' "$(OUT)/gc.stats"; \
	for vl in $(NEON_VLENS); do \
		cpu="$(VECTOR_CPU),vlen=$$vl"; \
		$(QEMU_RISCV64) -L "$(SYSROOT)" -cpu "$$cpu" "$(OUT)/native" > "$(OUT)/native-$$vl"; \
		CRAFT64_TEST_ISA=rva23 $(QEMU_RISCV64) -L "$(SYSROOT)" -cpu "$$cpu" "$(CLI)" --engine jit \
			--artifact-cache off --jit-stats "$(OUT)/guest" > "$(OUT)/jit-$$vl" 2>"$(OUT)/jit-$$vl.stats"; \
		grep -Eq 'vector_instructions=[1-9][0-9]* ' "$(OUT)/jit-$$vl.stats"; \
	done; \
	modes="arm interp gc"; \
	for vl in $(NEON_VLENS); do modes="$$modes native-$$vl jit-$$vl"; done; \
	nmodes=0; \
	for mode in $$modes; do \
		cmp "$(OUT)/expected" "$(OUT)/$$mode"; \
		nmodes=$$((nmodes + 1)); \
	done; \
	test "$$(wc -c < "$(OUT)/expected")" -eq 6144; \
	sha256sum "$(OUT)/expected" "$(OUT)/guest"; \
	echo "NEON: 64 integer and FP inputs, 6144 bytes equal across all $$nmodes execution modes"
