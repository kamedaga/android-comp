#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
make -C tests/launcher O="$out" L4DIR="$src"
cp "$out/bin/amd64_gen/l4f/android-test-launcher" build/
if [[ -x $cap/build/musl/bin/musl-gcc ]]; then export PATH="$cap/build/musl/bin:$PATH"; fi
case ${L4RE_ACCEL:-kvm} in
    kvm) accelerator=(-accel kvm -cpu host) ;;
    tcg) accelerator=(-accel tcg -cpu max) ;;
    *) echo "L4RE_ACCEL must be kvm or tcg" >&2; exit 1 ;;
esac
for suite in binder android launcher; do
    musl-gcc -static -no-pie -pthread -O2 -Wall -Wextra -Werror \
        -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include \
        tests/${suite}-linux.c -o build/${suite}-linux
    make -C "$out" E=capcomp_${suite} elfimage "MODULES_LIST=$PWD/tests/modules.list" \
        "MODULE_SEARCH_PATH=$PWD/build:$lab/build/fiasco-amd64:$PWD/tests:$PWD/launcher"
    PYTHONPATH="$cap/tests/l4re" python3 tests/check_${suite}.py \
        qemu-system-x86_64 -kernel "$out/images/l4re_capcomp_${suite}.elf" \
        -machine q35 "${accelerator[@]}" -m 512 -smp 1 -display none \
        -serial stdio -monitor none -nic none -no-reboot
done
