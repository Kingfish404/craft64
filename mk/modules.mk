# Seven-domain module source layout and standalone compiler-worker closure.
# Dependency direction (strict DAG):
#   core <- isa <- compile <- runtime <- bridge <- os <- cli

ENABLE_GRAPHICS ?= 1
ENABLE_DARWIN ?= 1

SRC_ALL := $(shell find src -type f -name '*.c' | LC_ALL=C sort)

CORE_SRC := $(filter src/core/%.c,$(SRC_ALL))
ISA_SRC := $(filter src/isa/%.c,$(SRC_ALL))
COMPILE_SRC := $(filter src/compile/%.c,$(SRC_ALL))
RUNTIME_SRC := $(filter src/runtime/%.c,$(SRC_ALL))

BRIDGE_THUNK_SRC := $(filter-out src/bridge/thunk/dl_static.c,$(filter src/bridge/thunk/%.c,$(SRC_ALL)))
BRIDGE_GRAPHICS_ALL := $(filter src/bridge/graphics/%.c,$(SRC_ALL))
ifeq ($(ENABLE_GRAPHICS),1)
BRIDGE_GRAPHICS_SRC := $(filter-out src/bridge/graphics/stub.c,$(BRIDGE_GRAPHICS_ALL))
else
BRIDGE_GRAPHICS_SRC := src/bridge/graphics/stub.c
endif
BRIDGE_SRC := $(BRIDGE_THUNK_SRC) $(BRIDGE_GRAPHICS_SRC)

OS_FORMAT_SRC := $(filter src/os/format/%.c,$(SRC_ALL))
OS_LINUX_SRC := $(filter src/os/linux/%.c,$(SRC_ALL))
OS_DARWIN_ALL := $(filter src/os/darwin/%.c,$(SRC_ALL))
ifeq ($(ENABLE_DARWIN),1)
OS_DARWIN_SRC := $(filter-out src/os/darwin/stub.c,$(OS_DARWIN_ALL))
else
OS_DARWIN_SRC := src/os/darwin/stub.c
endif
OS_LOADER_SRC := $(filter src/os/loader/%.c,$(SRC_ALL))
OS_SRC := $(OS_FORMAT_SRC) $(OS_LINUX_SRC) $(OS_DARWIN_SRC) $(OS_LOADER_SRC)

CLI_ALL := $(filter src/cli/%.c,$(SRC_ALL))
CLI_OPTIONS := $(filter-out src/cli/main.c src/cli/worker_main.c src/cli/subcmd.c src/cli/subcmd_static.c src/cli/binfmt_cmd.c src/cli/shell_cmd.c src/cli/profile_ini.c src/cli/profile_ini_static.c,$(CLI_ALL))

LIBSRC := $(CORE_SRC) $(ISA_SRC) $(COMPILE_SRC) $(RUNTIME_SRC) $(BRIDGE_SRC) $(OS_SRC)

# Standalone compiler-worker closure (strictly core/{base,host} + isa/decode + compile).
WORKER_SRC := \
	src/cli/worker_main.c \
	src/core/base/arena.c \
	src/core/base/profile.c \
	src/core/base/sha256.c \
	src/core/host/linux/ipc.c \
	src/core/host/linux/pidfd.c \
	$(filter src/isa/aarch64/decode/%.c,$(SRC_ALL)) \
	$(filter src/compile/target/rv64/%.c,$(SRC_ALL)) \
	$(filter src/compile/ir/%.c,$(SRC_ALL)) \
	$(filter src/compile/frontend/aarch64/%.c,$(SRC_ALL)) \
	$(filter src/compile/artifact/%.c,$(SRC_ALL)) \
	src/compile/ipc/control.c \
	$(filter src/compile/backend/rv64/%.c,$(SRC_ALL)) \
	$(filter src/compile/pipeline/%.c,$(SRC_ALL)) \
	src/compile/pool/compile.c \
	src/compile/pool/local.c \
	src/compile/pool/worker.c
