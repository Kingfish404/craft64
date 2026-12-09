.DEFAULT_GOAL := prepare
.DELETE_ON_ERROR:
OUT ?= $(abspath ../../build/weixin)
WEIXIN_URL ?= https://dldir1v6.qq.com/weixin/Universal/Linux/WeChatLinux_arm64.AppImage
AARCH64_CC ?= aarch64-linux-gnu-gcc
QEMU_AARCH64 ?= qemu-aarch64
APPIMAGE := $(OUT)/WeChatLinux_arm64.AppImage
PAYLOAD_TAR := $(OUT)/squashfs-root/wechat-payload.tar
APP_STAMP := $(OUT)/app/.extracted
ZLIB_SHIM := $(OUT)/lib/libz.so.1

.PHONY: prepare
prepare: $(APPIMAGE) $(APP_STAMP) $(ZLIB_SHIM)

$(APPIMAGE):
	@mkdir -p "$(@D)"
	@set -eu; tmp=$$(mktemp "$@.XXXXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	    curl -fsSL --retry 3 "$(WEIXIN_URL)" -o "$$tmp"; \
	    chmod 0755 "$$tmp"; mv "$$tmp" "$@"

$(PAYLOAD_TAR): $(APPIMAGE)
	@set -eu; rm -rf "$(OUT)/squashfs-root"; \
	    if command -v unsquashfs >/dev/null 2>&1; then \
	        off=$$($(QEMU_AARCH64) "$(APPIMAGE)" --appimage-offset); \
	        unsquashfs -q -o "$$off" -d "$(OUT)/squashfs-root" "$(APPIMAGE)"; \
	    else \
	        (cd "$(OUT)" && $(QEMU_AARCH64) "$(APPIMAGE)" --appimage-extract >/dev/null); \
	    fi

$(APP_STAMP): $(PAYLOAD_TAR)
	@mkdir -p "$(OUT)/app"
	@tar -xf "$(PAYLOAD_TAR)" -C "$(OUT)/app"
	@touch "$@"

$(ZLIB_SHIM): zshim.c zshim.map
	@mkdir -p "$(@D)"
	@$(AARCH64_CC) -shared -fPIC -O2 -Wl,-soname,libz.so.1 -Wl,--version-script=zshim.map zshim.c -o "$@"
