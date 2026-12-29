#!/usr/bin/env python3
"""同一ビルドの x86_64 Android から CC 用の ART イメージを生成する。"""
import argparse
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import zlib


def write_framework(source, output, images):
    # copy_in がページ単位で共有できるよう、ヘッダ直後を 4 KiB 境界に置く。
    with tarfile.open(output, "w", format=tarfile.USTAR_FORMAT) as archive:
        def add(name, data):
            block = tarfile.BLOCKSIZE
            if (archive.offset + block) % 4096:
                pad = tarfile.TarInfo(f"__pad/{archive.offset}")
                pad.size = -(archive.offset + 2 * block) % 4096
                archive.addfile(pad, io.BytesIO(bytes(pad.size)))
            entry = tarfile.TarInfo(name)
            entry.size = len(data)
            archive.addfile(entry, io.BytesIO(data))

        with tarfile.open(source) as original:
            for item in original:
                if not item.isfile() or item.name.startswith("__pad/"):
                    raise ValueError(f"Unexpected framework entry: {item.name}")
                data = original.extractfile(item).read()
                if item.name.endswith(".z"):
                    size = int.from_bytes(data[:4], "little")
                    data = zlib.decompress(data[4:])
                    if len(data) != size:
                        raise ValueError(f"Invalid decompressed size: {item.name}")
                add(item.name.removesuffix(".z"), data)
        for image in images:
            data = image.read_bytes()
            if not data:
                raise ValueError(f"Empty {image.name}")
            add(f"system/framework/x86_64/{image.name}", data)
    if output.stat().st_size > 1 << 30:
        raise ValueError("framework.tar exceeds the 1 GiB archive limit")


def prepare(system, serial):
    if not shutil.which("adb"):
        raise SystemExit("Add Android SDK platform-tools to PATH to run adb")
    source = system / "framework.tar"
    if not source.is_file():
        raise SystemExit("Run make android first")
    adb = ["adb", "-s", serial]

    def shell(command):
        return subprocess.check_output([*adb, "shell", command], text=True).strip()

    props = dict(line.split("=", 1) for line in (system / "build.prop").read_text().splitlines()
                 if "=" in line and not line.startswith("#"))
    dex = (system / "framework.classpath").read_text().splitlines()[1]
    if (shell("getprop ro.product.cpu.abi") != "x86_64"
            or shell("getprop ro.build.fingerprint") != props["ro.build.fingerprint"]
            or shell('echo "$DEX2OATBOOTCLASSPATH"') != dex):
        raise SystemExit("Android ABI, build fingerprint or dex2oat classpath mismatch")

    target = system / "art"
    target.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target) as tmp:
        remote = shell("mktemp -d /data/local/tmp/capcomp-XXXXXX")
        if not re.fullmatch(r"/data/local/tmp/capcomp-[A-Za-z0-9]+", remote):
            raise SystemExit("Cannot create dex2oat working directory")
        try:
            # 配布版の UFFD GC と異なり、ゲストは concurrent copying GC を使う。
            script = r'''
set -eu
cd "$1"
set --
IFS=:
for jar in $DEX2OATBOOTCLASSPATH; do set -- "$@" "--dex-file=$jar"; done
/apex/com.android.art/bin/dex2oat64 --runtime-arg -Xgc:CC \
    --runtime-arg -Xms64m --runtime-arg -Xmx512m \
    --runtime-arg "-Xbootclasspath:$DEX2OATBOOTCLASSPATH" "$@" \
    --image="$PWD/boot.art" --oat-file="$PWD/boot.oat" --base=0x40000000 \
    --instruction-set=x86_64 --compiler-filter=speed-profile \
    --profile-file=/system/etc/boot-image.prof --profile-file=/apex/com.android.art/etc/boot-image.prof \
    --single-image --force-determinism --copy-dex-files=false
'''
            subprocess.run([*adb, "shell", "sh", "-s", "--", remote], input=script, text=True, check=True)
            files = ["boot.art", "boot.oat", "boot.vdex"]
            for name in files:
                subprocess.run([*adb, "pull", f"{remote}/{name}", tmp], check=True)
        finally:
            shell(f"cd {remote} && rm -f boot.art boot.oat boot.vdex && rmdir {remote}")

        output = Path(tmp) / source.name
        write_framework(source, output, [Path(tmp) / name for name in files])
        output.replace(target / "framework.tar")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial", help="adb serial of a matching Android emulator")
    system = Path(os.getenv("ANDROID_FRAMEWORK_DIR", Path(__file__).resolve().parents[1] / "build/system"))
    try:
        prepare(system, parser.parse_args().serial)
    except (OSError, ValueError, zlib.error, subprocess.CalledProcessError, tarfile.TarError) as error:
        raise SystemExit(str(error)) from error
    print(f"Created {system / 'art/framework.tar'}")
