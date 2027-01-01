#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
# Androidのサービスと複数のアプリを同時に保持すると、Moe標準の8192枠を超える。
# Android用だけを別ターゲットで作り、L4Reのソースと標準moeは変更しない。
original=$src/pkg/l4re-core/moe/server/src
local_src=$PWD/build/android-moe
mkdir -p "$local_src"
stage=$(mktemp -d "build/.moe-XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
cp -a "$original/." "$stage/"
sed -i -E 's/Non_gc_caps = 8192,/Non_gc_caps = 32768,/' "$stage/obj_reg.h"
grep -q 'Non_gc_caps = 32768,' "$stage/obj_reg.h"
# fork後に一度も写像していないCoWページの解放で、親や兄弟の写像を破棄しない。
git apply --directory="$stage" tools/moe-cow.patch
# 同じDataspaceの固定写像をまとめて受け取る。標準RMには従来のattachを使う。
cp "$cap/include/rm_batch.h" "$stage/"
git apply --directory="$stage" tools/moe-rm-batch.patch
for file in "$stage"/*; do
    target="$local_src/${file##*/}"
    if [[ -f $file ]] && cmp -s "$file" "$target"; then
        continue
    fi
    cp -a "$file" "$local_src/"
done
make -C "$local_src" O="$out" L4DIR="$src" TARGET=android-moe -j"${L4RE_JOBS:-8}"
cp "$out/bin/amd64_gen/l4f/android-moe" build/moe-android
