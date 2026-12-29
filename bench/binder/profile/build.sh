#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
source tools/paths.sh
repo=$PWD
p=$repo/bench/binder/profile
work=${PROFILE_DIR:-$repo/build/binder-bench/profile}
kernel=${RCU_BUILD_DIR:-$lab/build/rcu-ipi}/kernel
grep -qx CONFIG_RCU_IPI=y "$kernel/globalconfig.out"
mkdir -p "$work"/{code/binder,probed}
source "$p/native.sh"

# Apply timestamps in a private source copy. Never install a profiling DSO
# under the name of the production library in build/ or in the L4Re SDK.
build_variant() {
    local mode=$1
    local stage=$work/$mode/code/binder
    mkdir -p "$stage"
    # All four variants measure the original two-receiver path.
    git archive 76f18da binder include | tar -x -C "$work/$mode/code/"
    touch "$stage"/*.cc
    case $mode in
        probed)
            cp "$p/probe.h" "$stage/"
            git -C "$stage" apply "$p/probes.patch" ;;
        noirq)
            sed -i 's/make_gate(device, call.reply, call.label, true)/make_gate(device, call.reply, call.label, transaction.code != 2)/' "$stage/binder_ipc.cc"
            grep -q 'call.label, transaction.code != 2' "$stage/binder_ipc.cc" ;;
        fixed)
            git -C "$stage" apply "$p/fixed.patch" ;;
    esac
    sed -i "s/libcapcomp-binder.p.a/libprofile-$mode.p.a/" "$stage/Makefile"
    make -C "$stage" O="$out" L4DIR="$src" CAPCOMP_DIR="$cap" -j"${L4RE_JOBS:-8}"
    archive="$out/ext-pkg$stage/OBJ-amd64_gen-std-l4f/libprofile-$mode.p.a"
    ld -shared -Bsymbolic -z now -z text -z max-page-size=4096 --hash-style=sysv \
       -soname binder-comp.so --version-script=binder/exports.map -o "$work/$mode/binder-comp.so" \
       --whole-archive "$archive" --no-whole-archive
    strip --strip-unneeded "$work/$mode/binder-comp.so"
}

"$cap/build/musl/bin/musl-gcc" -static -no-pie -O2 -Wall -Wextra -Werror -Itests \
  -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include \
  "$p/echo.c" -o "$work/binder-bench"
for mode in control probed noirq fixed; do
    build_variant "$mode"
    mkdir -p "$work/$mode"
    make -C "$out" E=binder_bench elfimage "MODULES_LIST=$p/../modules.list" \
        "MODULE_SEARCH_PATH=$work/$mode:$work:$repo/build:$kernel:$p/..:$repo/launcher"
    cp "$out/images/l4re_binder_bench.elf" "$work/$mode.elf"
done
