#!/bin/sh
set -eu
cli=$(realpath "${1:?launcher}")
shift
base=$(CDPATH='' cd -- "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Build minimal AArch64 guest that sets guest LD_* variables (mimicking ARM64 Steam)
# and execs a target binary or Steam compat tool script.
cat >"$work/guest_exec.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv) {
	const char *ld = getenv("TEST_GUEST_LD_LIBRARY_PATH");
	if (ld)
		setenv("LD_LIBRARY_PATH", ld, 1);
	const char *pl = getenv("TEST_GUEST_LD_PRELOAD");
	if (pl)
		setenv("LD_PRELOAD", pl, 1);
	if (argc < 2)
		return 2;
	execve(argv[1], argv + 1, environ);
	perror("execve");
	return 127;
}
EOF
"${AARCH64_CC:-aarch64-linux-gnu-gcc}" -O2 -Wall -Wextra -Werror -static \
	"$work/guest_exec.c" -o "$work/guest_exec"

# Create a fake ARM64 FEXInterpreter binary (copy of guest_exec so it is valid EM_AARCH64).
cp "$work/guest_exec" "$work/FEXInterpreter"
chmod 0755 "$work/FEXInterpreter"

# Create minimal EM_X86_64 and EM_386 ELF header fixtures (classified & forwarded, never executed directly).
python3 - "$work/game_x64" "$work/game_x86" <<'PY'
import struct, sys
hdr64 = bytearray(64)
hdr64[0:4] = b"\x7fELF"
hdr64[4] = 2 # ELFCLASS64
hdr64[5] = 1 # ELFDATA2LSB
hdr64[6] = 1 # EV_CURRENT
struct.pack_into("<HH", hdr64, 16, 2, 62) # ET_EXEC, EM_X86_64
with open(sys.argv[1], "wb") as f:
	f.write(hdr64)

hdr32 = bytearray(52)
hdr32[0:4] = b"\x7fELF"
hdr32[4] = 1 # ELFCLASS32
hdr32[5] = 1 # ELFDATA2LSB
hdr32[6] = 1 # EV_CURRENT
struct.pack_into("<HH", hdr32, 16, 2, 3) # ET_EXEC, EM_386
with open(sys.argv[2], "wb") as f:
	f.write(hdr32)
PY
chmod 0755 "$work/game_x64" "$work/game_x86"

mkdir -p "$work/arm64-rootfs" "$work/fex-mesa" "$work/steam-home"

# Create mock native runners (box64, box32, felix86) that print argv + sanitized env and exit 42.
cat >"$work/mock-box64" <<'EOF'
#!/bin/sh
printf 'RUNNER=box64\n'
printf 'ARG1=%s\n' "${1:-}"
printf 'ARG2=%s\n' "${2:-}"
printf 'LD_LIBRARY_PATH=%s\n' "${LD_LIBRARY_PATH:-}"
printf 'BOX64_LD_LIBRARY_PATH=%s\n' "${BOX64_LD_LIBRARY_PATH:-}"
printf 'LD_PRELOAD=%s\n' "${LD_PRELOAD:-}"
printf 'CRAFT64_ORIG_LD_PRELOAD=%s\n' "${CRAFT64_ORIG_LD_PRELOAD:-}"
printf 'SteamAppId=%s\n' "${SteamAppId:-}"
exit 42
EOF
chmod 0755 "$work/mock-box64"

cat >"$work/mock-box32" <<'EOF'
#!/bin/sh
printf 'RUNNER=box32\n'
printf 'ARG1=%s\n' "${1:-}"
printf 'ARG2=%s\n' "${2:-}"
printf 'LD_PRELOAD=%s\n' "${LD_PRELOAD:-}"
exit 43
EOF
chmod 0755 "$work/mock-box32"

