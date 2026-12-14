.DEFAULT_GOAL := build
.DELETE_ON_ERROR:
OUT ?= $(abspath ../../build/games)
AARCH64_CC ?= aarch64-linux-gnu-gcc
AARCH64_C23_CC ?= clang --target=aarch64-linux-gnu
RV64_CC ?= riscv64-linux-gnu-gcc-14
DOOM_SHA := 8bba81245c7c9ca25a62b4af193f9dc9fbdbfc0cd17b0133632af2ab5af23cef
VICE_SHA := 10c02910a52df1138e267eb0f4df51caead1907b8ab04e3daac77fe282f7226a
ZIP_SHA := 3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59
WAD_SHA := 7323bcc168c5a45ff10749b339960e98314740a734c30d4b9f3337001f9e703d
DOOM_TREE := $(OUT)/doomgeneric/source-$(DOOM_SHA)
VICE_TREE := $(OUT)/vice/source-$(VICE_SHA)
DOOM := $(DOOM_TREE)/doomgeneric
VICE := $(VICE_TREE)/Vice11/src
ZIP := $(OUT)/downloads/freedoom-0.13.0.zip
WAD := $(OUT)/freedoom1.wad
.PHONY: sources doom-source vice-source wad-source build native engines
sources: doom-source vice-source wad-source
doom-source:
	@$(MAKE) -f ../../mk/bench-source.mk OUT="$(OUT)/doomgeneric" UPSTREAM=ozkl/doomgeneric \
	    SNAPSHOT=2024-05-22T23:26:28Z COMMIT=e02ae9633191bad20d5302d04423b68381883f1e SHA256=$(DOOM_SHA) "$(DOOM_TREE)/.verified"
vice-source:
	@$(MAKE) -f ../../mk/bench-source.mk OUT="$(OUT)/vice" UPSTREAM=bluefeversoft/vice \
	    SNAPSHOT=2025-01-10T15:46:40Z COMMIT=086632095d1e71d310d244773805be32fe8215a3 SHA256=$(VICE_SHA) "$(VICE_TREE)/.verified"
$(ZIP):
	@mkdir -p "$(@D)"
	@set -eu; tmp=$$(mktemp "$@.XXXXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	    curl -fsSL --retry 3 https://github.com/freedoom/freedoom/releases/download/v0.13.0/freedoom-0.13.0.zip -o "$$tmp"; \
	    echo "$(ZIP_SHA)  $$tmp" | sha256sum -c -; mv "$$tmp" "$@"
$(WAD): $(ZIP)
	@set -eu; tmp=$$(mktemp "$@.XXXXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	    unzip -p "$<" freedoom-0.13.0/freedoom1.wad > "$$tmp"; \
	    echo "$(WAD_SHA)  $$tmp" | sha256sum -c -; mv "$$tmp" "$@"
wad-source: $(ZIP) $(WAD)
	@printf '%s  %s\n' $(ZIP_SHA) "$(ZIP)" $(WAD_SHA) "$(WAD)" | sha256sum -c -

build native: sources
	@$(MAKE) engines ARCH=$(if $(filter native,$@),rv64,aarch64)

# Read the engine's own inventory after extraction. Substitute only its display backend.
ifeq ($(MAKECMDGOALS),engines)
BIN := $(OUT)/$(ARCH)
OBJ := $(OUT)/obj/$(ARCH)
ENGINE_CC := $(if $(filter rv64,$(ARCH)),$(RV64_CC),$(AARCH64_CC))
PORT_CC := $(if $(filter rv64,$(ARCH)),$(RV64_CC),$(AARCH64_C23_CC))
DOOM_OBJS := $(filter-out doomgeneric_xlib.o,$(shell sed -n 's/^SRC_DOOM = //p' "$(DOOM)/Makefile"))
VICE_OBJS := attack bitboards board data evaluate hashkeys init io makemove movegen perft polybook polykeys pvtable search validate
RES := -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200
UPSTREAM_FLAGS := -std=gnu11 -O2 -fwrapv -fno-strict-aliasing
PORT_FLAGS := -O2 $(STRICT) -D_POSIX_C_SOURCE=200809L -I../../src -I../../include

engines: $(BIN)/doom $(BIN)/doom_indexed $(BIN)/vice
$(OBJ)/doom/%.o: $(DOOM)/%.c $(DOOM_TREE)/.verified Makefile
	@mkdir -p "$(@D)"
	@$(ENGINE_CC) $(UPSTREAM_FLAGS) -DNORMALUNIX -DLINUX -D_DEFAULT_SOURCE $(RES) -c "$<" -o "$@"
$(OBJ)/doom_indexed/%.o: $(DOOM)/%.c $(DOOM_TREE)/.verified Makefile
	@mkdir -p "$(@D)"
	@$(ENGINE_CC) $(UPSTREAM_FLAGS) -DNORMALUNIX -DLINUX -D_DEFAULT_SOURCE -DCMAP256 $(RES) -c "$<" -o "$@"
$(OBJ)/vice/%.o: $(VICE)/%.c $(VICE_TREE)/.verified Makefile
	@mkdir -p "$(@D)"
	@$(ENGINE_CC) $(UPSTREAM_FLAGS) -c "$<" -o "$@"
$(OBJ)/doomgeneric_headless.o: doomgeneric_headless.c wall.h $(DOOM_TREE)/.verified Makefile
	@mkdir -p "$(@D)"
	$(PORT_CC) $(PORT_FLAGS) $(RES) -isystem "$(DOOM)" -MMD -MP -c "$<" -o "$@"
$(OBJ)/doomgeneric_indexed.o: doomgeneric_indexed.c wall.h $(DOOM_TREE)/.verified Makefile
	@mkdir -p "$(@D)"
	$(PORT_CC) $(PORT_FLAGS) -DCMAP256 $(RES) -isystem "$(DOOM)" -MMD -MP -c "$<" -o "$@"
$(OBJ)/vice_headless.o: vice_headless.c wall.h $(VICE_TREE)/.verified Makefile
	@mkdir -p "$(@D)"
	$(PORT_CC) $(PORT_FLAGS) -isystem "$(VICE)" -MMD -MP -c "$<" -o "$@"
$(OBJ)/sha256.o: ../../src/core/base/sha256.c Makefile
	@mkdir -p "$(@D)"
	$(PORT_CC) $(PORT_FLAGS) -MMD -MP -c "$<" -o "$@"
$(BIN)/doom: $(addprefix $(OBJ)/doom/,$(DOOM_OBJS)) $(OBJ)/doomgeneric_headless.o $(OBJ)/sha256.o
	@mkdir -p "$(@D)"
	@$(ENGINE_CC) -o "$@" $^ -lm
$(BIN)/doom_indexed: $(addprefix $(OBJ)/doom_indexed/,$(DOOM_OBJS)) $(OBJ)/doomgeneric_indexed.o
	@mkdir -p "$(@D)"
	@$(ENGINE_CC) -Wl,--wrap=I_InitGraphics -o "$@" $^ -lm
$(BIN)/vice: $(addprefix $(OBJ)/vice/,$(addsuffix .o,$(VICE_OBJS))) $(OBJ)/vice_headless.o
	@mkdir -p "$(@D)"
	@$(ENGINE_CC) -o "$@" $^
-include $(OBJ)/doomgeneric_headless.d $(OBJ)/doomgeneric_indexed.d $(OBJ)/vice_headless.d $(OBJ)/sha256.d
endif
