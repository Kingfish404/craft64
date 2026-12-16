# Fish completion for craft64, craft64-app, craft64-shell and craft64-binfmt.
# Reads apps.tsv directly without invoking Python.

function __craft64_tsv_path
	if set -q XDG_CACHE_HOME; and test -n "$XDG_CACHE_HOME"
		echo "$XDG_CACHE_HOME/craft64/apps.tsv"
	else
		echo "$HOME/.cache/craft64/apps.tsv"
	end
end

function __craft64_app_ids
	set -l tsv (__craft64_tsv_path)
	if test -r "$tsv"
		awk -F'\t' 'NF >= 3 { printf "%s\t%s (%s)\n", $1, $3, $2 }' "$tsv"
	end
end

function __craft64_app_components
	set -l tokens (commandline -opc)
	set -l target ""
	for i in (seq (count $tokens))
		if test "$tokens[$i]" = "run"
			set -l nxt (math $i + 1)
			if test $nxt -le (count $tokens)
				set target $tokens[$nxt]
			end
			break
		end
	end
	set -l tsv (__craft64_tsv_path)
	if test -n "$target" -a -r "$tsv"
		awk -F'\t' -v id="$target" '$1 == id && NF >= 4 && $4 != "" { gsub(/,/, "\n", $4); print $4 }' "$tsv"
	end
end

# Top-level craft64 subcommands
complete -c craft64 -n "__fish_use_subcommand" -a "app" -d "Validate, register, install, launch and manage applications"
complete -c craft64 -n "__fish_use_subcommand" -a "shell" -d "Enter an interactive ARM64 shell (linux|android|darwin|container)"
complete -c craft64 -n "__fish_use_subcommand" -a "binfmt" -d "Inspect or manage Linux binfmt_misc registrations"

# Top-level craft64 options
complete -c craft64 -n "__fish_use_subcommand" -l engine -xa "auto interp jit" -d "Execution engine"
complete -c craft64 -n "__fish_use_subcommand" -l rootfs -r -d "Guest filesystem root"
complete -c craft64 -n "__fish_use_subcommand" -l desktop -d "Full Linux compatibility mode"
complete -c craft64 -n "__fish_use_subcommand" -l sandbox -d "Single-task deterministic sandbox mode"
complete -c craft64 -n "__fish_use_subcommand" -l jit-pretranslate -xa "off entry aot" -d "Pretranslation mode"
complete -c craft64 -n "__fish_use_subcommand" -l help -d "Show usage"
complete -c craft64 -n "__fish_use_subcommand" -l version -d "Show version"

# craft64 app / craft64-app
set -l app_actions validate register unregister install upgrade uninstall list info run status quit restart kill-active reindex
complete -c craft64 -n "__fish_seen_subcommand_from app; and not __fish_seen_subcommand_from $app_actions" -a "$app_actions"
complete -c craft64 -n "__fish_seen_subcommand_from app; and __fish_seen_subcommand_from run info status quit restart upgrade unregister uninstall validate" -a "(__craft64_app_ids)"
complete -c craft64 -n "__fish_seen_subcommand_from app; and __fish_seen_subcommand_from quit" -a "all" -d "Stop all registered apps"
complete -c craft64 -n "__fish_seen_subcommand_from app; and __fish_seen_subcommand_from run" -l component -xa "(__craft64_app_components)" -d "Component to launch"
complete -c craft64 -n "__fish_seen_subcommand_from app; and __fish_seen_subcommand_from run" -l dry-run -d "Show resolved launch plan without executing"
complete -c craft64 -n "__fish_seen_subcommand_from app; and __fish_seen_subcommand_from run register install upgrade restart" -l accept-risk -d "Acknowledge high-risk warning"
complete -c craft64 -n "__fish_seen_subcommand_from app" -l json -d "Machine-readable JSON output"

complete -c craft64-app -n "__fish_use_subcommand" -a "$app_actions"
complete -c craft64-app -n "__fish_seen_subcommand_from run info status quit restart upgrade unregister uninstall validate" -a "(__craft64_app_ids)"
complete -c craft64-app -n "__fish_seen_subcommand_from run" -l component -xa "(__craft64_app_components)"

# craft64 shell / craft64-shell
set -l shell_envs linux android darwin container
complete -c craft64 -n "__fish_seen_subcommand_from shell; and not __fish_seen_subcommand_from $shell_envs" -a "$shell_envs"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -s c -r -d "Run shell command string"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l rootfs -r -d "Guest rootfs directory"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l sandbox -d "Use sandbox mode"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l prefix -r -d "Darwin prefix"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l image -r -d "Container image"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l name -r -d "Container name"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l backend -xa "auto podman docker nerdctl distrobox" -d "Container backend"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l ephemeral -d "Always start fresh --rm container"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l terminal -d "Open in host terminal emulator without TTY"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l hold -d "Wait for Enter after command completes"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l gui -d "Auto-configure X11 DISPLAY and graphics thunks"
complete -c craft64 -n "__fish_seen_subcommand_from shell" -l title -r -d "Window title for GUI launches"

complete -c craft64-shell -n "__fish_use_subcommand" -a "$shell_envs"

# craft64 binfmt / craft64-binfmt
set -l binfmt_cmds print systemd-conf status register reload unregister verify
complete -c craft64 -n "__fish_seen_subcommand_from binfmt; and not __fish_seen_subcommand_from $binfmt_cmds" -a "$binfmt_cmds"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l interpreter -r -d "Absolute path to craft64"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l static -d "Prefer craft64-static"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l container -d "Strictly check container readiness"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l darwin -d "Target ARM64 Mach-O entry"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l all -d "Target ELF and Mach-O entries"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l flags -xa "POCF POC PO OCF" -d "binfmt_misc flags"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l systemd -d "Install or remove systemd-binfmt drop-in"
complete -c craft64 -n "__fish_seen_subcommand_from binfmt" -l disable-competing -d "Disable competing AArch64 handlers"

complete -c craft64-binfmt -n "__fish_use_subcommand" -a "$binfmt_cmds"