cat >"$work/mock-felix86" <<'EOF'
#!/bin/sh
printf 'RUNNER=felix86\n'
printf 'ARG1=%s\n' "${1:-}"
printf 'ARG2=%s\n' "${2:-}"
printf 'LD_LIBRARY_PATH=%s\n' "${LD_LIBRARY_PATH:-}"
printf 'LD_PRELOAD=%s\n' "${LD_PRELOAD:-}"
printf 'CRAFT64_ORIG_LD_PRELOAD=%s\n' "${CRAFT64_ORIG_LD_PRELOAD:-}"
printf 'FELIX86_ROOTFS=%s\n' "${FELIX86_ROOTFS:-}"
printf 'GALLIUM_DRIVER=%s\n' "${GALLIUM_DRIVER:-}"
exit 42
EOF
chmod 0755 "$work/mock-felix86"

dirty_ld="$work/arm64-rootfs/usr/lib:/usr/lib/aarch64-linux-gnu:/opt/steam/steamrtarm64:/opt/game/lib64"
dirty_preload="/opt/steam/ubuntu12_64/gameoverlayrenderer.so"

# 1. Direct EM_X86_64 delegation to mock-box64 via --x86-64-runner.
set +e
out=$(TEST_GUEST_LD_LIBRARY_PATH="$dirty_ld" TEST_GUEST_LD_PRELOAD="$dirty_preload" SteamAppId=413150 \
	timeout 60 "$@" "$cli" --desktop --artifact-cache off \
	--rootfs "$work/arm64-rootfs" \
	--x86-64-runner "$work/mock-box64" \
	-- "$work/guest_exec" "$work/game_x64" --game-flag)
rc=$?
set -e
test "$rc" -eq 42
printf '%s\n' "$out" | grep -Fx "RUNNER=box64" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG1=$work/game_x64" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG2=--game-flag" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_LIBRARY_PATH=" >/dev/null
printf '%s\n' "$out" | grep -Fx "BOX64_LD_LIBRARY_PATH=/opt/game/lib64" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_PRELOAD=" >/dev/null
printf '%s\n' "$out" | grep -Fx "CRAFT64_ORIG_LD_PRELOAD=$dirty_preload" >/dev/null
printf '%s\n' "$out" | grep -Fx "SteamAppId=413150" >/dev/null

# 2. Direct EM_386 delegation to mock-box32 via --i386-runner.
set +e
out=$(TEST_GUEST_LD_PRELOAD="$dirty_preload" \
	timeout 60 "$@" "$cli" --desktop --artifact-cache off \
	--rootfs "$work/arm64-rootfs" \
	--i386-runner "$work/mock-box32" \
	-- "$work/guest_exec" "$work/game_x86" --legacy32)
rc=$?
set -e
test "$rc" -eq 43
printf '%s\n' "$out" | grep -Fx "RUNNER=box32" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG1=$work/game_x86" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG2=--legacy32" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_PRELOAD=" >/dev/null

# 3. Transparent FEXInterpreter redirection to mock-felix86 via --replace-fex.
set +e
out=$(TEST_GUEST_LD_LIBRARY_PATH="$dirty_ld" TEST_GUEST_LD_PRELOAD="$dirty_preload" FEX_ROOTFS="$work/fex-mesa" \
	timeout 60 "$@" "$cli" --desktop --artifact-cache off \
	--rootfs "$work/arm64-rootfs" \
	--x86-64-runner "$work/mock-felix86" \
	--replace-fex \
	-- "$work/guest_exec" "$work/FEXInterpreter" "$work/game_x64" --via-fex)
rc=$?
set -e
test "$rc" -eq 42
printf '%s\n' "$out" | grep -Fx "RUNNER=felix86" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG1=$work/game_x64" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG2=--via-fex" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_LIBRARY_PATH=/opt/game/lib64" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_PRELOAD=" >/dev/null
printf '%s\n' "$out" | grep -Fx "FELIX86_ROOTFS=$work/fex-mesa" >/dev/null

# 3b. Transparent FEXInterpreter redirection to mock-box64 targeting a #! script wraps via BOX64_BASH.
mkdir -p "$work/fex-mesa/usr/bin"
printf '#!/bin/sh\nexit 0\n' >"$work/fex-mesa/usr/bin/bash"
chmod +x "$work/fex-mesa/usr/bin/bash"
printf '#!/bin/sh\nexec ./game "$@"\n' >"$work/slr_entry"
chmod +x "$work/slr_entry"
set +e
out=$(FEX_ROOTFS="$work/fex-mesa" \
	timeout 60 "$@" "$cli" --desktop --artifact-cache off \
	--rootfs "$work/arm64-rootfs" \
	--x86-64-runner "$work/mock-box64" \
	--replace-fex \
	-- "$work/guest_exec" "$work/FEXInterpreter" "$work/slr_entry" --verb=run)
