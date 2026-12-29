#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD
w=$root/build/cpu-profile
mkdir -p "$w"
name=$1
[[ "$name" =~ ^[a-zA-Z0-9_-]+$ && ! -e "$w/$name.log" ]]
if pgrep -x qemu-system-x86 >/dev/null; then echo "Another QEMU is running"; exit 1; fi
export ANDROID_SDK_ROOT=${sdk:-$root/../Android/Sdk}
export ANDROID_AVD_HOME=$w/$name.avd-home QT_QPA_PLATFORM=xcb
dir=$ANDROID_AVD_HOME/CPU_Trace.avd
mkdir "$ANDROID_AVD_HOME" "$dir"
printf 'avd.ini.encoding=UTF-8\npath=%s\ntarget=android-36\n' "$dir" > "$ANDROID_AVD_HOME/CPU_Trace.ini"
cat > "$dir/config.ini" <<'INI'
abi.type=x86_64
hw.cpu.arch=x86_64
hw.cpu.ncore=6
hw.ramSize=10240
hw.lcd.width=960
hw.lcd.height=540
hw.lcd.density=160
hw.gpu.enabled=yes
hw.gpu.mode=host
hw.keyboard=yes
hw.mainKeys=no
disk.dataPartition.size=10G
image.sysdir.1=system-images/android-36/default/x86_64/
tag.id=default
target=android-36
skin.name=960x540
skin.path=960x540
INI
cd "$w"
python3 "$root/bench/cpu/capture.py" "$name" taskset -c 16-23 "$ANDROID_SDK_ROOT/emulator/emulator" -avd CPU_Trace -port 5580 -no-snapshot -no-audio -no-metrics -gpu host -accel on -cores 6 -memory 10240 -logcat '*:I' -qemu -qmp "unix:$name.qmp,server,nowait" >"$name.stdout" 2>&1 &
proc=$!
finish() {
  if kill -0 "$proc" 2>/dev/null && [[ -s "$name.pid" ]]; then
    kill -TERM "$(cat "$name.pid")" || :
  fi
  wait "$proc" || :
}
trap finish EXIT
for n in {1..160}; do
  sleep .5
  if ! kill -0 "$proc" 2>/dev/null; then break; fi
  if grep -am1 'Displayed com.android.launcher3' "$name.log";then sleep .5;exit 0; fi
done
tail -5 "$name.log"; exit 1
