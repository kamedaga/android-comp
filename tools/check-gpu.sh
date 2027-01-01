#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/paths.sh
if [[ -x $cap/build/musl/bin/musl-gcc ]]; then export PATH="$cap/build/musl/bin:$PATH"; fi
musl-gcc -static -no-pie -O2 -Wall -Wextra -Werror \
    -idirafter "/usr/include/$(gcc -dumpmachine)" -idirafter /usr/include \
    tests/gpu/gpu-linux.c -o build/gpu-linux
make -C "$out" E=capcomp_gpu elfimage "MODULES_LIST=$PWD/tests/gpu/modules.list" \
    "MODULE_SEARCH_PATH=$PWD/build:$lab/build/fiasco-amd64:$PWD/tests/gpu:$PWD/launcher:$out/bin/amd64_gen/l4f"
if [[ -n ${WAYLAND_DISPLAY:-} ]]; then
    export GDK_BACKEND=${GDK_BACKEND:-wayland}
fi
PYTHONPATH="$cap/tests/l4re" python3 - "$out/images/l4re_capcomp_gpu.elf" <<'PY'
from pathlib import Path
import re
import sys
from check import capture, require
log = capture(["qemu-system-x86_64", "-kernel", sys.argv[1], "-machine", "q35",
               "-accel", "kvm", "-cpu", "host", "-smp", "2", "-m", "1024",
               "-vga", "none", "-device", "virtio-gpu-gl-pci", "-display", "gtk,gl=on,show-cursor=on",
               "-serial", "stdio", "-monitor", "none", "-nic", "none", "-no-reboot"],
              Path("build/gpu.log"), 30)
counts = re.findall(r"GPU quota reached after (\d+) buffers, replacement succeeded", log)
require(len(counts) == 3 and len(set(counts)) == 1, "GPU grant not recovered across exits")
require("complete cases=1 failed=0" in log and "PASS: multi-pool" in log, "See build/gpu.log")
print(f"PASS: GPU exhaustion and SIGKILL recovery (3 runs, {counts[0]} full buffers each)")
print("PASS: multi-pool VirGL transfer and GEM mapping lifetime")
PY
