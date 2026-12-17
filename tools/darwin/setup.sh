#!/usr/bin/env bash
set -euo pipefail

# Provision Apple Silicon Darwin Mach-O probes/graphics and Homebrew macOS bottles
# locally or onto an RV64 host (RV64_HOST=<user@rv64-host>).
#
# Usage:
#   ./tools/darwin/setup.sh <env|homebrew|all> [options]
#   RV64_HOST=<user@rv64-host> ./tools/darwin/setup.sh <env|homebrew|all> [options]
#
# Subcommands:
#   env       Build & deploy arm64/arm64e/Universal/iOS Mach-O probe and graphics apps
#   homebrew  Provision unmodified upstream Homebrew/brew (arm64_sequoia bottles)
#   all       Run env followed by homebrew
#
# Homebrew options:
#   --prefix DIR   macOS Homebrew prefix (default: $HOME/.brew-macos)
#   --rootfs DIR   ARM64 desktop rootfs (default: $HOME/Applications/desktop-rootfs)
#   --bin-dir DIR  Host launcher bin dir (default: $HOME/.local/bin)
#   --no-test      Skip post-install smoke checks

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=tools/lib/common.sh
source "$ROOT/tools/lib/common.sh"

RV64_HOST="${RV64_HOST:-}"

usage() {
	sed -n '4,20p' "$0" | sed 's/^# \{0,1\}//'
}

cmd_env() {
	while [[ $# -gt 0 ]]; do
		case "$1" in
		-h|--help) usage; exit 0 ;;
		*) c64_die "env: unknown option: $1" ;;
		esac
	done

	local build_out="${DARWIN_APPS_BUILD:-$ROOT/build/darwin/apps}"
	c64_require_cmds clang ld64.lld
	mkdir -p "$build_out"

	build_macho() {
		local target=$1 arch=$2 plat=$3 ver=$4 src=$5 name=$6
		clang --target="$target" -O2 -ffreestanding -fno-builtin -fno-stack-protector \
			-c "$src" -o "$build_out/$name.o"
		ld64.lld -arch "$arch" -platform_version "$plat" "$ver" "$ver" -e __start \
			"$build_out/$name.o" -o "$build_out/$name"
	}

	build_macho arm64-apple-macos14  arm64  macos 14.0 "$ROOT/tools/darwin/apps/darwin_probe.c" macos-probe
	build_macho arm64e-apple-macos14 arm64e macos 14.0 "$ROOT/tools/darwin/apps/darwin_probe.c" macos-arm64e-probe
	build_macho arm64-apple-ios17    arm64  ios   17.0 "$ROOT/tools/darwin/apps/darwin_probe.c" ios-probe
	build_macho arm64e-apple-macos14 arm64e macos 14.0 "$ROOT/tools/darwin/apps/darwin_gfx.c"   macos-gfx

	if command -v llvm-lipo >/dev/null 2>&1; then
		printf '.globl __start\n__start:\n\tret\n' | \
			clang --target=x86_64-apple-macos14 -c -x assembler - -o "$build_out/x86-stub.o"
		ld64.lld -arch x86_64 -platform_version macos 14.0 14.0 -e __start \
			"$build_out/x86-stub.o" -o "$build_out/x86-stub"
		llvm-lipo -create "$build_out/x86-stub" "$build_out/macos-probe" -output "$build_out/universal-probe"
	else
		cp "$build_out/macos-probe" "$build_out/universal-probe"
	fi

	python3 -B "$ROOT/tools/lib/make_icon.py" --preset darwin-gfx --out "$build_out/craft64-darwin-gfx.png"

	install_env_script() {
		echo 'set -euo pipefail'
		c64_emit_desktop_helper
		cat <<'SH'
STAGE=$1
APP_DIR="$HOME/Applications/darwin"
BIN_DIR="$HOME/.local/bin"
mkdir -p "$APP_DIR" "$BIN_DIR"
for bin in macos-probe macos-arm64e-probe ios-probe universal-probe macos-gfx; do
	install -m 755 "$STAGE/$bin" "$APP_DIR/$bin"
done
rm -rf "$APP_DIR/bin" "$APP_DIR/run-darwin-probe.sh" "$APP_DIR/run-darwin-gfx.sh" \
	"$BIN_DIR/craft64-darwin-probe" "$BIN_DIR/craft64-darwin-gfx"
install_desktop_entry "craft64-darwin-gfx" "Darwin Graphics" "arm64e graphics showcase" \
	"$BIN_DIR/craft64 shell darwin --gui -- macos-gfx" "$STAGE/craft64-darwin-gfx.png" \
	"Graphics;" "Darwin-GFX.desktop"
echo "Installed Darwin Mach-O apps in $APP_DIR (run via: craft64 shell darwin)"
SH
	}

	if [[ -n "$RV64_HOST" ]]; then
		local remote_tmp
		remote_tmp="$(ssh -- "$RV64_HOST" mktemp -d /tmp/craft64-darwin-apps.XXXXXXXX)"
		scp -q "$build_out"/{macos-probe,macos-arm64e-probe,ios-probe,universal-probe,macos-gfx,craft64-darwin-gfx.png} "$RV64_HOST:$remote_tmp/"
		install_env_script | ssh -- "$RV64_HOST" "bash -s -- $(printf '%q' "$remote_tmp"); rm -rf -- $(printf '%q' "$remote_tmp")"
	else
		install_env_script | bash -s -- "$build_out"
	fi
}

