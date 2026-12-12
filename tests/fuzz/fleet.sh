#!/bin/sh
# Manage continuous dedicated-core RV64 differential fuzzing across remote
# RV64 Linux boards with control-host crash/checkpoint mirroring so board
# hangs, panics, or hard resets never lose reproducers or deterministic replay
# state.
#
# Usage:
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh deploy
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh status
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh collect [dir]
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh watch [interval_sec]
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh stop
set -eu
cd "$(dirname "$0")/../.."

ACTION=${1:-status}
shift || true

FUZZ_HOSTS=${FUZZ_HOSTS:-}
FUZZ_CPUS=${FUZZ_CPUS:-4-7}
FUZZ_THREADS=${FUZZ_THREADS:-4}
FUZZ_DIR=${FUZZ_DIR:-craft64-fuzz}
FUZZ_MODES=${FUZZ_MODES:-"mixed cfg mt"}
FUZZ_REPORT_SEC=${FUZZ_REPORT_SEC:-15}
FUZZ_WATCH_SEC=${FUZZ_WATCH_SEC:-20}
FUZZ_EXTRA_ARGS=${FUZZ_EXTRA_ARGS:-}
FUZZ_OOM_SCORE_ADJ=${FUZZ_OOM_SCORE_ADJ:-500}
FUZZ_BIN=${FUZZ_BIN:-build/rv64/craft64-rv64-fuzz}
FUZZ_ARCHIVE_DIR=${FUZZ_ARCHIVE_DIR:-build/fuzz-runs}
SSH_OPTS="-o BatchMode=yes -o ConnectTimeout=8 -o ServerAliveInterval=10 -o ServerAliveCountMax=2"

if [ -z "$FUZZ_HOSTS" ]; then
	printf 'Set FUZZ_HOSTS="host1 host2 ..." before invoking %s\n' "$0" >&2
	exit 2
fi

pick_mode() {
	idx=$1
	set -- $FUZZ_MODES
	count=$#
	if [ "$count" -eq 0 ]; then
		echo mixed
		return
	fi
	target=$(( (idx % count) + 1 ))
	i=1
	for m in "$@"; do
		if [ "$i" -eq "$target" ]; then
			echo "$m"
			return
		fi
		i=$((i + 1))
	done
	echo mixed
}

build_fuzzer() {
	make -j"$(nproc)" rv64-fuzz-bin
	if [ ! -x "$FUZZ_BIN" ]; then
		printf 'Missing RV64 fuzzer binary: %s\n' "$FUZZ_BIN" >&2
		exit 1
	fi
}

archive_binary() {
	bin_sha=$(sha256sum "$FUZZ_BIN" | awk '{print $1}')
	mkdir -p "$FUZZ_ARCHIVE_DIR/bins"
	if [ ! -f "$FUZZ_ARCHIVE_DIR/bins/$bin_sha" ]; then
		cp -f "$FUZZ_BIN" "$FUZZ_ARCHIVE_DIR/bins/$bin_sha"
		chmod 755 "$FUZZ_ARCHIVE_DIR/bins/$bin_sha"
	fi
	printf '%s\n' "$bin_sha"
}

host_target_dir() {
	base_dir=$1
	host=$2
	if [ -L "$base_dir/$host/latest" ] || [ -d "$base_dir/$host/latest" ]; then
		printf '%s\n' "$base_dir/$host/latest"
	else
		printf '%s\n' "$base_dir/$host"
	fi
}

