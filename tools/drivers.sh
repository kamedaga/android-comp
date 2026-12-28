#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
mkdir -p build
for name in gpu input; do
    make -C "drivers/$name" O="$out" L4DIR="$src" CAPCOMP_DIR="$cap" -j"${L4RE_JOBS:-8}"
    cp "$out/bin/amd64_gen/l4f/android-$name" build/
done
