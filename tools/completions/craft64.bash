# Bash completion for craft64, craft64-app, craft64-shell and craft64-binfmt.
# Reads apps.tsv and runtime instance ledgers directly in pure shell (no Python).

_craft64_tsv_path() {
	printf '%s/craft64/apps.tsv\n' "${XDG_CACHE_HOME:-$HOME/.cache}"
}

_craft64_runtime_apps_dir() {
	if [ -n "${XDG_RUNTIME_DIR:-}" ]; then
		printf '%s/craft64/apps\n' "$XDG_RUNTIME_DIR"
	else
		printf '/tmp/craft64-%s/apps\n' "${UID:-$(id -u)}"
	fi
}

_craft64_app_ids() {
	local tsv
	tsv="$(_craft64_tsv_path)"
	if [ -r "$tsv" ]; then
		awk -F'\t' 'NF >= 1 && $1 != "" { print $1 }' "$tsv"
	fi
}

_craft64_app_components() {
	local app_id="$1"
	local tsv
	tsv="$(_craft64_tsv_path)"
	if [ -r "$tsv" ] && [ -n "$app_id" ]; then
		awk -F'\t' -v id="$app_id" '$1 == id && NF >= 4 && $4 != "" { gsub(/,/, "\n", $4); print $4 }' "$tsv"
	fi
}

_craft64_active_apps() {
	local rdir d
	rdir="$(_craft64_runtime_apps_dir)"
	if [ -d "$rdir" ]; then
		for d in "$rdir"/*; do
			[ -d "$d" ] || continue
			if compgen -G "$d/*.json" >/dev/null 2>&1; then
				printf '%s\n' "${d##*/}"
			fi
		done
	fi
}

_craft64_app_instances() {
	local app_id="$1"
	local rdir f base
	rdir="$(_craft64_runtime_apps_dir)/$app_id"
	if [ -d "$rdir" ]; then
		for f in "$rdir"/*.json; do
			[ -f "$f" ] || continue
			base="${f##*/}"
			printf '%s\n' "${base%.json}"
		done
	fi
}

