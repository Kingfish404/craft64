#!/bin/sh
set -eu
cli=$(realpath "${1:?launcher}")
shift
base=$(CDPATH='' cd -- "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -static \
	"$base/tests/integration/drm.c" -o drm
if [ -n "${CRAFT64_TEST_DRM_DEVICE:-}" ]; then
	timeout 30 "$@" "$cli" --desktop --artifact-cache off -- ./drm "$CRAFT64_TEST_DRM_DEVICE"
else
	timeout 30 "$@" "$cli" --desktop --artifact-cache off -- ./drm
fi
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -pthread -static \
	"$base/tests/integration/desktop.c" -o desktop
mkdir -p root/usr/share/craft64-test root/lib
printf overlay > root/lib/desktop-data
ln -s /lib/desktop-data root/usr/share/craft64-test/link
timeout 120 "$@" "$cli" --desktop --loader-timing --artifact-cache off --rootfs "$work/root" \
	-- ./desktop overlay 2>"$work/timing" || { cat "$work/timing" >&2; exit 1; }
grep -Eq 'desktop_fork=[0-9]+ gate_ns=[0-9]+ .*copied_bytes=[0-9]+ remaps=[0-9]+ .*child_ready_ns=[0-9]+' "$work/timing"
grep -Eq 'desktop_exec=[0-9]+ (fallback=[a-z_]+|image_ns=[0-9]+ .*exec_ready_ns=[0-9]+)' "$work/timing"
grep -Eq 'desktop_memory=[0-9]+ active_jits=[0-9]+ active_jit_bytes=[0-9]+ idle_jits=[0-9]+ idle_jit_bytes=[0-9]+ arena_pool=[0-9]+ arena_pool_bytes=[0-9]+ memo_entries=[0-9]+ memo_bytes=[0-9]+' "$work/timing"
if [ "${CRAFT64_ENGINE:-}" = jit ]; then
	grep -Eq 'desktop_child=[0-9]+ compile_requests=[0-9]+ pack_hits=[0-9]+ reactivated=[0-9]+ cold=[0-9]+ source=[0-9]+ epoch=[0-9]+ exec_dispatch_ns=[0-9]+' "$work/timing"
fi
sh "$base/tests/integration/x86-dispatch.sh" "$cli" "$@"
image="$base/build/weixin/WeChatLinux_arm64.AppImage"
if [ "$#" -eq 0 ] && [ -f "$image" ]; then
	timeout 180 "$cli" --desktop --artifact-cache off -- "$image" --appimage-extract wechat-payload.sha256
	test "$(wc -c <squashfs-root/wechat-payload.sha256)" -eq 65
	LC_ALL=C grep -Eq '^[a-f0-9]{64}$' squashfs-root/wechat-payload.sha256
	if [ -f "$(dirname "$image")/squashfs-root/wechat-payload.sha256" ]; then
		cmp squashfs-root/wechat-payload.sha256 "$(dirname "$image")/squashfs-root/wechat-payload.sha256"
	fi
	echo "Desktop AppImage extraction passed"
fi
