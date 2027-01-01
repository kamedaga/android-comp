"""Android 16 x86_64 SDK イメージからネットワーク試験用の ROM ファイルを作る。"""
import io
from pathlib import Path
import re
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile


def read(image, name):
    return subprocess.check_output(["debugfs", "-R", "cat " + name, image], stderr=subprocess.DEVNULL)


def extract_system(image, output):
    # API 36 default x86_64 rev.2 の system パーティション。
    start = 3 * 1024 * 1024
    with image.open("rb") as f:
        f.seek(start + 1024)
        header = f.read(64)
    if header[56:58] != b"\x53\xef":
        sys.exit(f"Unsupported Android system image layout: {image}")
    blocks, shift = struct.unpack_from("<I16xI", header, 4)
    if shift > 6 or start + blocks * (1024 << shift) > image.stat().st_size:
        sys.exit("Invalid system partition size")
    subprocess.run(["dd", f"if={image}", f"of={output}", "bs=1M", "iflag=skip_bytes,count_bytes",
                    f"skip={start}", f"count={blocks * (1024 << shift)}", "status=none"], check=True)


def apex(system, name, suffix):
    path = "/system/apex/com.android." + name + suffix
    data = read(system, path)
    if suffix == ".capex":
        with zipfile.ZipFile(io.BytesIO(data)) as outer:
            data = outer.read("original_apex")
    target = system.parent / (name + ".img")
    with zipfile.ZipFile(io.BytesIO(data)) as package:
        target.write_bytes(package.read("apex_payload.img"))
    return target


def package(target, programs, images, shared, dlopen=()):
    # 実行ファイルと共有の bionic ライブラリは ROM、残りの DT_NEEDED は Task ごとの tar。
    pending = [*programs, *dlopen]
    seen = set(shared)
    with tarfile.open(target, "w", format=tarfile.USTAR_FORMAT) as archive:
        while pending:
            name = pending.pop()
            if name in seen:
                continue
            seen.add(name)
            if name in programs:
                file = target.parent / name
            else:
                for image, prefix in images:
                    data = read(image, prefix + name)
                    if data:
                        break
                if not data:
                    sys.exit(f"Missing Android library: {name}")
                entry = tarfile.TarInfo("system/lib64/" + name)
                entry.size = len(data)
                archive.addfile(entry, io.BytesIO(data))
                file = images[0][0].parent / name
                file.write_bytes(data)
            elf = subprocess.check_output(["readelf", "-dW", file], text=True)
            pending.extend(re.findall(r"\(NEEDED\).*?\[([a-zA-Z0-9_.+@-]+)\]", elf))


def map_names(objects):
    names = []
    for obj in objects:
        sections = subprocess.check_output(["readelf", "-SW", obj], text=True)
        index = re.search(r"\[\s*(\d+)\] maps\s", sections).group(1)
        symbols = subprocess.check_output(["readelf", "-sW", obj], text=True)
        for line in symbols.splitlines():
            fields = line.split()
            if len(fields) == 8 and fields[3] == "OBJECT" and fields[6] == index:
                names.append(fields[7])
    if not names or len({name[:15] for name in names}) != len(names):
        sys.exit("Empty or ambiguous BPF map names")
    return names


def prepare(image, dest, system):
    extract_system(image, system)
    runtime = apex(system, "runtime", ".apex")
    tether = apex(system, "tethering", ".capex")
    resolv = apex(system, "resolv", ".capex")
    stats = apex(system, "os.statsd", ".apex")
    crypto = apex(system, "conscrypt", ".capex")

    def put(source, name):
        data = read(source, name)
        if not data:
            sys.exit(f"Missing Android file: {name}")
        (dest / Path(name).name).write_bytes(data)

    put(runtime, "/bin/linker64")
    shared = {"ld-android.so"}
    for lib in ("libc", "libm", "libdl", "libdl_android"):
        put(runtime, "/lib64/bionic/" + lib + ".so")
        shared.add(lib + ".so")
    for lib in ("libbinder", "libbinder_ndk", "libbase", "libutils", "libcutils", "libvndksupport",
                "libapexsupport", "liblog", "libc++", "libselinux", "libpcre2", "libpackagelistparser", "libz"):
        put(system, "/system/lib64/" + lib + ".so")
        shared.add(lib + ".so")
    for name in ("netd", "iptables", "bpfloader"):
        put(system, "/system/bin/" + name)
    put(system, "/system/etc/init/netbpfload.rc")
    for name in ("/bin/netbpfload", "/bin/for-system/clatd", "/etc/bpf/netd_shared/netd.o",
                 "/etc/bpf/net_shared/clatd.o"):
        put(tether, name)
    libs = [(system, "/system/lib64/"), (resolv, "/lib64/"), (tether, "/lib64/"),
            (stats, "/lib64/"), (crypto, "/lib64/")]
    package(dest / "netd.tar", ["netd", "iptables"], libs, shared,
            dlopen=("libcom.android.tethering.dns_helper.so",))
    package(dest / "netbpfload.tar", ["netbpfload", "bpfloader"], libs, shared)
    names = map_names([dest / "netd.o", dest / "clatd.o"])
    (dest / "netd.maps").write_text("\n".join(names) + "\n")
    props = read(system, "/system/build.prop").decode().splitlines()
    keys = {"ro.product.cpu.abi", "ro.build.type", "ro.build.tags", "ro.build.version.sdk",
            "ro.build.version.sdk_full", "ro.build.version.release", "ro.build.version.codename",
            "ro.build.version.release_or_codename", "ro.build.version.security_patch"}
    (dest / "build.prop").write_text("".join(line + "\n" for line in props if line.partition("=")[0] in keys))


if __name__ == "__main__":
    image, dest = map(Path, sys.argv[1:])
    dest.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest) as tmp:
        prepare(image, dest, Path(tmp) / "system.ext4")
