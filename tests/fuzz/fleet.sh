#!/bin/sh
# Manage continuous dedicated-core RV64 differential fuzzing across remote
# RV64 Linux boards. Keeps fuzzers pinned to isolated CPUs (default: 4-7, half
# of an 8-core board) at lowest CPU/IO priority (nice 19, ionice idle) so other
# workloads remain unaffected.
#
# Usage:
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh deploy
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh status
#   FUZZ_HOSTS="hostA hostB hostC" ./tests/fuzz/fleet.sh collect [dir]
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
FUZZ_BIN=${FUZZ_BIN:-build/rv64/craft64-rv64-fuzz}
SSH_OPTS="-o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=15"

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

cmd_deploy() {
	build_fuzzer
	idx=0
	for host in $FUZZ_HOSTS; do
		mode=$(pick_mode "$idx")
		seed=$(( ($(date +%s) << 8) + idx * 104729 + 17 ))
		printf '=== Deploying RV64 differential fuzzer to %s (mode=%s cpus=%s threads=%s) ===\n' \
			"$host" "$mode" "$FUZZ_CPUS" "$FUZZ_THREADS"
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
			mv -f \"\$dir/craft64-rv64-fuzz.new\" \"\$dir/craft64-rv64-fuzz\"
			chmod 755 \"\$dir/craft64-rv64-fuzz\"
			rm -f \"\$dir/status.json\" \"\$dir/crash.log\"
			cmd=\"\$dir/craft64-rv64-fuzz -t $FUZZ_THREADS -d \$dir -m $mode -s $seed --report-sec $FUZZ_REPORT_SEC\"
			if command -v ionice >/dev/null 2>&1; then
				CRAFT64_TRACE_CRASH=\"\$dir/crash.log\" nohup setsid taskset -c $FUZZ_CPUS nice -n 19 ionice -c 3 \$cmd </dev/null >>\"\$dir/fuzz.log\" 2>&1 &
			else
				CRAFT64_TRACE_CRASH=\"\$dir/crash.log\" nohup setsid taskset -c $FUZZ_CPUS nice -n 19 \$cmd </dev/null >>\"\$dir/fuzz.log\" 2>&1 &
			fi
			pid=\$!
			echo \"\$pid\" > \"\$dir/fuzz.pid\"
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

cmd_collect() {
	out_dir=${1:-build/fuzz-fleet-collected}
	mkdir -p "$out_dir"
	for host in $FUZZ_HOSTS; do
		hdir="$out_dir/$host"
		mkdir -p "$hdir"
		scp -q $SSH_OPTS "$host:$FUZZ_DIR/status.json" "$hdir/status.json" 2>/dev/null || true
		scp -q $SSH_OPTS "$host:$FUZZ_DIR/crashes/*" "$hdir/" 2>/dev/null || true
		printf 'Collected %s -> %s\n' "$host" "$hdir"
	done
}

case "$ACTION" in
	deploy) cmd_deploy ;;
	status) cmd_status ;;
	stop) cmd_stop ;;
	collect) cmd_collect "$@" ;;
	-h|--help)
		sed -n '2,12p' "$0"
		;;
	*)
		printf 'Unknown action: %s (expected deploy|status|stop|collect)\n' "$ACTION" >&2
		exit 2
		;;
esac
