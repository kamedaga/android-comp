#!/usr/bin/env bash
# Fuchxia の配布 crate を L4Re のネイティブ staticlib にする。
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh

version=1.97.1
target=x86_64-unknown-l4re-uclibc
tools=$lab/build/netstack-rust
export CARGO_HOME=$tools/cargo RUSTUP_HOME=$tools/rustup
export PATH="$CARGO_HOME/bin:$PATH" RUSTUP_TOOLCHAIN=$version
mkdir -p "$tools" "$lab/downloads" build/network
fetch() {
    local path=$1 url=$2 hash=$3
    if [[ ! -f $path ]]; then
        curl -fsSL --retry 3 "$url" -o "$path.part"
        printf '%s  %s\n' "$hash" "$path.part" | sha256sum -c -
        mv "$path.part" "$path"
    fi
    printf '%s  %s\n' "$hash" "$path" | sha256sum -c --quiet -
}

if [[ ! -x $CARGO_HOME/bin/rustup ]]; then
    fetch "$tools/rustup-init" \
        https://static.rust-lang.org/rustup/archive/1.29.4/x86_64-unknown-linux-gnu/rustup-init \
        dd881cd289f588cae10e098b675fe77e2dc66cba7246a2ef2381f33a0f363c13
    chmod +x "$tools/rustup-init"
    "$tools/rustup-init" -y --no-modify-path --profile minimal --default-toolchain none
fi
if ! rustc --version >/dev/null 2>&1 || [[ ! -d $(rustc --print sysroot)/lib/rustlib/src/rust/library ]]; then
    rustup toolchain install "$version" --profile minimal --component rust-src
fi

# std と libc の L4Re 向け定義を専用のコピーで揃える。ホストのツールチェーンは変更しない。
patchfile=network/stack/l4re-std.patch
key=$(sha256sum "$patchfile" | cut -d' ' -f1)
port=$tools/$version-$key
if [[ ! -d $port ]]; then
    archive=$lab/downloads/libc-0.2.185.crate
    fetch "$archive" https://static.crates.io/crates/libc/libc-0.2.185.crate \
        52ff2c0fe9bc6cb6b14a0592c2ff4fa9ceb83eea9db979b0487cd054946a2b8f
    tmp=$(mktemp -d "$tools/port.XXXXXXXX")
    cp -R "$(rustc --print sysroot)/lib/rustlib/src/rust/library" "$tmp/library"
    mkdir "$tmp/libc"
    tar -xzf "$archive" --strip-components=1 -C "$tmp/libc"
    (cd "$tmp" && git apply --whitespace=nowarn -) <"$patchfile"
    mv -T "$tmp" "$port"
fi
export RUSTC_BOOTSTRAP=1 __CARGO_TESTS_ONLY_SRC_ROOT="$port/library"
export CARGO_TARGET_DIR="$PWD/build/network/rust/$key"
export RUSTFLAGS='--cfg getrandom_backend="rdrand" -C no-redzone=yes -C force-frame-pointers=yes'
features=()
if [[ ${1:-} == check ]]; then features=(--features integration); fi
cargo build --locked --release --target "$target" -Zbuild-std=std,panic_abort \
    --manifest-path network/stack/Cargo.toml "${features[@]}"
lib="$CARGO_TARGET_DIR/$target/release/libandroid_netstack.a"
dest=build/network/libandroid_netstack${1:+-$1}.a
cmp -s "$lib" "$dest" || cp "$lib" "$dest"
