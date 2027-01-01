#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
mkdir -p build
modules=()
for name in binder android; do
    make -C "$name" O="$out" L4DIR="$src" CAPCOMP_DIR="$cap" -j"${L4RE_JOBS:-8}"
    archive="$out/ext-pkg$PWD/$name/OBJ-amd64_gen-std-l4f/libcapcomp-$name.p.a"
    module="$PWD/build/$name-comp.so"
    ld -shared --defsym=capcomp_preserves_x87=1 -Bsymbolic -z now -z text -z max-page-size=4096 --hash-style=sysv \
        -soname "$name-comp.so" --version-script="$name/exports.map" -o "$module" --whole-archive "$archive" --no-whole-archive
    strip --strip-unneeded "$module"
    modules+=("$module")
done
L4RE_LAB_DIR="$lab" bash "$cap/tools/build.sh" "${modules[@]}"
cp "$cap/build/"{linux-comp.so,capcomp-runtime,scheduler-proxy,capcomp-memory} build/