write_incident() {
	hdir=$1
	host=$2
	kind=$3
	inc="$hdir/INCIDENT.txt"
	now=$(date -u +%Y-%m-%dT%H:%M:%SZ)
	{
		printf 'incident: %s\n' "$kind"
		printf 'host: %s\n' "$host"
		printf 'detected_utc: %s\n' "$now"
		if [ -f "$hdir/manifest.json" ]; then
			printf '\n--- manifest.json ---\n'
			cat "$hdir/manifest.json"
		fi
		if [ -f "$hdir/status.json" ]; then
			printf '\n--- last status.json ---\n'
			cat "$hdir/status.json"
		fi
		if [ -f "$hdir/crash.log" ]; then
			printf '\n--- crash.log ---\n'
			cat "$hdir/crash.log"
		fi
		printf '\n--- replay hints ---\n'
		if [ -f "$hdir/crash.log.repro" ]; then
			printf '  <binary> --repro %s/crash.log.repro\n' "$hdir"
		fi
		for rp in "$hdir"/crashes/*.repro; do
			[ -f "$rp" ] || continue
			printf '  <binary> --repro %s\n' "$rp"
		done
		printf '  <binary> -m <mode> --replay-rng <tid>:<iter>:<rng_hex>:20000\n'
	} > "$inc.tmp"
	mv -f "$inc.tmp" "$inc"
}

cmd_deploy() {
	build_fuzzer
	bin_sha=$(archive_binary)
	git_head=$(git rev-parse --short HEAD 2>/dev/null || echo unknown)
	git_dirty=false
	if ! git diff --quiet 2>/dev/null; then
		git_dirty=true
	fi
	idx=0
	for host in $FUZZ_HOSTS; do
		mode=$(pick_mode "$idx")
		epoch=$(date +%s)
		seed=$(( (epoch << 8) + idx * 104729 + 17 ))
		run_id="run-${epoch}-${mode}"
		rdir="$FUZZ_ARCHIVE_DIR/$host/$run_id"
		mkdir -p "$rdir/crashes"
		ln -sfn "$run_id" "$FUZZ_ARCHIVE_DIR/$host/latest"
		cat > "$rdir/manifest.json" <<EOF
{
  "run_id": "$run_id",
  "host": "$host",
  "git_head": "$git_head",
  "git_dirty": $git_dirty,
  "binary_sha256": "$bin_sha",
  "binary_path": "$FUZZ_ARCHIVE_DIR/bins/$bin_sha",
  "mode": "$mode",
  "seed": "$seed",
  "threads": $FUZZ_THREADS,
  "cpus": "$FUZZ_CPUS",
  "report_sec": $FUZZ_REPORT_SEC,
  "extra_args": "$FUZZ_EXTRA_ARGS",
  "started_epoch": $epoch
}
EOF
		printf '=== Deploying RV64 differential fuzzer to %s (mode=%s cpus=%s threads=%s archive=%s) ===\n' \
			"$host" "$mode" "$FUZZ_CPUS" "$FUZZ_THREADS" "$rdir"
		ssh $SSH_OPTS "$host" "mkdir -p \"\$HOME/$FUZZ_DIR/crashes\""
		# Stage and atomically replace binary; never overwrite a running binary in place.
		scp -q $SSH_OPTS "$FUZZ_BIN" "$host:$FUZZ_DIR/craft64-rv64-fuzz.new"
		ssh $SSH_OPTS "$host" "
			set -eu
			dir=\"\$HOME/$FUZZ_DIR\"
			if [ -f \"\$dir/fuzz.pid\" ]; then
				old=\$(cat \"\$dir/fuzz.pid\" 2>/dev/null || true)
				if [ -n \"\$old\" ] && kill -0 \"\$old\" 2>/dev/null; then
					kill -TERM \"\$old\" 2>/dev/null || true
					for _ in 1 2 3 4 5 6 7 8 9 10; do
						kill -0 \"\$old\" 2>/dev/null || break
						sleep 0.2
					done
					kill -KILL \"\$old\" 2>/dev/null || true
				fi
			fi
			if [ -f \"\$dir/crash.log\" ] || [ -f \"\$dir/crash.log.repro\" ]; then
				mkdir -p \"\$dir/prev-$epoch\"
				mv -f \"\$dir/crash.log\" \"\$dir/crash.log.repro\" \"\$dir/prev-$epoch/\" 2>/dev/null || true
			fi
			mv -f \"\$dir/craft64-rv64-fuzz.new\" \"\$dir/craft64-rv64-fuzz\"
			chmod 755 \"\$dir/craft64-rv64-fuzz\"
			rm -f \"\$dir/status.json\"
			cmd=\"\$dir/craft64-rv64-fuzz -t $FUZZ_THREADS -d \$dir -m $mode -s $seed --report-sec $FUZZ_REPORT_SEC $FUZZ_EXTRA_ARGS\"
			if command -v ionice >/dev/null 2>&1; then
				CRAFT64_TRACE_CRASH=\"\$dir/crash.log\" nohup setsid taskset -c $FUZZ_CPUS nice -n 19 ionice -c 3 \$cmd </dev/null >>\"\$dir/fuzz.log\" 2>&1 &
			else
				CRAFT64_TRACE_CRASH=\"\$dir/crash.log\" nohup setsid taskset -c $FUZZ_CPUS nice -n 19 \$cmd </dev/null >>\"\$dir/fuzz.log\" 2>&1 &
			fi
			pid=\$!
			echo \"\$pid\" > \"\$dir/fuzz.pid\"
			if [ -n \"$FUZZ_OOM_SCORE_ADJ\" ] && [ -w \"/proc/\$pid/oom_score_adj\" ]; then
				echo \"$FUZZ_OOM_SCORE_ADJ\" > \"/proc/\$pid/oom_score_adj\" 2>/dev/null || true
			fi
			sleep 0.5
			if ! kill -0 \"\$pid\" 2>/dev/null; then
				echo 'Fuzzer failed to stay running; last log lines:' >&2
				tail -n 20 \"\$dir/fuzz.log\" >&2 || true
				exit 1
			fi
			aff=\$(awk '/^Cpus_allowed_list:/{print \$2}' \"/proc/\$pid/status\" 2>/dev/null || true)
			printf '  started pid=%s cpus_allowed=%s mode=%s\n' \"\$pid\" \"\${aff:-?}\" \"$mode\"
		"
		idx=$((idx + 1))
	done
}

cmd_status() {
	for host in $FUZZ_HOSTS; do
		printf '=== %s ===\n' "$host"
		ssh $SSH_OPTS "$host" "
			dir=\"\$HOME/$FUZZ_DIR\"
			pid=\$(cat \"\$dir/fuzz.pid\" 2>/dev/null || true)
			if [ -n \"\$pid\" ] && kill -0 \"\$pid\" 2>/dev/null; then
				aff=\$(awk '/^Cpus_allowed_list:/{print \$2}' \"/proc/\$pid/status\" 2>/dev/null || true)
				rss=\$(awk '/^VmRSS:/{print \$2 \" \" \$3}' \"/proc/\$pid/status\" 2>/dev/null || true)
				printf '  state=RUNNING pid=%s cpus=%s rss=%s\n' \"\$pid\" \"\${aff:-?}\" \"\${rss:-?}\"
			else
				printf '  state=STOPPED (last pid=%s)\n' \"\${pid:-none}\"
			fi
			if [ -f \"\$dir/status.json\" ]; then
				cat \"\$dir/status.json\"
			else
				tail -n 3 \"\$dir/fuzz.log\" 2>/dev/null || true
			fi
			crashes=\$(find \"\$dir/crashes\" -maxdepth 1 -name '*.repro' 2>/dev/null | wc -l)
			printf '  crash_repros=%s\n' \"\$crashes\"
		" || printf '  (unreachable)\n'
	done
}

cmd_stop() {
	for host in $FUZZ_HOSTS; do
		printf '=== Stopping fuzzer on %s ===\n' "$host"
		ssh $SSH_OPTS "$host" "
			dir=\"\$HOME/$FUZZ_DIR\"
			pid=\$(cat \"\$dir/fuzz.pid\" 2>/dev/null || true)
			if [ -n \"\$pid\" ] && kill -0 \"\$pid\" 2>/dev/null; then
				kill -TERM \"\$pid\" 2>/dev/null || true
				for _ in 1 2 3 4 5 6 7 8 9 10; do
					kill -0 \"\$pid\" 2>/dev/null || break
					sleep 0.2
				done
				echo \"  stopped pid=\$pid\"
			else
				echo '  not running'
			fi
			rm -f \"\$dir/fuzz.pid\"
		" || true
	done
}

collect_one() {
	out_dir=$1
	host=$2
	hdir=$(host_target_dir "$out_dir" "$host")
	mkdir -p "$hdir/crashes"
	state_file="$hdir/.last_state"
	prev_state=$(cat "$state_file" 2>/dev/null || echo UNKNOWN)

	probe=$(ssh $SSH_OPTS "$host" "
		dir=\"\$HOME/$FUZZ_DIR\"
		pid=\$(cat \"\$dir/fuzz.pid\" 2>/dev/null || true)
		if [ -n \"\$pid\" ] && kill -0 \"\$pid\" 2>/dev/null; then
			echo RUNNING
		else
			echo STOPPED
		fi
		[ -f \"\$dir/crash.log\" ] && echo HAS_CRASH_LOG || true
		[ -f \"\$dir/crash.log.repro\" ] && echo HAS_CRASH_REPRO || true
		tail -n 200 \"\$dir/fuzz.log\" 2>/dev/null > \"\$dir/fuzz.tail.log\" || true
	" 2>/dev/null || echo UNREACHABLE)

	cur_state=$(printf '%s\n' "$probe" | head -n 1)
	case "$cur_state" in
		RUNNING|STOPPED) ;;
		*) cur_state=UNREACHABLE ;;
	esac
	printf '%s\n' "$cur_state" > "$state_file"

	if [ "$cur_state" = "UNREACHABLE" ]; then
		if [ "$prev_state" != "UNREACHABLE" ]; then
			write_incident "$hdir" "$host" "UNREACHABLE_HANG"
		fi
		printf '[collect] %s: UNREACHABLE (archive=%s)\n' "$host" "$hdir"
		return 0
	fi

	if scp -q $SSH_OPTS "$host:$FUZZ_DIR/status.json" "$hdir/status.json.tmp" 2>/dev/null; then
		mv -f "$hdir/status.json.tmp" "$hdir/status.json"
		ep=$(sed -n 's/.*"updated_epoch":[[:space:]]*\([0-9]*\).*/\1/p' "$hdir/status.json" | head -n 1)
		last_ep=$(cat "$hdir/.last_epoch" 2>/dev/null || echo 0)
		if [ -n "$ep" ] && [ "$ep" != "$last_ep" ]; then
			tr '\n' ' ' < "$hdir/status.json" >> "$hdir/checkpoints.jsonl"
			printf '\n' >> "$hdir/checkpoints.jsonl"
			printf '%s\n' "$ep" > "$hdir/.last_epoch"
		fi
	fi
	scp -q $SSH_OPTS "$host:$FUZZ_DIR/fuzz.tail.log" "$hdir/fuzz.tail.log" 2>/dev/null || true
	if printf '%s\n' "$probe" | grep -q '^HAS_CRASH_LOG$'; then
		scp -q $SSH_OPTS "$host:$FUZZ_DIR/crash.log" "$hdir/crash.log" 2>/dev/null || true
	fi
	if printf '%s\n' "$probe" | grep -q '^HAS_CRASH_REPRO$'; then
		scp -q $SSH_OPTS "$host:$FUZZ_DIR/crash.log.repro" "$hdir/crash.log.repro" 2>/dev/null || true
	fi
	scp -q $SSH_OPTS "$host:$FUZZ_DIR/crashes/*" "$hdir/crashes/" 2>/dev/null || true

	repros=$(find "$hdir/crashes" -maxdepth 1 -name '*.repro' 2>/dev/null | wc -l)
	if [ "$cur_state" = "STOPPED" ] && [ "$prev_state" = "RUNNING" ]; then
		write_incident "$hdir" "$host" "PROCESS_STOPPED_OR_CRASHED"
	elif [ -f "$hdir/crash.log" ] || [ "$repros" -gt 0 ]; then
		if [ ! -f "$hdir/INCIDENT.txt" ]; then
			write_incident "$hdir" "$host" "CRASH_OR_MISMATCH_FOUND"
		fi
	fi
	printf '[collect] %s: state=%s repros=%s crash_log=%s archive=%s\n' \
		"$host" "$cur_state" "$repros" "$([ -f "$hdir/crash.log" ] && echo yes || echo no)" "$hdir"
}

cmd_collect() {
	out_dir=${1:-$FUZZ_ARCHIVE_DIR}
	mkdir -p "$out_dir"
	for host in $FUZZ_HOSTS; do
		collect_one "$out_dir" "$host"
	done
}

cmd_watch() {
	interval=${1:-$FUZZ_WATCH_SEC}
	mkdir -p "$FUZZ_ARCHIVE_DIR"
	printf 'Watching hosts [%s] every %ss -> archive %s\n' "$FUZZ_HOSTS" "$interval" "$FUZZ_ARCHIVE_DIR"
	while :; do
		for host in $FUZZ_HOSTS; do
			collect_one "$FUZZ_ARCHIVE_DIR" "$host"
		done
		sleep "$interval"
	done
}

case "$ACTION" in
	deploy) cmd_deploy ;;
	status) cmd_status ;;
	stop) cmd_stop ;;
	collect) cmd_collect "$@" ;;
	watch) cmd_watch "$@" ;;
	-h|--help)
		sed -n '2,14p' "$0"
		;;
	*)
		printf 'Unknown action: %s (expected deploy|status|stop|collect|watch)\n' "$ACTION" >&2
		exit 2
		;;
esac
