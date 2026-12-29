#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
# Androidのサービスと複数のアプリを同時に保持すると、Moe標準の8192枠を超える。
# Android用だけを別ターゲットで作り、L4Reのソースと標準moeは変更しない。
original=$src/pkg/l4re-core/moe/server/src
local_src=$PWD/build/android-moe
mkdir -p "$local_src"
for file in "$original"/*; do
    [[ ${file##*/} == obj_reg.h ]] || cp -a "$file" "$local_src/"
done
header=$local_src/obj_reg.h
sed -E 's/Non_gc_caps = 8192,/Non_gc_caps = 32768,/' "$original/obj_reg.h" >"$header.new"
grep -q 'Non_gc_caps = 32768,' "$header.new"
if cmp -s "$header.new" "$header"; then rm "$header.new"; else mv "$header.new" "$header"; fi
make -C "$local_src" O="$out" L4DIR="$src" TARGET=android-moe -j"${L4RE_JOBS:-8}"
cp "$out/bin/amd64_gen/l4f/android-moe" build/moe-android
