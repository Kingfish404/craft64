AARCH64_CC ?= aarch64-linux-gnu-gcc
# A GCC with final C23 support can also compile the guest C sources.
AARCH64_C23_CC ?= $(shell if $(AARCH64_CC) -std=c23 -E -x c /dev/null >/dev/null 2>&1 || \
    $(AARCH64_CC) -std=c2x -E -x c /dev/null >/dev/null 2>&1; then \
    echo "$(AARCH64_CC)"; else echo "clang --target=aarch64-linux-gnu"; fi)
AARCH64_C23_STD := $(shell if $(AARCH64_C23_CC) -std=c23 -E -x c /dev/null >/dev/null 2>&1; then \
    echo -std=c23; else echo -std=c2x; fi)
OUT_DIR ?= ../../../build/cross/aarch64-linux
AARCH64_SYSROOT ?= /usr/aarch64-linux-gnu
AARCH64_ROOTFS ?= ../../../build/cross/aarch64-rootfs
AARCH64_CFLAGS ?= -O2 -march=armv8-a
STRICT := $(AARCH64_C23_STD) -Wall -Wextra -Werror -Wpedantic -Wconversion -Wsign-conversion \
          -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -fno-common
FREESTANDING := -nostdlib -fno-stack-protector -ffreestanding -Wl,--build-id=none
STATIC := $(FREESTANDING) -static -no-pie
PROGRAMS := hello hello-c exit-42 memory tls_atomic hello-pie hello-stdio hello-stdio-exec \
            hello-stdio-static hello-stdio-static-pie auxv abi armv9

.PHONY: all rootfs binaries
all: binaries rootfs
binaries: $(addprefix $(OUT_DIR)/,$(PROGRAMS)) $(OUT_DIR)/programs.txt

$(OUT_DIR)/programs.txt: Makefile | $(OUT_DIR)
	@printf '%s\n' $(PROGRAMS) >$@.tmp
	@mv $@.tmp $@

$(OUT_DIR):
	mkdir -p $@

$(OUT_DIR)/hello $(OUT_DIR)/exit-42: $(OUT_DIR)/%: %.S linker.ld Makefile | $(OUT_DIR)
	$(AARCH64_CC) $(AARCH64_CFLAGS) $(STATIC) -Wl,-T,linker.ld $< -o $@

$(OUT_DIR)/memory $(OUT_DIR)/tls_atomic: $(OUT_DIR)/%: %.S linker-memory.ld Makefile | $(OUT_DIR)
	$(AARCH64_CC) $(AARCH64_CFLAGS) $(STATIC) -Wl,-T,linker-memory.ld $< -o $@

$(OUT_DIR)/hello-c.o: hello.c Makefile | $(OUT_DIR)
	$(AARCH64_C23_CC) $(AARCH64_CFLAGS) $(STRICT) -ffreestanding -fno-stack-protector -fno-pie -c $< -o $@

$(OUT_DIR)/hello-c: $(OUT_DIR)/hello-c.o linker.ld
	$(AARCH64_CC) $(STATIC) -Wl,-T,linker.ld $< -o $@

$(OUT_DIR)/hello-pie: hello.S Makefile | $(OUT_DIR)
	$(AARCH64_CC) $(AARCH64_CFLAGS) $(FREESTANDING) -static-pie $< -o $@

$(OUT_DIR)/%.o: %.c Makefile | $(OUT_DIR)
	$(AARCH64_C23_CC) $(AARCH64_CFLAGS) $(STRICT) -fPIE -c $< -o $@

$(OUT_DIR)/armv9.o: armv9.c Makefile | $(OUT_DIR)
	$(AARCH64_C23_CC) -O2 -march=armv9-a+sve2+bf16+i8mm+sha3+crypto+mops $(AARCH64_C23_STD) -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -fno-common -fPIE -c $< -o $@

$(OUT_DIR)/hello-stdio $(OUT_DIR)/auxv $(OUT_DIR)/abi $(OUT_DIR)/armv9: $(OUT_DIR)/%: $(OUT_DIR)/%.o
	$(AARCH64_CC) -pie $< -o $@

$(OUT_DIR)/hello-stdio-exec: $(OUT_DIR)/hello-stdio.o
	$(AARCH64_CC) -no-pie $< -o $@

$(OUT_DIR)/hello-stdio-static: $(OUT_DIR)/hello-stdio.o
	$(AARCH64_CC) -static -no-pie $< -o $@

$(OUT_DIR)/hello-stdio-static-pie: $(OUT_DIR)/hello-stdio.o
	$(AARCH64_CC) -static-pie $< -o $@

rootfs:
	@../../../tools/cross/rootfs.sh "$(AARCH64_SYSROOT)" "$(AARCH64_ROOTFS)"
