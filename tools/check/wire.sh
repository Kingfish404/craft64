#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
if [ "$#" -eq 0 ]; then
    make --no-print-directory unit
    set -- build/host/unit-tests
fi
"$1" --wire
