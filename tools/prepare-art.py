#!/usr/bin/env python3
"""同一ビルドの x86_64 Android から CC 用の ART イメージを生成する。"""
import argparse
import io
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tarfile
import tempfile
import zipfile
import zlib


# Android 16 の起動時にロードする APK。追加ライブラリはゲストに存在するものだけ。
# ユーザーのロック解除前は Settings の FallbackHome が HOME を担当する。
STARTUP_APPS = (
    ("system", "SettingsProvider", None),
    ("system", "Telecom", None),
    ("system", "FusedLocation", "com.android.location.provider"),
    ("system_ext", "SystemUI", None),
    ("system_ext", "Settings", "org.apache.http.legacy"),
    ("system_ext", "Launcher3QuickStep", None),
)


def targets(system):
    server, standalone = (system / "systemserver.classpath").read_text().splitlines()
    # ゲストの順序は Emulator の SYSTEMSERVERCLASSPATH と異なることがある。
    previous = []
    for jar in server.split(":"):
        mode = "speed-profile" if jar == "/system/framework/services.jar" else "speed"
        yield jar, f"PCL[{':'.join(previous)}]", mode
        previous.append(jar)
    if standalone:
        for jar in standalone.split(":"):
            yield jar, f"PCL[];PCL[{server}]", "speed"

    startup = {f"/{partition}/priv-app/{name}/{name}.apk":
               ("space" if partition == "system_ext" else "speed", library)
               for partition, name, library in STARTUP_APPS}
    for location in packaged_apps(system / "framework.tar"):
        mode, library = startup.pop(location, ("verify", None))
        libraries = (library,) if library else APP_LIBRARIES.get(Path(location).stem, ())
        yield location, loader_context(libraries), mode
    if startup:
        raise ValueError(f"Missing startup packages: {sorted(startup)}")


# Android 16 の PackageManager が組み立てる共有ライブラリの順序と依存関係。
# system image の全ライブラリがゲストにも公開されるとは限らない。
HTTP = "org.apache.http.legacy"
LEGACY = ("android.test.base", "android.hidl.manager-V1.0-java", "android.hidl.base-V1.0-java", HTTP)
APP_LIBRARIES = {
    "Camera2": (HTTP,),
    "Dialer": (HTTP,),
    "HealthConnectController": (HTTP,),
    "PermissionController": (HTTP,),
    "messaging": LEGACY,
    "Gallery2": LEGACY,
    "Browser2": ("android.test.base", "android.test.mock", "android.test.runner"),
}


def loader_context(libraries):
    def library(name):
        entry = f"PCL[/system/framework/{name}.jar]"
        if name == "android.test.runner":
            entry += "{PCL[/system/framework/android.test.base.jar]#PCL[/system/framework/android.test.mock.jar]}"
        return entry

    if not libraries:
        return "PCL[]"
    return "PCL[]{" + "#".join(map(library, libraries)) + "}"


def packaged_apps(source):
    # リソースのみの APK には dex2oat の入力がない。後付けの APK は
    # このアーカイブには含まれず、実機上の ART Service が処理する。
    with tarfile.open(source) as archive:
        for item in archive:
            name = item.name.removesuffix(".z")
            if not name.endswith(".apk"):
                continue
            data = archive.extractfile(item).read()
            if item.name.endswith(".z"):
                data = zlib.decompress(data[4:])
            with zipfile.ZipFile(io.BytesIO(data)) as apk:
                if "classes.dex" in apk.namelist():
                    yield "/" + name


def oat_path(location):
    path = Path(location)
    if not path.is_absolute() or ".." in path.parts:
        raise ValueError(f"Invalid dex location: {location}")
    if location.startswith("/apex/") and path.suffix == ".jar":
        # 読み取り専用の APEX に属する JAR は /system 側の事前生成物を参照する。
        name = location[1:].replace("/", "@") + "@classes.odex"
        return Path("system/framework/oat/x86_64") / name
    return path.relative_to("/").parent / "oat/x86_64" / path.with_suffix(".odex").name