rc=$?
set -e
test "$rc" -eq 42
printf '%s\n' "$out" | grep -Fx "RUNNER=box64" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG1=$work/fex-mesa/usr/bin/bash" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG2=$work/slr_entry" >/dev/null

# 4. Steam custom compatibility tool (tools/desktop/craft64-steam-compat) end-to-end.
compat="$base/tools/desktop/craft64-steam-compat"
"$compat" install --runner "$work/mock-felix86" --rootfs "$work/fex-mesa" --gpu sw \
	--steam-home "$work/steam-home" >/dev/null
"$compat" install --runner "$work/mock-box64" --gpu native \
	--steam-home "$work/steam-home" >/dev/null

fdir="$work/steam-home/compatibilitytools.d/CRaft64-felix86"
bdir="$work/steam-home/compatibilitytools.d/CRaft64-Box64"
test -f "$fdir/compatibilitytool.vdf"
test -f "$fdir/toolmanifest.vdf"
test -x "$fdir/launch.sh"
test -f "$bdir/compatibilitytool.vdf"
test -x "$bdir/launch.sh"
test "$("$fdir/launch.sh" getcompatpath /tmp/foo)" = "/tmp/foo"
test "$("$fdir/launch.sh" getnativepath /tmp/bar)" = "/tmp/bar"

set +e
out=$(CRAFT64_ROOTFS="$work/arm64-rootfs" LD_LIBRARY_PATH="$dirty_ld" \
	"$fdir/launch.sh" waitforexitandrun "$work/game_x64" --from-steam)
rc=$?
set -e
test "$rc" -eq 42
printf '%s\n' "$out" | grep -Fx "RUNNER=felix86" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG1=$work/game_x64" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG2=--from-steam" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_LIBRARY_PATH=/opt/game/lib64" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_PRELOAD=" >/dev/null
printf '%s\n' "$out" | grep -Fx "FELIX86_ROOTFS=$work/fex-mesa" >/dev/null
printf '%s\n' "$out" | grep -Fx "GALLIUM_DRIVER=llvmpipe" >/dev/null

set +e
out=$(CRAFT64_ROOTFS="$work/arm64-rootfs" LD_LIBRARY_PATH="$dirty_ld" \
	SteamAppId=413150 "$bdir/launch.sh" run "$work/game_x64" --box-steam)
rc=$?
set -e
test "$rc" -eq 42
printf '%s\n' "$out" | grep -Fx "RUNNER=box64" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG1=$work/game_x64" >/dev/null
printf '%s\n' "$out" | grep -Fx "ARG2=--box-steam" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_LIBRARY_PATH=" >/dev/null
printf '%s\n' "$out" | grep -F "/opt/game/lib64" >/dev/null
printf '%s\n' "$out" | grep -Fx "LD_PRELOAD=" >/dev/null
printf '%s\n' "$out" | grep -Fx "SteamAppId=413150" >/dev/null

# Also test dry-run mode (Vulkan/D-Bus/FNA3D sanitization + box64 shebang script) and config.vdf bind.
dry=$(VK_ICD_FILENAMES="/home/u/.local/share/Steam/steamrtarm64/vk_swiftshader_icd.json" \
	VK_INSTANCE_LAYERS="VK_LAYER_VALVE_rpo:VK_LAYER_VALVE_fdm_injection" \
	"$compat" run --dry-run --runner "$work/mock-felix86" --rootfs "$work/fex-mesa" --gpu virgl -- "$work/game_x64" --dry)
