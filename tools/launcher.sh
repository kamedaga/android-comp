#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
mkdir -p build
make -C launcher O="$out" L4DIR="$src" -j"${L4RE_JOBS:-8}"
cp "$out/bin/amd64_gen/l4f/android-launcher" build/
