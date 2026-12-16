#!/usr/bin/env bash
# Run from any directory. STATIC_JOBS bounds concurrent compiler processes.
set -euo pipefail
cd "$(dirname "$0")/../.."
export LC_ALL=C

common=(-std=c23 -D_POSIX_C_SOURCE=200809L -DC64_ENABLE_GRAPHICS=1 -DC64_ENABLE_DARWIN=1
	-Iinclude -Isrc -fno-common)

analyze_unit() {
	local file=$1 object=$2 callback=
	shift 2
	case $file in
		src/isa/aarch64/exec/fp.c) set -- "$@" -fno-fast-math -frounding-math -ffp-contract=off ;;
		src/os/linux/desktop/signal.c) callback=host_async_signal ;;
		src/os/linux/desktop/thread.c) callback=interrupt_wait ;;
		src/runtime/jit/fault_signal.c)
			if [[ $("$1" -dumpmachine) == riscv64*linux* ]]; then
				callback=handler
			fi
			;;
	esac
	if [[ -z $callback ]]; then
		"$@" -c "$file" -o "$object"
		return
	fi

	# GCC recognizes signal(), but can miss callbacks stored in sa_sigaction.
	# Give it a registration in the same translation unit, with unknown signal
	# data. These analysis-only objects are never linked into the runtime.
	"$@" -include "$file" -x c -c -o "$object" - <<EOF
#include <ucontext.h>
extern siginfo_t qa_info;
extern ucontext_t qa_context;
static void qa_handler(int sig) { $callback(sig, &qa_info, &qa_context); }
void qa_register(void) { signal(SIGUSR1, qa_handler); }
EOF
}

check_unit() {
	local dir=$1 file=$2 base=$1/${2%.c}
	shift 2
	mkdir -p "${base%/*}"
	if [[ $dir == build/tidy ]]; then
		"$@" "$file" >"$base.log" 2>&1
	else
		analyze_unit "$file" "$base.o" "$@" >"$base.log" 2>&1
	fi
}
export -f check_unit analyze_unit

# Keep diagnostic paths intact even when jobs finish out of order. Only
# merge logs from this source list, so deleted files leave no findings.
check_batch() {
	local dir=$1 tool=$2 file result=0
	local -a logs=()
	shift 2
	printf '%s\0' "$@" | xargs -0 -P "$jobs" -I{} bash -euc 'check_unit "$@"' \
		_ "$dir" '{}' "$tool" "${args[@]}" || result=1
	for file in "$@"; do logs+=("$dir/${file%.c}.log"); done
	printf '=== %s (%s) ===\n' "$dir" "$tool"
	cat "${logs[@]}" || return 1
	return "$result"
}

compile_database() {
	python3 -B - "${common[@]}" -- "$@" <<'PY'
import json
import os
import platform
import sys
from pathlib import Path

split = sys.argv.index("--")
flags = sys.argv[1:split]
sysroot = Path(os.environ.get("QEMU_LD_PREFIX", "/usr/riscv64-linux-gnu"))
commands = []
for file in sys.argv[split + 1:]:
	args = ["clang", *flags]
	if file == "src/isa/aarch64/exec/fp.c":
		args += ["-fno-fast-math", "-frounding-math", "-ffp-contract=off"]
	if file == "src/runtime/jit/fault_signal.c" and platform.machine() != "riscv64":
		if (sysroot / "include/ucontext.h").exists():
			args += ["--target=riscv64-linux-gnu", f"--sysroot={sysroot}"]
		else:
			print("tidy: no RV64 Linux headers, checking the host fault-handler stub", file=sys.stderr)
	commands.append({"directory": os.getcwd(), "file": file, "arguments": [*args, "-c", file]})
Path("build/tidy/compile_commands.json").write_text(json.dumps(commands, indent=2) + "\n")
PY
}

rv64_analyzer() {
	local cc
	for cc in "${RV64_CC:-riscv64-linux-gnu-gcc}" riscv64-linux-gnu-gcc-{16,15,14}; do
		if [[ $("$cc" -dumpmachine 2>/dev/null) == riscv64*linux* ]] &&
			"$cc" -std=c23 -x c -fsyntax-only /dev/null >/dev/null 2>&1; then
			echo "$cc"
			return 0
		fi
	done
	return 1
}

