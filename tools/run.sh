#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
bin=$out/bin/amd64_gen
system=${ANDROID_FRAMEWORK_DIR:-$PWD/build/system}
# Use prebuilt ART only for the framework it was generated from.
if [[ ! -v ANDROID_ART_IMAGE && -s $system/art/framework.tar &&
      $system/art/framework.tar -nt $system/framework.tar ]]; then
    export ANDROID_ART_IMAGE=1
fi
gpu=${ANDROID_GRAPHICS_DIR:-$PWD/build/graphics}
net=${ANDROID_NETWORK_DIR:-$PWD/build/android}
kernel=${FIASCO_DIR:-${RCU_BUILD_DIR:-$lab/build/rcu-ipi}/kernel}
if [[ -z ${FIASCO_DIR:-} ]]; then
    builder="$lab/patches/rcu-ipi-26.09.0/build.sh"
    if [[ ! -s $kernel/fiasco && -f $builder ]]; then
        bash "$builder" kernel
    fi
    if [[ ! -s $kernel/fiasco && -z ${RCU_BUILD_DIR:-} ]]; then
        echo "RCU-IPI kernel unavailable, using stock Fiasco.OC" >&2
        kernel="$lab/build/fiasco-amd64"
    elif ! grep -qx CONFIG_RCU_IPI=y "$kernel/globalconfig.out"; then
        echo "Expected CONFIG_RCU_IPI=y in $kernel/globalconfig.out" >&2
        exit 1
    fi
fi
[[ -s $kernel/fiasco ]] || { echo "Missing kernel: $kernel/fiasco" >&2; exit 1; }
path="$kernel:$PWD/build:$PWD/boot:$PWD/launcher:$system:$gpu:$net:$bin/l4f"
modules=$(ARCH=amd64 perl -I"$src/tool/lib" boot/modules.pl "$PWD/boot/modules.list" android "$path" "$PWD/build/config.bin")
case ${ANDROID_LOG:-boot} in
  boot) ;;
  compact|full) printf '%s-log 1\n1' "$ANDROID_LOG" >>build/config.bin ;;
  *) echo 'ANDROID_LOG must be boot, compact or full' >&2; exit 2 ;;
esac
case ${L4RE_ACCEL:-kvm} in
  kvm) accel=(-accel kvm -cpu host) ;;
  tcg) accel=(-accel tcg -cpu max) ;;
  *) echo "Invalid L4RE_ACCEL" >&2; exit 1 ;;
esac
backend=${L4RE_GPU_DISPLAY:-gtk}
# XWayland の表示待ちで QEMU のメインループが止まる環境がある。
if [[ $backend == gtk && -n ${WAYLAND_DISPLAY:-} ]]; then
    export GDK_BACKEND=${GDK_BACKEND:-wayland}
fi
opts=()
case ${ANDROID_STORAGE:-f2fs} in
  f2fs)
    image=${ANDROID_DATA_IMAGE:-$PWD/build/userdata.img}
    if [[ ! -e $image ]]; then bash tools/userdata.sh "$image" "$system"; fi
    [[ -f $image && -s $image ]] || { echo "Invalid userdata image: $image" >&2; exit 1; }
    opts+=(-drive "if=none,id=userdata,format=raw,cache=none,file=$image"
           -device virtio-blk-pci,drive=userdata,disable-legacy=on)
    ;;
  ram) ;;
  *) echo "ANDROID_STORAGE must be f2fs or ram" >&2; exit 2 ;;
esac
if [[ -n ${ANDROID_QMP:-} ]]; then opts+=(-qmp "unix:$ANDROID_QMP,server=on,wait=off"); fi
# Q35 routes slot 1b to IRQ 16. Automatic placement shares INTx with the GPU
# or disk, and the two independent driver tasks cannot bind the same line.
exec qemu-system-x86_64 -kernel "$bin/plain/bootstrap" -initrd "$modules" \
    -machine q35 "${accel[@]}" -m "${L4RE_ACTIVITY_RAM_MIB:-12288}" -smp "${L4RE_ACTIVITY_CPUS:-6}" \
    -vga none -device virtio-gpu-gl-pci -display "$backend,gl=on,show-cursor=on" \
    -netdev user,id=lan -device virtio-net-pci,netdev=lan,disable-legacy=on,addr=1b.0 \
    -device virtio-tablet-pci -device virtio-keyboard-pci -serial stdio -monitor none -no-reboot "${opts[@]}"
