#!/usr/bin/env bash
# 通常の MP カーネルを変更せず、同じソースから比較用の UP 版と周期 500 µs の MP 版を作成する。
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/paths.sh
dir=$PWD/build/binder-bench
mp=$lab/build/fiasco-amd64
make -C bench/binder/gate O="$out" L4DIR="$src"
image() {
    make -C "$out" E="$1" elfimage "MODULES_LIST=$PWD/bench/binder/$2" \
        "MODULE_SEARCH_PATH=$dir:$PWD/build:$3:$PWD/bench/binder:$PWD/launcher"
    cp "$out/images/l4re_$1.elf" "$dir/$4.elf"
}
image gate_bench gate/modules.list "$mp" gate
variant() {
    local name=$1 config=$2 check=$3
    local kernel=$dir/$name
    sed "$config" "$mp/globalconfig.out" >"$dir/config.$name"
    if [[ ! -e $kernel/Makefile ]]; then
        make -C "$src/../fiasco" B="$kernel" DEFCONFIG="$dir/config.$name"
    fi
    make -C "$kernel" -j"${L4RE_JOBS:-8}"
    grep -Fxq "$check" "$kernel/globalconfig.out"
    image gate_bench gate/modules.list "$kernel" "gate-$name"
    image binder_bench modules.list "$kernel" "l4-$name"
}
variant up 's/^CONFIG_MP=y$/# CONFIG_MP is not set/' '# CONFIG_MP is not set'
variant tick500 's/^CONFIG_SCHED_GRANULARITY=.*/CONFIG_SCHED_GRANULARITY=500/' 'CONFIG_SCHED_GRANULARITY=500'
