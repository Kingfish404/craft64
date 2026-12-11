#!/bin/sh
set -eu
cli=$(realpath "${1:?launcher}")
shift
base=$(CDPATH='' cd -- "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -pthread -static \
	"$base/tests/integration/desktop.c" -o desktop
mkdir -p root/usr/share/craft64-test root/lib
printf overlay > root/lib/desktop-data
ln -s /lib/desktop-data root/usr/share/craft64-test/link
timeout 120 "$@" "$cli" --desktop --artifact-cache off --rootfs "$work/root" -- ./desktop overlay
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
