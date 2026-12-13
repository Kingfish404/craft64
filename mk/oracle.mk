AARCH64_AS ?= aarch64-linux-gnu-as
AARCH64_LD ?= aarch64-linux-gnu-ld
AARCH64_OBJCOPY ?= aarch64-linux-gnu-objcopy
AARCH64_LINK ?= aarch64-linux-gnu-gcc
AARCH64_CC ?= clang --target=aarch64-linux-gnu
QEMU_AARCH64 ?= qemu-aarch64
ORACLE_DIR := $(BUILD_DIR)/tests/oracle
ORACLE_OBJ := $(call objects,$(filter-out tests/oracle/guest.c,$(shell find tests/oracle -type f -name '*.c' | LC_ALL=C sort)))

$(ORACLE_DIR)/oracle: $(ORACLE_OBJ) $(LIB)
	$(LINK) -o $@ $^ $(LDLIBS)

$(ORACLE_DIR)/guest.o: tests/oracle/guest.c tests/oracle/layout.h Makefile mk/oracle.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) $(STRICT) -O2 -fno-stack-protector -c $< -o $@

$(ORACLE_DIR)/tls.o: tests/oracle/tls.S
	@mkdir -p $(@D)
	$(AARCH64_AS) -o $@ $<

$(ORACLE_DIR)/guest: $(ORACLE_DIR)/guest.o $(ORACLE_DIR)/tls.o
	$(AARCH64_LINK) -static -o $@ $^

$(ORACLE_DIR)/corpus.S: tests/oracle/corpus.tsv
	@mkdir -p $(@D)
	@awk -F '\t' 'BEGIN { print ".arch armv9.4-a+sve2+bf16+i8mm+sha3+rdm+mops+hbc+rng+crypto\n.text" } /^D[012]\t/ { print $$6 }' $< > $@

$(ORACLE_DIR)/corpus.bin: $(ORACLE_DIR)/corpus.S
	$(AARCH64_AS) -o $(ORACLE_DIR)/corpus.o $<
	$(AARCH64_LD) -Ttext=0 -e 0 -o $(ORACLE_DIR)/corpus.elf $(ORACLE_DIR)/corpus.o
	$(AARCH64_OBJCOPY) -j .text -O binary $(ORACLE_DIR)/corpus.elf $@

##@ Test & Verification
oracle: $(ORACLE_DIR)/oracle $(ORACLE_DIR)/guest $(ORACLE_DIR)/corpus.bin ## Assemble and replay the AArch64 observation corpus
	@$(QEMU_AARCH64) --version | head -1
	@$(ORACLE_DIR)/oracle tests/oracle/corpus.tsv $(ORACLE_DIR)/corpus.bin $(QEMU_AARCH64) $(ORACLE_DIR)/guest $(CASE)

-include $(ORACLE_OBJ:.o=.d)