def build_checker(output):
    tools = Path(__file__).resolve().parent
    cap = Path(os.getenv("CAPCOMP_DIR", tools.parent / "capcomp")).resolve()
    zydis = cap / "build/zydis"
    subprocess.run([
        "cc", "-std=c11", "-O2", "-I", cap / "linux", "-I", zydis / "include",
        "-I", zydis / "src", "-I", zydis / "dependencies/zycore/include",
        "-DZYDIS_STATIC_BUILD", "-DZYAN_STATIC_BUILD", "-DZYDIS_MINIMAL_MODE",
        "-DZYDIS_DISABLE_ENCODER", "-DZYDIS_DISABLE_FORMATTER",
        tools / "check-art.c", cap / "linux/scan.c",
        *(zydis / "src" / f"{name}.c" for name in ("Decoder", "DecoderData", "SharedData", "Register")),
        "-o", output,
    ], check=True)


def compile_dex(adb, remote, root, checker, location, context, mode):
    relative = oat_path(location)
    odex = root / relative
    odex.parent.mkdir(parents=True, exist_ok=True)
    output = f"{remote}/out/{relative}"
    args = ["/apex/com.android.art/bin/dex2oat64", "--runtime-arg", "-Xgc:CC",
            f"--boot-image={remote}/boot.art", f"--dex-file={location}", f"--oat-file={output}",
            f"--class-loader-context={context}", "--instruction-set=x86_64",
            "--copy-dex-files=false", "--force-determinism"]
    if mode == "speed-profile":
        args.append(f"--profile-file={location}.prof")
    # インライン展開で命令の変位も変わる。ローダーの判定条件は緩めず、
    # 判定不能なコードを生成した場合だけ展開量を変えて再コンパイルする。
    for limit in (8, 4, 0, 12, 16):
        command = shlex.join([*args, f"--compiler-filter={mode}", f"--inline-max-code-units={limit}"])
        command += ' --runtime-arg "-Xbootclasspath:$BOOTCLASSPATH"'
        directory = shlex.quote(f"{remote}/out/{relative.parent}")
        subprocess.run([*adb, "shell", f"mkdir -p {directory} && {command}"], check=True)
        subprocess.run([*adb, "pull", output, odex], check=True, capture_output=True)
        check = [checker, "--verify"] if mode == "verify" else [checker]
        status = subprocess.run([*check, odex]).returncode
        if status == 1:
            continue
        if status != 0:
            raise ValueError(f"Cannot inspect {odex.name}")
        subprocess.run([*adb, "pull", output.removesuffix(".odex") + ".vdex",
                        odex.with_suffix(".vdex")], check=True, capture_output=True)
        print(f"{location}: {mode}, inline limit {limit}", flush=True)
        return
    raise ValueError(f"No compatible compiled code for {location}")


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
        for image in sorted(images.rglob("*")):
            if not image.is_file():
                continue
            data = image.read_bytes()
            if not data:
                raise ValueError(f"Empty {image.name}")
            add(str(image.relative_to(images)), data)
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
    boot, dex = (system / "framework.classpath").read_text().splitlines()
    if (shell("getprop ro.product.cpu.abi") != "x86_64"
            or shell("getprop ro.build.fingerprint") != props["ro.build.fingerprint"]
            or shell('echo "$BOOTCLASSPATH"') != boot
            or shell('echo "$DEX2OATBOOTCLASSPATH"') != dex):
        raise SystemExit("Android ABI, build fingerprint or dex2oat classpath mismatch")

    target = system / "art"
    target.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target) as tmp:
        checker = Path(tmp) / "check-art"
        build_checker(checker)
        images = Path(tmp) / "images"
        boot_dir = images / "system/framework/x86_64"
        boot_dir.mkdir(parents=True)
        remote = shell("mktemp -d /data/local/tmp/capcomp-XXXXXX")
        if not re.fullmatch(r"/data/local/tmp/capcomp-[A-Za-z0-9]+", remote):
            raise SystemExit("Cannot create dex2oat working directory")
        try:
            # 配布版の UFFD GC と異なり、ゲストは concurrent copying GC を使う。
            script = r'''
set -eu
mkdir "$1/x86_64"
cd "$1/x86_64"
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
                subprocess.run([*adb, "pull", f"{remote}/x86_64/{name}", boot_dir], check=True)
            subprocess.run([checker, boot_dir / "boot.oat"], check=True)
            for location, context, mode in targets(system):
                compile_dex(adb, remote, images, checker, location, context, mode)
        finally:
            shell(f"rm -rf {remote}")

        output = Path(tmp) / source.name
        write_framework(source, output, images)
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
