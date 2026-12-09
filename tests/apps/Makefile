OUT ?= $(abspath ../../build/apps)
BIN := $(OUT)/bin
AARCH64_CC ?= aarch64-linux-gnu-gcc
AARCH64_CXX ?= aarch64-linux-gnu-g++
AARCH64_C23_CC ?= clang --target=aarch64-linux-gnu
RV64_CC ?= riscv64-linux-gnu-gcc-14
RV64_BIN := $(OUT)/rv64
LUA := $(OUT)/lua-5.4.8
LZ4 := $(OUT)/lz4-1.10.0
XXH := $(OUT)/xxHash-0.8.3
SQL := $(OUT)/sqlite-amalgamation-3490100
.PHONY: build sources bench-build bench-native
build: $(addprefix $(BIN)/,lua lz4 xxhsum sqlite_app cpp_app dlopen_app libplugin.so frontier)
bench-build: build $(BIN)/lz4_bench $(BIN)/xxh64_bench
bench-native: $(addprefix $(RV64_BIN)/,lua lz4_bench xxh64_bench)
sources:
	@python3 sources.py "$(OUT)"
$(addsuffix /.verified,$(LUA) $(LZ4) $(XXH) $(SQL)): | sources
	@test -f "$@"
$(BIN) $(RV64_BIN):
	@mkdir -p "$@"
$(BIN)/lua: $(LUA)/.verified Makefile | $(BIN)
	$(MAKE) -C "$(LUA)/src" CC="$(AARCH64_CC)" AR="ar rc" MYCFLAGS="-DLUA_USE_LINUX" MYLIBS="-ldl" lua
	cp "$(LUA)/src/lua" "$@"
$(BIN)/lz4: $(LZ4)/.verified Makefile | $(BIN)
	$(MAKE) -C "$(LZ4)/programs" CC="$(AARCH64_CC)" lz4-nomt
	cp "$(LZ4)/programs/lz4-nomt" "$@"
$(BIN)/xxhsum: $(XXH)/.verified Makefile | $(BIN)
	$(MAKE) -C "$(XXH)" CC="$(AARCH64_CC)" xxhsum
	cp "$(XXH)/xxhsum" "$@"
$(OUT)/sqlite3.o: $(SQL)/.verified Makefile
	$(AARCH64_CC) -O2 -c "$(SQL)/sqlite3.c" -o "$@"
$(BIN)/sqlite_app: sqlite_app.c $(OUT)/sqlite3.o Makefile | $(BIN)
	$(AARCH64_C23_CC) -O2 $(STRICT) -I"$(SQL)" $< "$(OUT)/sqlite3.o" -lm -ldl -pthread -o "$@"
$(BIN)/cpp_app: cpp_app.cpp Makefile | $(BIN)
	$(AARCH64_CXX) -std=c++17 -O2 -Wall -Wextra -Werror -Wpedantic $< -o "$@"
$(BIN)/dlopen_app $(BIN)/frontier: $(BIN)/%: %.c Makefile | $(BIN)
	$(AARCH64_C23_CC) -O2 $(STRICT) $< -o "$@" -ldl -pthread
$(BIN)/libplugin.so: plugin.c Makefile | $(BIN)
	$(AARCH64_C23_CC) -O2 $(STRICT) -shared -fPIC $< -o "$@"
$(BIN)/lz4_bench: lz4_bench.c $(LZ4)/.verified Makefile | $(BIN)
	$(AARCH64_CC) -O2 -I"$(LZ4)/lib" $< "$(LZ4)/lib/lz4.c" -o "$@"
$(BIN)/xxh64_bench: xxh64_bench.c $(XXH)/.verified Makefile | $(BIN)
	$(AARCH64_CC) -O2 -I"$(XXH)" $< -o "$@"
$(RV64_BIN)/lua: $(LUA)/.verified Makefile | $(RV64_BIN)
	$(MAKE) -C "$(LUA)/src" clean >/dev/null
	$(MAKE) -C "$(LUA)/src" CC="$(RV64_CC)" AR="riscv64-linux-gnu-ar rc" MYCFLAGS="-DLUA_USE_LINUX" MYLIBS="-ldl" lua
	cp "$(LUA)/src/lua" "$@"
	$(MAKE) -C "$(LUA)/src" clean >/dev/null
$(RV64_BIN)/lz4_bench: lz4_bench.c $(LZ4)/.verified Makefile | $(RV64_BIN)
	$(RV64_CC) -O2 -I"$(LZ4)/lib" $< "$(LZ4)/lib/lz4.c" -o "$@"
$(RV64_BIN)/xxh64_bench: xxh64_bench.c $(XXH)/.verified Makefile | $(RV64_BIN)
	$(RV64_CC) -O2 -I"$(XXH)" $< -o "$@"
