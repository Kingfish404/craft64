ROOT := $(abspath ../..)
ENGINE ?= docker
CROSS_IMAGE ?= craft64-cross
RV64_IMAGE ?= craft64-rv64
.DEFAULT_GOAL := help
.PHONY: help cross-build cross-test app-test rv64-test package package-test image rv64-image shell rv64-shell
help:
	@echo 'cross-build cross-test app-test rv64-test package package-test image rv64-image shell rv64-shell'
cross-build cross-test app-test rv64-test package package-test:
	@$(MAKE) -C "$(ROOT)" $@
image:
	$(ENGINE) build -f "$(ROOT)/tools/cross/Dockerfile" -t "$(CROSS_IMAGE)" "$(ROOT)"
rv64-image:
	$(ENGINE) build --platform linux/riscv64 -f "$(ROOT)/tools/cross/Dockerfile.riscv64" -t "$(RV64_IMAGE)" "$(ROOT)"
shell:
	$(ENGINE) run --rm -it -v "$(ROOT):/work" -w /work "$(CROSS_IMAGE)"
rv64-shell:
	$(ENGINE) run --rm -it --platform linux/riscv64 -v "$(ROOT):/work" -w /work "$(RV64_IMAGE)"
