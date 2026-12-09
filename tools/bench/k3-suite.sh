#!/bin/sh
set -eu
exec python3 "$(dirname "$0")/k3-suite.py" "$@"
