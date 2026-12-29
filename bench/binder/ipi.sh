#!/usr/bin/env bash
# Build two images with the experimental Fiasco kernel. Keep standard images.
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/paths.sh
dir=$PWD/build/binder-bench
kernel=${RCU_BUILD_DIR:-$lab/build/rcu-ipi}/kernel
grep -qx CONFIG_RCU_IPI=y "$kernel/globalconfig.out"
make -C bench/binder/gate O="$out" L4DIR="$src"
image() {
    make -C "$out" E="$1" elfimage "MODULES_LIST=$PWD/bench/binder/$2" \
        "MODULE_SEARCH_PATH=$dir:$PWD/build:$kernel:$PWD/bench/binder:$PWD/launcher"
    cp "$out/images/l4re_$1.elf" "$dir/$3-ipi.elf"
}
image gate_bench gate/modules.list gate
image binder_bench modules.list l4
