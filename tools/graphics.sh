#!/usr/bin/env bash
set -euo pipefail
tools=$(cd "$(dirname "$0")" && pwd)
cd "$tools/.."
root=$PWD
source tools/paths.sh
if [[ -n ${ANDROID_GRAPHICS_DIR:-} ]]; then test -d "$ANDROID_GRAPHICS_DIR"; exit; fi
system=$(realpath "${ANDROID_FRAMEWORK_DIR:-$root/build/system}")
gpu=$root/drivers/gralloc
sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}
if [[ -z ${ANDROID_HOME:-}${ANDROID_SDK_ROOT:-} && -d $root/../Android/Sdk ]]; then sdk=$root/../Android/Sdk; fi
ndk=${ANDROID_NDK_HOME:-$sdk/ndk/29.0.14206865}
llvm="$ndk/toolchains/llvm/prebuilt/linux-x86_64"
compiler="$llvm/bin/x86_64-linux-android35-clang++"
[[ -x "$compiler" ]] || { echo 'Install NDK r29 or set ANDROID_NDK_HOME.' >&2; exit 1; }
export PATH="$PATH:/usr/sbin"
mkdir -p "$root/build"/{mesa/source,graphics}
cd "$root/build/mesa"
dest=$root/build/graphics
fetch() {
    local file=$1 digest=$2 url=$3
    if [[ ! -f "$file" ]]; then
        curl -fL --retry 2 "$url" -o "$file.part"
        mv "$file.part" "$file"
    fi
    echo "$digest  $file" | sha256sum -c -
}

if [[ ! -f source/.ready ]]; then
    fetch mesa.tar.xz 412df33a1bb3c785ed698555a3972118a37c458e7accf6ae53f4bb87b3db454a \
        https://archive.mesa3d.org/mesa-25.1.9.tar.xz
    tar xJf mesa.tar.xz -C source --strip-components=1
    touch source/.ready
fi
# ranchu が WRAP_HANDLE で作るプレビュー画像は stride が 0 で届く。
# このビルドの Mapper は stride == width の RGBA だけを受け付ける (Layout::valid_plane)。
platform=source/src/egl/drivers/dri2/platform_android.c
if grep -qF '.pixel_stride = buf->stride,' "$platform"; then
    sed -i 's/\.pixel_stride = buf->stride,/.pixel_stride = buf->stride ? buf->stride : buf->width,/' "$platform"
fi
grep -qF '.pixel_stride = buf->stride ? buf->stride : buf->width,' "$platform"
# libdrmが参照する、仮想PCIバス上の一台分の属性。
printf 'PCI_SLOT_NAME=0000:00:01.0\n' >"$dest"/pci-event
printf 'DEVNAME=dri/card0\n' >"$dest"/card-event
printf 'DEVNAME=dri/renderD128\n' >"$dest"/render-event
printf '0x1af4\n' >"$dest"/pci-vendor
printf '0x1050\n' >"$dest"/pci-device
printf '0x01\n' >"$dest"/pci-revision
if [[ ! -e libdrm-2.4.124/meson.build ]]; then
    fetch drm.txz ac36293f61ca4aafaf4b16a2a7afff312aa4f5c37c9fbd797de9e3c0863ca379 \
        https://dri.freedesktop.org/libdrm/libdrm-2.4.124.tar.xz
    tar xJf drm.txz
fi
if [[ ! -x env/bin/meson ]]; then
    python3 -m venv env
    env/bin/pip install meson==1.8.3 mako ply pyyaml packaging
fi
export PATH="$PWD/env/bin:$PATH"
cat > cross.new <<CROSS
[binaries]
c = '$llvm/bin/x86_64-linux-android35-clang'
cpp = '$compiler'
ar = '$llvm/bin/llvm-ar'
strip = '$llvm/bin/llvm-strip'
pkg-config = 'pkg-config'
[properties]
needs_exe_wrapper = true
pkg_config_libdir = '$PWD/install/lib/pkgconfig'
[host_machine]
system = 'android'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
CROSS
if ! cmp -s cross.new cross; then
    mv cross.new cross
fi
common=(--cross-file cross --prefix="$PWD/install" --libdir=lib --buildtype=release -Dauto_features=disabled)
if [[ ! -e drm/build.ninja ]]; then
    meson setup drm libdrm-2.4.124 "${common[@]}" -Dtests=false
fi
meson install -C drm >/dev/null
# NDK用のC++ランタイムを静的に含め、system側のlibc++.soと分ける。
# android-stubはリンク時専用。実行時には配布イメージのlibnativewindowなどを使う。
# libguiはAndroidのlibEGLにある拡張シンボルを使うので、Mesaと同名にしない。
suffix=(-Degl-lib-suffix=_mesa -Dgles-lib-suffix=_mesa)
if [[ ! -e obj/build.ninja ]]; then
    meson setup obj source "${suffix[@]}" "${common[@]}" -Dcpp_link_args=-static-libstdc++ \
        -Db_ndebug=true -Dgallium-drivers=virgl -Dvulkan-drivers=[] -Dplatforms=android \
        -Dandroid-stub=true -Dplatform-sdk-version=35 -Dllvm=disabled -Degl=enabled \
        -Dgbm=enabled -Dgles2=enabled -Dopengl=false -Dglx=disabled -Dshared-glapi=enabled \
        -Dglvnd=disabled -Ddri-drivers-path=/system/lib64 -Dshader-cache=disabled \
        -Dxmlconfig=disabled -Dbuild-tests=false
elif [[ ! -e install/lib/libEGL_mesa.so ]]; then
    meson configure obj "${suffix[@]}"
fi
ninja -C obj -j"${L4RE_JOBS:-8}"
meson install --no-rebuild -C obj >/dev/null
mesa_libs=(install/lib/{libdrm,libEGL_mesa,libGLESv2_mesa,libgallium_dri}.so)

cp -L "${mesa_libs[@]}" "$dest/"
# NDKにないMapperの公開C ABIだけをAOSPから取得する。
mkdir -p queue
if [[ ! -f queue/IMapper.h ]]; then
    url=https://android.googlesource.com/platform/hardware/interfaces/+/refs/heads/android16-release
    curl -fsSL --retry 2 "$url/graphics/mapper/stable-c/include/android/hardware/graphics/mapper/IMapper.h?format=TEXT" \
        | base64 -d > queue/IMapper.h.part
    mv queue/IMapper.h.part queue/IMapper.h
fi
echo '6ceeb9954652cc7fd3988a1e0ecb474f9be75fb59699a12e5c5b839cdf210442  queue/IMapper.h' | sha256sum -c -
cxx=("$compiler" -O2 -std=c++17 -static-libstdc++ -Wall -Wextra -I"$cap/linux"
     -isystem queue -isystem source/include/android_stub)
"${cxx[@]}" -shared -fPIC "$gpu/mapper.cc" -o "$dest"/mapper.virtio.so
drm=(-Iinstall/include -Iinstall/include/libdrm install/lib/libdrm.so)
"${cxx[@]}" "$gpu/allocator.cc" -Isource/src/virtio/virtio-gpu "${drm[@]}" "$system"/libbinder_ndk.so -o "$dest"/gralloc