_craft64_complete_app() {
	local cur="$1" prev="$2" offset="$3"
	local action="${COMP_WORDS[offset]:-}"
	local app_actions="validate register unregister install upgrade uninstall list info run status quit restart kill-active reindex"

	if [ "$COMP_CWORD" -eq "$offset" ]; then
		COMPREPLY=($(compgen -W "$app_actions" -- "$cur"))
		return
	fi

	# Stop completing craft64 options after '--'.
	local i
	for ((i = offset + 1; i < COMP_CWORD; i++)); do
		if [ "${COMP_WORDS[i]}" = "--" ]; then
			COMPREPLY=($(compgen -f -- "$cur"))
			return
		fi
	done

	local target_id="${COMP_WORDS[offset + 1]:-}"
	case "$action" in
		run)
			if [ "$prev" = "--component" ]; then
				COMPREPLY=($(compgen -W "$(_craft64_app_components "$target_id")" -- "$cur"))
				return
			fi
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				COMPREPLY=($(compgen -W "$(_craft64_app_ids)" -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--component --dry-run --accept-risk --json --" -- "$cur"))
			fi
			;;
		quit)
			if [ "$prev" = "--instance" ]; then
				COMPREPLY=($(compgen -W "$(_craft64_app_instances "$target_id")" -- "$cur"))
				return
			fi
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				local active ids
				active="$(_craft64_active_apps)"
				ids="$(_craft64_app_ids)"
				COMPREPLY=($(compgen -W "${active} all ${ids}" -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--instance --json" -- "$cur"))
			fi
			;;
		status|info|unregister|uninstall)
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				COMPREPLY=($(compgen -W "$(_craft64_app_ids)" -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--json" -- "$cur"))
			fi
			;;
		restart)
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				COMPREPLY=($(compgen -W "$(_craft64_app_ids)" -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--accept-risk" -- "$cur"))
			fi
			;;
		validate)
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				COMPREPLY=($(compgen -W "$(_craft64_app_ids)" -- "$cur") $(compgen -d -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--json" -- "$cur"))
			fi
			;;
		register)
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				COMPREPLY=($(compgen -d -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--accept-risk --no-shortcut --json" -- "$cur"))
			fi
			;;
		install)
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				COMPREPLY=($(compgen -f -X '!*.@(deb|apk|AppImage|appimage)' -- "$cur") $(compgen -d -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--id --name --accept-risk --no-shortcut --json" -- "$cur"))
			fi
			;;
		upgrade)
			if [ "$COMP_CWORD" -eq $((offset + 1)) ]; then
				COMPREPLY=($(compgen -W "$(_craft64_app_ids)" -- "$cur"))
			elif [ "$COMP_CWORD" -eq $((offset + 2)) ]; then
				COMPREPLY=($(compgen -f -X '!*.@(deb|apk|AppImage|appimage)' -- "$cur") $(compgen -d -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--name --accept-risk --no-shortcut --json" -- "$cur"))
			fi
			;;
		list)
			if [ "$prev" = "--domain" ]; then
				COMPREPLY=($(compgen -W "linux android android-apk darwin" -- "$cur"))
			else
				COMPREPLY=($(compgen -W "--domain --json" -- "$cur"))
			fi
			;;
		reindex)
			COMPREPLY=($(compgen -W "--refresh-desktop --json" -- "$cur"))
			;;
	esac
}

_craft64_complete_shell() {
	local cur="$1" prev="$2" offset="$3"
	if [ "$COMP_CWORD" -eq "$offset" ]; then
		COMPREPLY=($(compgen -W "linux android darwin container --help" -- "$cur"))
		return
	fi
	case "$prev" in
		--rootfs|--prefix)
			COMPREPLY=($(compgen -d -- "$cur"))
			return
			;;
		--backend)
			COMPREPLY=($(compgen -W "auto podman docker nerdctl distrobox" -- "$cur"))
			return
			;;
	esac
	COMPREPLY=($(compgen -W "-c --rootfs --sandbox --prefix --image --name --backend --ephemeral --terminal --hold --gui --title --help --" -- "$cur"))
}

_craft64_complete_binfmt() {
	local cur="$1" prev="$2" offset="$3"
	if [ "$COMP_CWORD" -eq "$offset" ]; then
		COMPREPLY=($(compgen -W "print systemd-conf status register reload unregister verify --help" -- "$cur"))
		return
	fi
	case "$prev" in
		--interpreter)
			COMPREPLY=($(compgen -f -- "$cur"))
			return
			;;
		--flags)
			COMPREPLY=($(compgen -W "POCF POC PO OCF" -- "$cur"))
			return
			;;
	esac
	COMPREPLY=($(compgen -W "--interpreter --static --container --darwin --all --flags --name --systemd --disable-competing --help" -- "$cur"))
}

_craft64() {
	local cur prev
	cur="${COMP_WORDS[COMP_CWORD]:-}"
	prev="${COMP_WORDS[COMP_CWORD - 1]:-}"

	if [ "$COMP_CWORD" -eq 1 ]; then
		if [[ "$cur" == -* ]]; then
			COMPREPLY=($(compgen -W "--engine --rootfs --desktop --sandbox --x86-64-runner --i386-runner --replace-fex --argv0 --max-instructions --jit-pretranslate --jit-stats --compiler --compiler-workers --compiler-worker --executor --artifact-cache --loader-repeat --loader-timing --help --version --" -- "$cur"))
		else
			COMPREPLY=($(compgen -W "app shell binfmt" -- "$cur") $(compgen -f -- "$cur"))
		fi
		return
	fi

	case "${COMP_WORDS[1]}" in
		app) _craft64_complete_app "$cur" "$prev" 2 ;;
		shell) _craft64_complete_shell "$cur" "$prev" 2 ;;
		binfmt) _craft64_complete_binfmt "$cur" "$prev" 2 ;;
		*)
			case "$prev" in
				--engine) COMPREPLY=($(compgen -W "auto interp jit" -- "$cur")) ;;
				--jit-pretranslate) COMPREPLY=($(compgen -W "off entry aot" -- "$cur")) ;;
				--compiler|--executor) COMPREPLY=($(compgen -W "local process" -- "$cur")) ;;
				--rootfs|--artifact-cache) COMPREPLY=($(compgen -d -- "$cur")) ;;
				*) COMPREPLY=($(compgen -f -- "$cur")) ;;
			esac
			;;
	esac
}

_craft64_app_standalone() {
	_craft64_complete_app "${COMP_WORDS[COMP_CWORD]:-}" "${COMP_WORDS[COMP_CWORD - 1]:-}" 1
}

_craft64_shell_standalone() {
	_craft64_complete_shell "${COMP_WORDS[COMP_CWORD]:-}" "${COMP_WORDS[COMP_CWORD - 1]:-}" 1
}

_craft64_binfmt_standalone() {
	_craft64_complete_binfmt "${COMP_WORDS[COMP_CWORD]:-}" "${COMP_WORDS[COMP_CWORD - 1]:-}" 1
}

complete -F _craft64 craft64
complete -F _craft64_app_standalone craft64-app
complete -F _craft64_shell_standalone craft64-shell
complete -F _craft64_binfmt_standalone craft64-binfmt