check_c() {
	local mode=$1 dir=build/$1 jobs tool file cross status=0
	local -a native=() priority=() other=() sources args
	jobs=$(nproc)
	if (( jobs > 12 )); then jobs=12; fi
	jobs=${STATIC_JOBS:-$jobs}
	if [[ ! $jobs =~ ^[1-9][0-9]*$ ]]; then
		echo "STATIC_JOBS must be a positive integer" >&2
		return 2
	fi
	if [[ $mode == analyzer ]]; then
		tool=${ANALYZER_CC:-gcc-16}
		args=("${common[@]}" -O0 -fanalyzer -fdiagnostics-color=never
			-Wanalyzer-unsafe-call-within-signal-handler -Wanalyzer-use-after-free
			-Wanalyzer-fd-leak -Wanalyzer-null-dereference -Wanalyzer-malloc-leak)
		if [[ ${ANALYZER_WERROR:-0} == 1 ]]; then args+=(-Werror); fi
	else
		tool=${CLANG_TIDY:-clang-tidy}
		args=(--quiet -p "$dir")
	fi
	if ! command -v "$tool" >/dev/null; then
		echo "$mode: $tool is required" >&2
		return 1
	fi
	mkdir -p "$dir"
	while IFS= read -r -d '' file; do
		case $file in
			src/runtime/jit/fault_signal.c) native=("$file" "${native[@]}") ;;
			src/runtime/jit/*|src/core/host/linux/*) native+=("$file") ;;
			src/os/linux/*|src/compile/cache/*|src/core/*) priority+=("$file") ;;
			*) other+=("$file") ;;
		esac
	done < <(find src -type f -name '*.c' -print0 | sort -z)
	sources=("${native[@]}" "${priority[@]}" "${other[@]}")
	if (( ! ${#sources[@]} )); then
		echo "$mode: no C sources found under src/" >&2
		return 1
	fi
	printf '%s: checking %s C sources with %s (%s jobs)\n' "$mode" "${#sources[@]}" "$tool" "$jobs"

	local report="$dir/diagnostics.log"
	: >"$report"
	if [[ $mode == tidy ]]; then
		compile_database "${sources[@]}"
	elif [[ $("$tool" -dumpmachine) != riscv64*linux* && ${#native[@]} -gt 0 ]]; then
		# A host-only pass sees stubs for the native JIT and fault handler.
		if cross=$(rv64_analyzer); then
			echo "analyzer: checking ${#native[@]} RV64 JIT and host files including the fault handler with $cross"
			check_batch "$dir/rv64" "$cross" "${native[@]}" >>"$report" || status=1
		else
			echo "analyzer: set RV64_CC to a C23 RV64 Linux GCC to cover the native fault handler" >&2
		fi
	fi
	check_batch "$dir" "$tool" "${sources[@]}" >>"$report" || status=1
	awk -v root="$PWD/" -v mode="$mode" -v report="$report" '
		/: (warning|error|fatal error):/ {
			if (index($0, root) == 1) $0 = substr($0, length(root) + 1)
			sub(/^\.\//, "")
			if (!seen[$0]++) { print; count++ }
		}
		END { printf "%s: %d distinct diagnostics, full report in %s\n", mode, count, report }
	' "$report"
	if (( status )); then echo "$mode: one or more checks failed" >&2; fi
	return "$status"
}

python_fallback() {
	PYTHONPYCACHEPREFIX="$PWD/build/script-lint" python3 -B -m py_compile "$@" || return 1
	python3 -B - "$@" <<'PY'
import ast
import sys
from pathlib import Path

failed = False
for file in sys.argv[1:]:
	for node in ast.walk(ast.parse(Path(file).read_bytes(), filename=file)):
		if isinstance(node, ast.ExceptHandler) and node.type is None:
			message = "bare except"
		elif isinstance(node, ast.Assert) and isinstance(node.test, ast.Tuple) and node.test.elts:
			message = "assertion on a non-empty tuple always succeeds"
		elif isinstance(node, ast.arguments):
			for arg in [*node.defaults, *node.kw_defaults]:
				if isinstance(arg, (ast.Dict, ast.List, ast.Set)):
					print(f"{file}:{arg.lineno}: mutable default argument")
					failed = True
			continue
		else:
			continue
		print(f"{file}:{node.lineno}: {message}")
		failed = True
sys.exit(failed)
PY
}

script_lint() {
	local file status=0
	local -a shell_files=() python_files=()
	while IFS= read -r -d '' file; do
		case $file in
			*.sh) shell_files+=("$file") ;;
			*.py) python_files+=("$file") ;;
			./tools/*)
				if [[ $(head -n 1 "$file") =~ ^#!.*[/[:space:]](ba|da|k|a)?sh([[:space:]]|$) ]]; then
					shell_files+=("$file")
				fi
				;;
		esac
	done < <(find . \( -name .git -o -name .venv -o -path ./build -o -path ./third_party -o -name '*.agent' \) -prune -o \
		-type f \( -name '*.sh' -o -name '*.py' -o \( -path './tools/*' -executable \) \) -print0 | sort -z)
	if command -v shellcheck >/dev/null; then
		echo "script-lint: ShellCheck on ${#shell_files[@]} scripts"
		shellcheck -S warning -f gcc "${shell_files[@]}" || status=1
	else
		echo "script-lint: skipping shell checks, install shellcheck to enable them" >&2
	fi
	if command -v ruff >/dev/null; then
		echo "script-lint: Ruff on ${#python_files[@]} scripts"
		ruff check --no-cache --no-fix --select E4,E7,E9,F,B --output-format concise "${python_files[@]}" || status=1
	else
		echo "script-lint: install ruff for full lint, using py_compile and AST checks on ${#python_files[@]} scripts"
		python_fallback "${python_files[@]}" || status=1
	fi
	return "$status"
}

case ${1:-} in
	analyzer|tidy) check_c "$1" ;;
	script-lint) script_lint ;;
	*) echo "Usage: $0 {analyzer|tidy|script-lint}" >&2; exit 2 ;;
esac
