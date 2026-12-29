#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/paths.sh
export cap w="$PWD/build/cpu-profile" L4RE_LAB_DIR="$lab"
mkdir -p "$w"
python3 bench/cpu/instrument.py
bash "$w/source/tools/build.sh" "$PWD/build/binder-comp.so" "$PWD/build/android-comp.so"
cp "$w/source/build/capcomp-cpu-runtime" "$w/capcomp-runtime"
cp "$w/source/build/linux-comp.so" "$w/"
