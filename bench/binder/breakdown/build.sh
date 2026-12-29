#!/usr/bin/env bash
set -eu -o pipefail
cd "$(dirname "$0")/../../.."
source tools/paths.sh
repo=$PWD
p=$repo/bench/binder/profile
here=$repo/bench/binder/breakdown
work=$repo/build/binder-bench/breakdown
kernel=${RCU_BUILD_DIR:-$lab/build/rcu-ipi}/kernel
grep -qx CONFIG_RCU_IPI=y "$kernel/globalconfig.out"
mkdir -p "$work/control"
sha256sum build/{linux-comp.so,binder-comp.so,android-comp.so,capcomp-runtime} >"$work/original.sha256"
source "$p/native.sh"

build_dso() {
    local name=$1 opts=()
    local stage=$work/$mode/code/$name
    local archive="libbreakdown-$mode-$name.p.a"
    sed -i "s/libcapcomp-$name.p.a/$archive/" "$stage/Makefile"
    make -C "$stage" O="$out" L4DIR="$src" CAPCOMP_DIR="$cap" -j"${L4RE_JOBS:-8}"
    [[ $name != linux ]] || opts=(-e capcomp_main)
    ld -shared -Bsymbolic -z now -z text -z max-page-size=4096 --hash-style=sysv \
        "${opts[@]}" -soname "$name-comp.so" --version-script="$stage/exports.map" \
        -o "$work/$mode/$name-comp.so" --whole-archive \
        "$out/ext-pkg$stage/OBJ-amd64_gen-std-l4f/$archive" --no-whole-archive
    strip --strip-unneeded "$work/$mode/$name-comp.so"
}
"$cap/build/musl/bin/musl-gcc" -static -no-pie -O2 -Wall -Wextra -Werror -Itests \
   -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include "$p/echo.c" -o "$work/binder-bench"
modes=(control light detail)
if [[ ${1:-} == minimal ]]; then modes=(minimal); fi
for mode in "${modes[@]}"; do
    stage=$work/$mode/code
    if [[ $mode != control ]]; then
        mkdir -p "$stage"/{binder,include}
        cp binder/{*.cc,*.h,Makefile,exports.map} "$p/probe.h" "$stage/binder/"
        cp -a include/. "$stage/include/"
        if [[ $mode == detail ]]; then
            cp -a "$cap/linux" "$stage/"
            cp -a "$cap/include/." "$stage/include/"
            cp "$p/probe.h" "$stage/linux/syscalls/"
        fi
        python3 "$here/instrument.py" "$stage" "$mode"
        if [[ $mode == detail ]]; then build_dso linux; fi
        build_dso binder
    fi
    make -C "$out" E=binder_bench elfimage "MODULES_LIST=$p/../modules.list" \
        "MODULE_SEARCH_PATH=$work/$mode:$work:$repo/build:$kernel:$p/..:$repo/launcher"
    cp "$out/images/l4re_binder_bench.elf" "$work/$mode.elf"
done
sha256sum -c "$work/original.sha256"
