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
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -static \
	"$base/tests/integration/desktop_clone.c" -o desktop_clone
for mode in fork clone clone-fs vfork-fs; do
	rc=0
	timeout 60 "$@" "$cli" --desktop --artifact-cache off -- ./desktop_clone "$mode" || rc=$?
	# QEMU linux-user rejects some process clone flags. Native runs must pass.
	case "$mode:$rc:${1-}" in
		*:0:*) ;;
		clone:77:*qemu-riscv64*|*-fs:77:*qemu-riscv64*) echo "QEMU rejected $mode (EINVAL)" ;;
		*) exit "$rc" ;;
	esac
done
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -pthread -static \
	"$base/tests/integration/desktop_rseq.c" -o desktop_rseq
timeout 60 "$@" "$cli" --desktop --artifact-cache off --max-instructions 16777216 -- ./desktop_rseq slice
timeout 60 "$@" "$cli" --desktop --artifact-cache off -- ./desktop_rseq signal
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -pthread -static \
	"$base/tests/integration/desktop_abi.c" -o desktop_abi
ln -s desktop_abi abi-link
timeout 30 "$@" "$cli" --desktop --artifact-cache off -- ./abi-link check-execfn ./abi-link ./abi-link
timeout 30 "$@" "$cli" --desktop --artifact-cache off --argv0 alternate -- ./abi-link check-execfn ./abi-link alternate
mkdir -p root/usr/share/craft64-test root/lib
printf overlay > root/lib/desktop-data
ln -s /lib/desktop-data root/usr/share/craft64-test/link
timeout 120 "$@" "$cli" --desktop --loader-timing --artifact-cache off --rootfs "$work/root" \
	-- ./desktop overlay 2>"$work/timing" || { cat "$work/timing" >&2; exit 1; }
timeout 120 "$@" "$cli" --desktop --artifact-cache off -- ./desktop_abi
cc=${AARCH64_CC:-aarch64-linux-gnu-gcc}
"$cc" -O2 -Wall -Wextra -Werror -pthread -fno-builtin-malloc -fno-builtin-free \
	"$base/tests/integration/desktop_vfork.c" -o desktop_vfork
mkdir -p root/lib/aarch64-linux-gnu
for lib in ld-linux-aarch64.so.1 libc.so.6 libpthread.so.0; do
	cp "$("$cc" -print-file-name="$lib")" "root/lib/$lib"
	ln -s "../$lib" "root/lib/aarch64-linux-gnu/$lib"
done
ln -s lib root/lib64
for mode in fork vfork futex exec; do
	timeout 60 "$@" "$cli" --desktop --artifact-cache off --rootfs "$work/root" -- ./desktop_vfork "$mode"
done
CRAFT64_HWCAP_SVE=1 timeout 60 "$@" "$cli" --desktop --artifact-cache off -- ./desktop_abi check-sve-sigframe
CRAFT64_HWCAP_BASELINE=1 timeout 60 "$@" "$cli" --desktop --artifact-cache off -- ./desktop_abi check-baseline-caps
CRAFT64_VA_LIMIT=4t timeout 60 "$@" "$cli" --desktop --artifact-cache off -- ./desktop_abi check-va-limit
grep -Eq 'desktop_fork=[0-9]+ gate_ns=[0-9]+ .*copied_bytes=[0-9]+ remaps=[0-9]+ .*child_ready_ns=[0-9]+' "$work/timing"
grep -Eq 'desktop_exec=[0-9]+ (fallback=[a-z_]+|image_ns=[0-9]+ .*exec_ready_ns=[0-9]+)' "$work/timing"
grep -Eq 'desktop_memory=[0-9]+ active_jits=[0-9]+ active_jit_bytes=[0-9]+ idle_jits=[0-9]+ idle_jit_bytes=[0-9]+ arena_pool=[0-9]+ arena_pool_bytes=[0-9]+ memo_entries=[0-9]+ memo_bytes=[0-9]+' "$work/timing"
if [ "${CRAFT64_ENGINE:-}" = jit ]; then
	grep -Eq 'desktop_child=[0-9]+ compile_requests=[0-9]+ pack_hits=[0-9]+ reactivated=[0-9]+ cold=[0-9]+ source=[0-9]+ epoch=[0-9]+ exec_dispatch_ns=[0-9]+' "$work/timing"
