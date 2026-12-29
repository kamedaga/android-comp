#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/paths.sh
repo=$PWD
sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$repo/../Android/Sdk}}
ndk=${ANDROID_NDK_HOME:-$sdk/ndk/29.0.14206865}
compiler=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/x86_64-linux-android35-clang
kernel=${FIASCO_DIR:-$lab/build/fiasco-amd64}
bin=$out/bin/amd64_gen
work=$repo/build/runtime-bench
mkdir -p "$work"
cd "$work"
java -m jdk.compiler/com.sun.tools.javac.Main -source 8 -target 8 -Xlint:-options \
    -d . "$repo/bench/runtime/Bench.java"
"$sdk/build-tools/36.0.0/d8" --min-api 35 --output bench.jar Bench.class 'Bench$Worker.class'
"$compiler" -O2 -Wall -fPIC -shared "$repo/bench/runtime/bench.c" -o libbench.so
python3 "$repo/bench/runtime/prepare.py"
path="$work:$kernel:$repo/build:$repo/boot:$repo/launcher:$repo/build/system:$repo/build/graphics:$repo/build/android:$bin/l4f"
ARCH=amd64 ANDROID_ART_IMAGE=1 perl -I"$src/tool/lib" "$repo/boot/modules.pl" \
    "$repo/boot/modules.list" android "$path" "$work/config.bin" >modules
ln -sf "$bin/plain/bootstrap" bootstrap
sha256sum bench.jar libbench.so >bench.sha
