#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
bin=$out/bin/amd64_gen
system=${ANDROID_FRAMEWORK_DIR:-$PWD/build/system}
gpu=${ANDROID_GRAPHICS_DIR:-$PWD/build/graphics}
net=${ANDROID_NETWORK_DIR:-$PWD/build/android}
path="$lab/build/fiasco-amd64:$PWD/build:$PWD/boot:$PWD/launcher:$system:$gpu:$net:$bin/l4f"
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
opts=()
if [[ -n ${ANDROID_QMP:-} ]]; then opts+=(-qmp "unix:$ANDROID_QMP,server=on,wait=off"); fi
exec qemu-system-x86_64 -kernel "$bin/plain/bootstrap" -initrd "$modules" \
    -machine q35 "${accel[@]}" -m "${L4RE_ACTIVITY_RAM_MIB:-12288}" -smp "${L4RE_ACTIVITY_CPUS:-6}" \
    -vga none -device virtio-gpu-gl-pci -display "$backend,gl=on,show-cursor=on" \
    -device virtio-tablet-pci -device virtio-keyboard-pci -serial stdio -monitor none -nic none -no-reboot "${opts[@]}"
