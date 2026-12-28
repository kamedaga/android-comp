#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
source tools/paths.sh
android=${ANDROID_NETWORK_DIR:-$PWD/build/android}
if [[ -z ${ANDROID_NETWORK_DIR:-} ]]; then
    sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}
    if [[ -z ${ANDROID_HOME:-}${ANDROID_SDK_ROOT:-} && -d ../Android/Sdk ]]; then sdk=../Android/Sdk; fi
    image=${ANDROID_SYSTEM_IMAGE:-$sdk/system-images/android-36/default/x86_64/system.img}
    [[ -f $image ]] || { echo "Set ANDROID_SYSTEM_IMAGE to an Android API 36 default x86_64 system.img" >&2; exit 1; }
    key=$(stat -Lc "%d:%i:%s:%y" "$image" tools/network_image.py)
    if [[ ! -f $android/.source || $(cat "$android/.source") != "$key" ]]; then
        PATH="$PATH:/usr/sbin" python3 tools/network_image.py "$image" "$android"
        echo "$key" > "$android/.source"
    fi
fi
port=$root/network
revision=26ef162fc415c5d6a495290894ba29d436f7715a
sha256=f54b8624f53e3bec04f68f4942cbd84349f161e4472a5628b4e1a428ff3da562
archive=$lab/downloads/ubpf-$revision.tar.gz
ubpf=$lab/build/ubpf-$revision
if [[ ! -d "$ubpf" ]]; then
    mkdir -p "$lab/downloads"
    if [[ ! -f "$archive" ]]; then
        curl -fsSL --retry 2 "https://codeload.github.com/iovisor/ubpf/tar.gz/$revision" -o "$archive.part"
        printf '%s  %s\n' "$sha256" "$archive.part" | sha256sum -c -
        mv "$archive.part" "$archive"
    fi
    printf '%s  %s\n' "$sha256" "$archive" | sha256sum -c -
    # 展開途中のディレクトリを次回のビルドで使わない。
    tmp=$(mktemp -d "$lab/build/ubpf.XXXXXX")
    tar -xzf "$archive" -C "$tmp" --strip-components=1
    mv -T "$tmp" "$ubpf"
fi

args=(-j"${L4RE_JOBS:-8}" "L4DIR=$src" "O=$out" "UBPF_DIR=$ubpf")
make -C "$port/ubpf" "${args[@]}"
dir=$root/build/network
mkdir -p "$dir"
# LEGACYのJITに渡す入力は確認済みのAPI 36配布物に固定する。
tmp=$(mktemp -d "$dir/extract.XXXXXX")
cp "$android/netd.o" "$tmp/netd.o"
printf '%s  %s\n' 2ff9eac3b2a145590a491dd01216907f0349ec46ae234b6e2dc16f1a3d4ca0ab "$tmp/netd.o" | sha256sum -c -
cp "$android/clatd.o" "$tmp/clatd.o"
printf '%s  %s\n' b6ee8a30b211839636645f788685e14b5d34dcfda498084d6614ea39db74a6d2 "$tmp/clatd.o" | sha256sum -c -
(cd "$tmp" && xxd -i netd.o && echo 'alignas(8)' && xxd -i clatd.o) > "$tmp/netd.inc"
cmp -s "$tmp/netd.inc" "$dir/netd.inc" || cp "$tmp/netd.inc" "$dir/netd.inc"
rm -f "$tmp/clatd.o" "$tmp/netd.o" "$tmp/netd.inc"
rmdir "$tmp"
# 通常のlwIPとオブジェクトを共有しない。ここではNICを渡さずloopbackだけを使う。
lwip=$src/pkg/lwip/lib
mkdir -p "$dir/lwip/lib"
for file in Makefile contrib l4libinit.cc lwipopts.h lwipinet.h lwippools.h lwipsockets.h; do
    ln -sfn "$lwip/$file" "$dir/lwip/lib/$file"
done
make -C "$dir/lwip/lib" "${args[@]}" TARGET=libandroid-lwip.a LINK_INCR=libandroid-lwip.a \
    PC_FILENAME=android-lwip 'DEFINES=-DLWIP_L4=1 -D_DEFAULT_SOURCE -DLWIP_NETIF_LOOPBACK=1'
make -C "$port" "${args[@]}" "NETD_DIR=$dir"
cp "$out/bin/amd64_gen/l4f/"{android-network,android-net-client} build/
