#!/bin/sh
set -eu
testbin=$1 worker=$2
shift 2
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
export CRAFT64_TEST_STOP_MARK="$work/first" CRAFT64_TEST_WORKER_BIN="$worker"
export CRAFT64_TEST_WORKER_TIMEOUT_MS=1500
cat >"$work/worker" <<'WRAPPER'
#!/bin/sh
if mkdir "$CRAFT64_TEST_STOP_MARK" 2>/dev/null; then
    kill -STOP "$$"
fi
exec "$CRAFT64_TEST_WORKER_BIN"
WRAPPER
chmod 700 "$work/worker"
"$@" "$testbin" --worker-probe "$worker" "$work/worker"
export CRAFT64_TEST_SOCKET_STREAM=1 CRAFT64_TEST_STOP_MARK="$work/stream"
"$@" "$testbin" --worker-probe "$worker" "$work/worker"
echo "Worker kill, timeout, replacement and clean-exec handshake passed over packet and stream sockets"
