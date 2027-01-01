#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/paths.sh
root=$PWD
w=$root/build/cpu-profile
mkdir -p "$w"
unset CPU_SNAPSHOT
name=$1
mode=$2
[[ "$name" =~ ^[a-zA-Z0-9_-]+$ && ! -S "$w/home.sock" && ! -e "$w/$name.log" ]]
if pgrep -x qemu-system-x86 >/dev/null; then echo "Another QEMU is running"; exit 1; fi
bin=$out/bin/amd64_gen
kern="$lab/build/rcu-ipi/kernel"
path="$root/build:$kern:$root/boot:$root/launcher:$root/build/system:$root/build/graphics:$root/build/android:$bin/l4f"
modfile=$root/boot/modules.list
packer=$root/boot/modules.pl
case "$mode" in
    trace) path="$w:$path"; test -x "$w/capcomp-runtime" ;;
    control) ;;
    balance|place)
        opts='"--stats"'
        if [[ $mode = place ]]; then opts+=', "--place"'; fi
        mkdir -p "$w/$name"
        sed 's|"rom/scheduler-proxy")|"rom/scheduler-proxy", '"$opts"')|' boot/android.cfg >"$w/$name/android.cfg"
        path="$w/$name:$path"
        ;;
    fixed)
        before=$root/build/scheduling/fixed
        modfile=$before/modules.list
        packer=$before/modules.pl
        for file in android.cfg system.lua system-files.lua android-network.lua capcomp-runtime linux-comp.so android-comp.so binder-comp.so; do
          test -s "$before/$file"
        done
        path="$before:$path"
        ;;
    moe-3s|moe-8s|moe-server|moe-ready|moe-home) export CPU_SNAPSHOT=${mode#moe-} ;;
    *) exit 2;;
esac
modules=$(ARCH=amd64 perl -I"$src/tool/lib" "$packer" "$modfile" android "$path" "$w/config.bin")
[[ "$modules" == "$kern/fiasco "* ]]
cd "$w"
if [[ -n ${WAYLAND_DISPLAY:-} ]]; then
    export GDK_BACKEND=${GDK_BACKEND:-wayland}
fi
python3 "$root/bench/cpu/capture.py" "$name" taskset -c 16-23 qemu-system-x86_64 -name "Android CPU $mode" -kernel "$bin/plain/bootstrap" -initrd "$modules" -machine q35 -accel kvm -cpu host -m 10240 -smp 6 -vga none -device virtio-gpu-gl-pci -display gtk,gl=on,show-cursor=on -device virtio-tablet-pci -device virtio-keyboard-pci -serial stdio -monitor none -nic none -no-reboot -qmp "unix:home.sock,server=on,wait=off" >"$name.stdout" 2>&1 &
proc=$!
trap 'if [[ -S home.sock ]]; then timeout 4 python3 "$root/bench/cpu/qmp.py"; fi;wait "$proc" || :' EXIT
for n in {1..240};do
  sleep .5
  if ! kill -0 "$proc" 2>/dev/null; then tail -5 "$name.log";exit 1;fi
  if grep -aqE 'lua error:|\[android\] zygote exited|Kernel panic' "$name.log";then break;fi
  if [[ "$mode" = moe-* ]] && grep -aFm1 '[Thread] {moe} C=' "$name.log"; then exit 0;fi
  if grep -aq 'Displayed com.android.launcher3' "$name.log";then
    if [[ "$mode" != trace ]] || grep -aq 'CT done' "$name.log";then
      sleep .3
      grep -am1 'Displayed com.android.launcher3' "$name.log"
      exit 0
    fi
  fi
done
tail -6 "$name.log";exit 1
