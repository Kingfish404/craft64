#!/bin/sh
set -eu
exec python3 "$(dirname "$0")/rv64-suite.py" "$@"