printf '%s\n' "$dry" | grep -Fx "gpu_mode=virgl" >/dev/null
printf '%s\n' "$dry" | grep -Fx "GALLIUM_DRIVER=virpipe" >/dev/null
printf '%s\n' "$dry" | grep -Fx "FELIX86_ROOTFS=$work/fex-mesa" >/dev/null
printf '%s\n' "$dry" | grep -Fx "VK_ICD_FILENAMES=" >/dev/null
printf '%s\n' "$dry" | grep -Fx "VK_INSTANCE_LAYERS=" >/dev/null
printf '%s\n' "$dry" | grep -Fx "DBUS_FATAL_WARNINGS=0" >/dev/null
printf '%s\n' "$dry" | grep -Fx "FNA3D_FORCE_DRIVER=OpenGL" >/dev/null
printf '%s\n' "$dry" | grep -Fx "SDL_GPU_DRIVER=opengl" >/dev/null

mkdir -p "$work/fex-mesa/usr/bin"
printf '#!/bin/sh\nexit 0\n' >"$work/fex-mesa/usr/bin/bash"
chmod +x "$work/fex-mesa/usr/bin/bash"
printf '#!/bin/bash\nexec ./Terraria.bin.x86_64 "$@"\n' >"$work/game_script.sh"
chmod +x "$work/game_script.sh"
dry_box=$("$compat" run --dry-run --runner "$work/mock-box64" --rootfs "$work/fex-mesa" --gpu virgl -- "$work/game_script.sh" --arg)
printf '%s\n' "$dry_box" | grep -F "$work/mock-box64 $work/fex-mesa/usr/bin/bash $work/game_script.sh --arg" >/dev/null

# Verify generated launch.sh is 100% self-contained (works without craft64-steam-compat in PATH).
"$compat" install --runner "$work/mock-box64" --rootfs "$work/fex-mesa" --gpu virgl --steam-home "$work/steam-home" >/dev/null
dry_self=$(PATH="/usr/bin:/bin" VK_ICD_FILENAMES="/home/u/.local/share/Steam/steamrtarm64/vk_swiftshader_icd.json" \
	VK_INSTANCE_LAYERS="VK_LAYER_VALVE_rpo" CRAFT64_COMPAT_DRY_RUN=1 \
	"$bdir/launch.sh" waitforexitandrun "$work/game_script.sh" --self)
printf '%s\n' "$dry_self" | grep -Fx "VK_ICD_FILENAMES=" >/dev/null
printf '%s\n' "$dry_self" | grep -Fx "VK_INSTANCE_LAYERS=" >/dev/null
printf '%s\n' "$dry_self" | grep -Fx "DBUS_FATAL_WARNINGS=0" >/dev/null
printf '%s\n' "$dry_self" | grep -Fx "FNA3D_FORCE_DRIVER=OpenGL" >/dev/null
printf '%s\n' "$dry_self" | grep -Fx "SDL_GPU_DRIVER=opengl" >/dev/null
printf '%s\n' "$dry_self" | grep -F "$work/mock-box64 $work/fex-mesa/usr/bin/bash $work/game_script.sh --self" >/dev/null

mkdir -p "$work/steam-home/config"
cat >"$work/steam-home/config/config.vdf" <<'EOF'
"InstallConfigStore"
{
	"Software"
	{
		"Valve"
		{
			"Steam"
			{
				"AutoUpdateWindowEnabled"		"0"
			}
		}
	}
}
EOF
"$compat" bind --appid 413150 --tool CRaft64-Box64 --steam-home "$work/steam-home" >/dev/null
"$compat" bind --appid 105600 --tool CRaft64-felix86 --steam-home "$work/steam-home" >/dev/null
grep -F '"CompatToolMapping"' "$work/steam-home/config/config.vdf" >/dev/null
grep -F '"413150"' "$work/steam-home/config/config.vdf" >/dev/null
grep -F '"CRaft64-Box64"' "$work/steam-home/config/config.vdf" >/dev/null
grep -F '"105600"' "$work/steam-home/config/config.vdf" >/dev/null
grep -F '"CRaft64-felix86"' "$work/steam-home/config/config.vdf" >/dev/null

"$compat" uninstall --steam-home "$work/steam-home" >/dev/null
test ! -d "$fdir"
test ! -d "$bdir"

echo "Heterogeneous x86-64 runner dispatch and Steam compat tool tests passed"
