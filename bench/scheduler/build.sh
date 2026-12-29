#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/paths.sh
dir=$PWD/build/scheduling
mkdir -p "$dir"
cc=$cap/build/musl/bin/musl-gcc
for app in work share binder-bench; do
    source_file=bench/scheduler/$app.c
    if [[ $app = binder-bench ]]; then source_file=bench/binder/load/main.c; fi
    "$cc" -static -no-pie -O2 -pthread -Wall -Wextra -Werror -Itests \
        -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include "$source_file" -o "$dir/$app"
    mkdir -p "$dir/$app-root/dev"
    cp "$dir/$app" "$dir/$app-root/init"
    (cd "$dir/$app-root" && printf 'dev\ninit\n' | cpio -o -H newc --owner=0:0 >"../$app.cpio")
done
