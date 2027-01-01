#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
bash tools/netstack.sh check
make -C tests/network/stack "O=$out" "L4DIR=$src" \
    "STACK=$PWD/build/network/libandroid_netstack-check.a" -j"${L4RE_JOBS:-8}"
timeout 60 python3 tests/network/stack/check.py "$out" "$lab/build/fiasco-amd64"
