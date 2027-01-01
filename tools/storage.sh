#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh

pf2fs=$(realpath -m "${PF2FS_DIR:-../portable-f2fs}")
if [[ ! -f "$pf2fs/include/pf2fs/filesystem.hpp" ]]; then
    echo "Set PF2FS_DIR to the portable-f2fs source directory" >&2
    exit 1
fi

make -C storage O="$out" L4DIR="$src" PF2FS_DIR="$pf2fs" \
    STORAGE_TEST="${1:-}" -j"${L4RE_JOBS:-8}"
mkdir -p build
cp "$out/bin/amd64_gen/l4f/f2fs-storage" build/

build_image() {
    make -C "$out" E="$1" elfimage "MODULES_LIST=$PWD/storage/modules.list" \
        "MODULE_SEARCH_PATH=$PWD/storage:$PWD/build:$PWD/launcher:$PWD/tests:$lab/build/fiasco-amd64"
    cp "$out/images/l4re_$1.elf" "build/$1.elf"
}

build_image f2fs_storage
if [[ ${1:-} == check ]]; then
    build_image f2fs_storage_test
    if [[ -x $cap/build/musl/bin/musl-gcc ]]; then export PATH="$cap/build/musl/bin:$PATH"; fi
    musl-gcc -static -no-pie -pthread -O2 -Wall -Wextra -Werror \
        tests/storage-linux.c -o build/storage-linux
    make -C tests/launcher O="$out" L4DIR="$src"
    cp "$out/bin/amd64_gen/l4f/android-test-launcher" build/
    musl-gcc -static -no-pie -pthread -O2 -Wall -Wextra -Werror \
        -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include \
        tests/android-linux.c -o build/android-linux
    build_image f2fs_storage_vfs
    python3 -B tests/check_storage.py "$pf2fs"
fi
