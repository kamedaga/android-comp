#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/paths.sh
dir=$PWD/build/binder-bench
mkdir -p "$dir/root/dev"
export PATH="$cap/build/musl/bin:$PATH"
musl-gcc -static -no-pie -O2 -Wall -Wextra -Werror -Itests \
  -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include \
  bench/binder/main.c -o "$dir/binder-bench"
cp "$dir/binder-bench" "$dir/root/init"
(cd "$dir/root" && printf 'dev\ninit\n' | cpio -o -H newc --owner=0:0 >../initrd)
make -C "$out" E=binder_bench elfimage "MODULES_LIST=$PWD/bench/binder/modules.list" \
  "MODULE_SEARCH_PATH=$dir:$PWD/build:$lab/build/fiasco-amd64:$PWD/bench/binder:$PWD/launcher"
cp "$out/images/l4re_binder_bench.elf" "$dir/l4.elf"