cmd_homebrew() {
	local linux_cache="$ROOT/build/linux"
	local cli_overlay="$linux_cache/arm64-cli-overlay"
	local brew_src="$linux_cache/brew-repo"
	local ruby_dir="$linux_cache/portable-ruby"
	local rootfs="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"
	local prefix="${HOMEBREW_MACOS_PREFIX:-$HOME/.brew-macos}"
	local bin_dir="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
	local run_test=1
	local formulas=("figlet" "tree" "quickjs" "vitetris" "cmatrix" "tty-clock")

	while [[ $# -gt 0 ]]; do
		case "$1" in
		--prefix) prefix="$2"; shift 2 ;;
		--rootfs) rootfs="$2"; shift 2 ;;
		--bin-dir) bin_dir="$2"; shift 2 ;;
		--no-test) run_test=0; shift ;;
		-h|--help) usage; exit 0 ;;
		*) c64_die "homebrew: unknown option: $1" ;;
		esac
	done

	if [[ -x "$brew_src/bin/brew" && -d "$ruby_dir/portable-ruby" && -f "$cli_overlay/.overlay-v1.ok" ]]; then
		echo "[darwin-homebrew] using cached upstream Homebrew/brew + arm64 CLI overlay"
	else
		echo "[darwin-homebrew] seeding upstream Homebrew/brew cache via setup-homebrew-arm64.sh"
		RV64_HOST="" "$ROOT/tools/linux/setup-homebrew-arm64.sh" --no-test
	fi

	local icon_brew="$linux_cache/craft64-macos-homebrew.png"
	local icon_tetris="$linux_cache/craft64-macos-tetris.png"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset macos-homebrew --out "$icon_brew"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset macos-tetris --out "$icon_tetris"

	install_brew_script() {
		echo 'set -euo pipefail'
		c64_emit_desktop_helper
		cat <<'SH'
PREFIX=$1 BIN_DIR=$2 ICON_BREW=$3 ICON_TETRIS=$4
mkdir -p "$PREFIX/Cellar" "$PREFIX/Caskroom" "$PREFIX/shims" "$PREFIX/libexec" "$BIN_DIR"
ln -sfn "$PREFIX/libexec/brew-driver" "$PREFIX/shims/brew"
rm -f "$BIN_DIR"/craft64-macos-* "$PREFIX/libexec/brew-run" \
	"$PREFIX/demo-macos-homebrew.sh" "$PREFIX/launch-macos-homebrew-desktop.sh" "$PREFIX/launch-macos-tetris-desktop.sh"
install_desktop_entry "craft64-macos-homebrew" "Homebrew macOS" \
	"Homebrew package manager for Apple Silicon (arm64_sequoia)" \
	"$BIN_DIR/craft64 shell darwin --prefix $PREFIX --terminal" "$ICON_BREW" \
	"System;TerminalEmulator;" "macOS-Homebrew.desktop"
install_desktop_entry "craft64-macos-tetris" "Tetris" \
	"Interactive color Tetris (macOS arm64)" \
	"$BIN_DIR/craft64 shell darwin --prefix $PREFIX --terminal -- tetris" "$ICON_TETRIS" \
	"Game;" "Tetris.desktop"
echo "[darwin-homebrew] installed macOS Homebrew in $PREFIX (enter via: craft64 shell darwin)"
SH
	}

	seed_formulae_script() {
		cat <<'SH'
set -euo pipefail
PREFIX=$1 BIN_DIR=$2 RUN_TEST=$3
shift 3
export PATH="$BIN_DIR:$PATH"
missing=()
for pkg in "$@"; do
	[[ -d "$PREFIX/Cellar/$pkg" ]] || missing+=("$pkg")
done
if [[ "${#missing[@]}" -gt 0 ]]; then
	echo "[darwin-homebrew] installing unmodified macOS arm64_sequoia bottles via upstream brew: ${missing[*]}"
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$PREFIX/libexec/brew-driver" install "${missing[@]}"
else
	echo "[darwin-homebrew] showcase formulae already installed in $PREFIX/Cellar"
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$PREFIX/libexec/brew-driver" link --overwrite "$@" >/dev/null 2>&1 || true
fi
if [[ "$RUN_TEST" -eq 1 ]]; then
	craft64 shell darwin --prefix "$PREFIX" -- brew --version
	craft64 shell darwin --prefix "$PREFIX" -- brew list --formula
	craft64 shell darwin --prefix "$PREFIX" -- figlet "CRaft64"
	craft64 shell darwin --prefix "$PREFIX" -- tree -L 1 "$PREFIX/Cellar"
	craft64 shell darwin --prefix "$PREFIX" -- qjs -e 'console.log("qjs-ok", 6 * 7, Math.sqrt(144))'
fi
SH
	}

	if [[ -n "$RV64_HOST" ]]; then
		echo "[darwin-homebrew] deploying unmodified upstream Homebrew/brew to $RV64_HOST"
		ssh -- "$RV64_HOST" 'mkdir -p "$HOME/.brew-macos/Library/Homebrew/vendor" "$HOME/.brew-macos/libexec" "$HOME/Applications/desktop-rootfs" "$HOME/Applications/icons" "$HOME/.local/bin"'
		if ! ssh -- "$RV64_HOST" '[[ -x "$HOME/Applications/desktop-rootfs/usr/bin/git" && -x "$HOME/Applications/desktop-rootfs/usr/bin/curl" ]]'; then
			tar -C "$cli_overlay" --exclude=.overlay-v1.ok -czf - . | \
				ssh -- "$RV64_HOST" 'tar -C "$HOME/Applications/desktop-rootfs" -xzf - --keep-directory-symlink'
		fi
		if ! ssh -- "$RV64_HOST" '[[ -x "$HOME/.brew-macos/bin/brew" ]]'; then
			tar -C "$brew_src" -czf - . | ssh -- "$RV64_HOST" 'tar -C "$HOME/.brew-macos" -xzf -'
		fi
		if ! ssh -- "$RV64_HOST" '[[ -d "$HOME/.brew-macos/Library/Homebrew/vendor/portable-ruby/current" ]]'; then
			tar -C "$ruby_dir" -czf - portable-ruby | ssh -- "$RV64_HOST" 'tar -C "$HOME/.brew-macos/Library/Homebrew/vendor" -xzf -'
		fi
		scp -q "$ROOT/tools/darwin/craft64-macos-brew" "$RV64_HOST:.brew-macos/libexec/brew-driver"
		scp -q "$icon_brew" "$icon_tetris" "$RV64_HOST:Applications/icons/"
		ssh -- "$RV64_HOST" 'chmod 755 "$HOME/.brew-macos/libexec/brew-driver"'
		install_brew_script | ssh -- "$RV64_HOST" \
			'bash -s -- "$HOME/.brew-macos" "$HOME/.local/bin" "$HOME/Applications/icons/craft64-macos-homebrew.png" "$HOME/Applications/icons/craft64-macos-tetris.png"'
		seed_formulae_script | ssh -- "$RV64_HOST" 'bash -s -- "$HOME/.brew-macos" "$HOME/.local/bin" "'"$run_test"'" '"${formulas[*]}"
	else
		mkdir -p "$rootfs" "$prefix/Library/Homebrew/vendor" "$prefix/libexec" "$bin_dir"
		if [[ ! -x "$rootfs/usr/bin/git" || ! -x "$rootfs/usr/bin/curl" ]]; then
			tar -C "$cli_overlay" --exclude=.overlay-v1.ok -cf - . | tar -C "$rootfs" -xf - --keep-directory-symlink
		fi
		[[ -x "$prefix/bin/brew" ]] || cp -a "$brew_src/." "$prefix/"
		[[ -d "$prefix/Library/Homebrew/vendor/portable-ruby/current" ]] || cp -a "$ruby_dir/portable-ruby" "$prefix/Library/Homebrew/vendor/"
		install -m 755 "$ROOT/tools/darwin/craft64-macos-brew" "$prefix/libexec/brew-driver"
		install_brew_script | bash -s -- "$prefix" "$bin_dir" "$icon_brew" "$icon_tetris"
		CRAFT64_BIN="${CRAFT64_BIN:-$ROOT/build/host/craft64}" \
			seed_formulae_script | bash -s -- "$prefix" "$bin_dir" "$run_test" "${formulas[@]}"
	fi
	echo "[darwin-homebrew] done"
}

cmd="${1:-}"
[[ $# -gt 0 ]] && shift
case "$cmd" in
	env) cmd_env "$@" ;;
	homebrew) cmd_homebrew "$@" ;;
	all) cmd_env; cmd_homebrew "$@" ;;
	-h|--help|"") usage; [[ -n "$cmd" ]] && exit 0 || exit 2 ;;
	*) c64_die "unknown command: $cmd (use env|homebrew|all)" ;;
esac