fi
sh "$base/tests/integration/x86-dispatch.sh" "$cli" "$@"
cat >"$work/envcheck.c" <<'EOF'
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv) {
	if (argc == 2 && !strcmp(argv[1], "exec-appimg")) {
		char *a[] = {"./appimg", "appimg", NULL};
		execv("./appimg", a);
		return 99;
	}
	if (argc == 2 && !strcmp(argv[1], "exec-chromium-util")) {
		char *a[] = {"./envcheck", "--type=utility", "--no-sandbox", NULL};
		execv("./envcheck", a);
		return 98;
	}
	if (argc == 2 && !strcmp(argv[1], "exec-chromium-gpu-sw")) {
		char *a[] = {"./envcheck", "--type=gpu-process", "--no-sandbox", "--disable-gpu", NULL};
		execv("./envcheck", a);
		return 97;
	}
	if (argc >= 3 && !strcmp(argv[1], "--type=utility")) {
		for (int i = 2; i < argc; ++i)
			if (!strcmp(argv[i], "--disable-seccomp-filter-sandbox"))
				return 0;
		return 19;
	}
	if (argc >= 3 && !strcmp(argv[1], "--type=gpu-process")) {
		int has_seccomp = 0, has_gpu_sb = 0;
		for (int i = 2; i < argc; ++i) {
			if (!strcmp(argv[i], "--disable-seccomp-filter-sandbox"))
				has_seccomp = 1;
			if (!strcmp(argv[i], "--disable-gpu-sandbox"))
				has_gpu_sb = 1;
		}
		return (has_seccomp && has_gpu_sb) ? 0 : 20;
	}
	if (argc == 2 && !strcmp(argv[1], "kill-all-eperm")) {
		errno = 0;
		return (kill(-1, SIGUSR1) == -1 && errno == EPERM) ? 0 : 22;
	}
	if (argc == 3 && !strcmp(argv[1], "no-foreign-elf")) {
		int fd = open(argv[2], O_RDONLY);
		if (fd >= 0) {
			close(fd);
			return 17;
		}
		return errno == ENOENT ? 0 : 18;
	}
	const char *gdk = getenv("GDK_BACKEND");
	const char *wl = getenv("WAYLAND_DISPLAY");
	const char *sdl = getenv("SDL_VIDEODRIVER");
	const char *sdl3 = getenv("SDL_VIDEO_DRIVER");
	const char *kopper = getenv("LIBGL_KOPPER_DISABLE");
	const char *qtw = getenv("QTWEBENGINE_DISABLE_SANDBOX");
	const char *els = getenv("ELECTRON_DISABLE_SANDBOX");
	const char *ai = getenv("APPIMAGE_EXTRACT_AND_RUN");
	if (argc == 2 && !strcmp(argv[1], "x11"))
		return (gdk && !strcmp(gdk, "x11") && !wl &&
				sdl && !strcmp(sdl, "x11") && sdl3 && !strcmp(sdl3, "x11") &&
				kopper && !strcmp(kopper, "1") &&
				qtw && !strcmp(qtw, "1") && els && !strcmp(els, "1")) ? 0 : 11;
	if (argc == 2 && !strcmp(argv[1], "sb-override"))
		return (qtw && !strcmp(qtw, "0") && els && !strcmp(els, "0")) ? 0 : 21;
	if (argc == 2 && !strcmp(argv[1], "wayland"))
		return (wl && !strcmp(wl, "wayland-0")) ? 0 : 12;
	if (argc == 2 && !strcmp(argv[1], "appimg"))
		return (ai && !strcmp(ai, "1")) ? 0 : 13;
	if (argc == 2 && !strcmp(argv[1], "appimg-off"))
		return (ai && !strcmp(ai, "0")) ? 0 : 14;
	if (argc == 2 && !strcmp(argv[1], "tbi0")) {
		volatile unsigned long buf[4] = {0, 0, 0, 0};
		unsigned long raw = (unsigned long)&buf[2];
		unsigned long tagged = raw | (0x02UL << 56);
		unsigned long out = 0;
		__asm__ volatile(
			"mov x8, #0x5a5a\n\t"
			"stur x8, [%1, #-16]\n\t"
			"ldur %0, [%1, #-16]\n\t"
			: "=r"(out)
			: "r"(tagged)
			: "x8", "memory");
		return (out == 0x5a5aUL && buf[0] == 0x5a5aUL) ? 0 : 16;
	}
	return 15;
}
EOF
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -static \
	"$work/envcheck.c" -o "$work/envcheck"
cp "$work/envcheck" "$work/appimg"
perl -e 'open my $f, "+<", $ARGV[0] or die $!; seek $f, 8, 0; print $f "AI\x02"; close $f' "$work/appimg"
chmod +x "$work/appimg"
timeout 30 env -u GDK_BACKEND -u CRAFT64_WAYLAND -u QT_QPA_PLATFORM -u LIBGL_KOPPER_DISABLE \
	-u QTWEBENGINE_DISABLE_SANDBOX -u ELECTRON_DISABLE_SANDBOX \
	DISPLAY=:99 WAYLAND_DISPLAY=wayland-0 XDG_SESSION_TYPE=wayland \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_DRIVER=wayland CRAFT64_GRAPHICS_THUNKS=0 \
	"$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" x11
timeout 30 env QTWEBENGINE_DISABLE_SANDBOX=0 ELECTRON_DISABLE_SANDBOX=0 \
	"$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" sb-override
timeout 30 "$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" exec-chromium-util
timeout 30 "$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" exec-chromium-gpu-sw
timeout 30 "$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" kill-all-eperm
timeout 30 env -u GDK_BACKEND -u QT_QPA_PLATFORM CRAFT64_WAYLAND=1 \
	DISPLAY=:99 WAYLAND_DISPLAY=wayland-0 \
	"$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" wayland
timeout 30 env -u APPIMAGE_EXTRACT_AND_RUN \
	"$@" "$cli" --desktop --artifact-cache off -- "$work/appimg" appimg
timeout 30 env APPIMAGE_EXTRACT_AND_RUN=0 \
	"$@" "$cli" --desktop --artifact-cache off -- "$work/appimg" appimg-off
timeout 30 env -u APPIMAGE_EXTRACT_AND_RUN \
	"$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" exec-appimg
timeout 30 "$@" "$cli" --desktop --artifact-cache off -- "$work/envcheck" tbi0
for host_so in /lib/x86_64-linux-gnu/libc.so.6 /lib/riscv64-linux-gnu/libc.so.6 /usr/lib/libc.so.6; do
	if [ -f "$host_so" ]; then
		timeout 30 "$@" "$cli" --desktop --artifact-cache off --rootfs "$work/root" -- \
			"$work/envcheck" no-foreign-elf "$host_so"
		break
	fi
done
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
