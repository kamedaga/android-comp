#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
if [[ -x $cap/build/musl/bin/musl-gcc ]]; then export PATH="$cap/build/musl/bin:$PATH"; fi
case ${L4RE_ACCEL:-kvm} in
    kvm) accelerator=(-accel kvm -cpu host) ;;
    tcg) accelerator=(-accel tcg -cpu max) ;;
    *) echo "L4RE_ACCEL must be kvm or tcg" >&2; exit 1 ;;
esac
android=${ANDROID_NETWORK_DIR:-$PWD/build/android}
for name in socket cgroup map route external; do
    musl-gcc -static -no-pie -pthread -Os -Wall -Wextra -Werror \
        -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include \
        "tests/network/$name-linux.c" -o "build/$name-linux"
done
for suite in ${NETWORK_CASES:-netd android_network}; do
    nic=(-nic none)
    if [[ $suite == android_network ]]; then
        nic=(-netdev user,id=lan -device virtio-net-pci,netdev=lan,disable-legacy=on)
        coproc ECHO { python3 -u tests/network/echo.py; }
        read -r port <&"${ECHO[0]}"
        echo "$port" >build/echo.port
    fi
    make -C "$out" E=capcomp_${suite} elfimage "MODULES_LIST=$PWD/tests/network/modules.list" \
        "MODULE_SEARCH_PATH=$PWD/build:$lab/build/fiasco-amd64:$PWD/tests/network:$PWD/tests/network/stack:$PWD/launcher:$android"
    PYTHONPATH="$cap/tests/l4re" python3 tests/network/verify.py "$suite" \
        qemu-system-x86_64 -kernel "$out/images/l4re_capcomp_${suite}.elf" \
        -machine q35 "${accelerator[@]}" -m 512 -smp 1 -display none \
        -serial stdio -monitor none "${nic[@]}" -no-reboot
done
