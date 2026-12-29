#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
source tools/paths.sh
dir=$PWD/build/binder-bench/load
placement=default
if [[ ${1:-} == spread ]]; then
  placement=spread
  dir=$dir/spread
fi
mkdir -p "$dir/root/dev"
export PATH="$cap/build/musl/bin:$PATH"
musl-gcc -static -no-pie -O2 -pthread -Wall -Wextra -Werror -Itests \
  -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include \
  bench/binder/load/main.c -o "$dir/binder-bench"
cp "$dir/binder-bench" "$dir/root/init"
(cd "$dir/root" && printf 'dev\ninit\n' | cpio -o -H newc --owner=0:0 >../initrd)
kernel=${RCU_BUILD_DIR:-$lab/build/rcu-ipi}/kernel
grep -qx CONFIG_RCU_IPI=y "$kernel/globalconfig.out"
for pool in 1 2 4 8; do
  sed -e "s/@POOL@/$pool/" -e "s/@PLACEMENT@/$placement/" bench/binder/load/bench.cfg >"$dir/bench.cfg"
  make -C "$out" E=binder_bench elfimage "MODULES_LIST=$PWD/bench/binder/modules.list" \
    "MODULE_SEARCH_PATH=$dir:$PWD/build:$kernel:$PWD/bench/binder/load:$PWD/bench/binder:$PWD/launcher"
  cp "$out/images/l4re_binder_bench.elf" "$dir/l4-ipi-$pool.elf"
done
