"""Check the Android 16 ART archive offline against the packaged JARs and APKs."""
import argparse
from collections import Counter
import io
import os
from pathlib import Path
import re
import runpy
import struct
import tarfile
import xml.etree.ElementTree as ET
import zipfile


ROOT = Path(__file__).resolve().parents[1]
PREPARE = runpy.run_path(str(ROOT / "tools/prepare-art.py"))


def dex_checksums(data):
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        count = sum(bool(re.fullmatch(r"classes\d*\.dex", name)) for name in archive.namelist())
        assert count, "Missing classes.dex"
        names = ["classes.dex"] + [f"classes{i}.dex" for i in range(2, count + 1)]
        return b"".join(struct.pack("<I", archive.getinfo(name).CRC) for name in names)


def check(system):
    plans = list(PREPARE["targets"](system))
    with tarfile.open(system / "art/framework.tar") as archive:
        names = archive.getnames()
        assert len(set(names)) == len(names)
        for entry in archive:
            if not entry.name.startswith("__pad/"):
                assert entry.offset_data % 4096 == 0, entry.name

        # The Android 16 ConnectivityService consults the Tethering APEX even
        # for ordinary INTERNET apps. Missing compat rules change LAN access.
        config = ("apex/com.android.tethering/etc/compatconfig/"
                  "connectivity-platform-compat-config.xml")
        xml = archive.extractfile(config).read()
        assert ET.fromstring(xml).find("compat-change[@name='RESTRICT_LOCAL_NETWORK']") is not None

        boot = archive.extractfile("system/framework/x86_64/boot.art").read(32)
        assert boot[:8] == b"art\n118\0"
        count, checksum = struct.unpack_from("<I8xI", boot, 12)
        image = f"i;{count}/{checksum:08x}:".encode()
        bootclasspath = (system / "framework.classpath").read_text().splitlines()[0]
        for location, context, mode in plans:
            path = PREPARE["oat_path"](location)
            header = archive.extractfile(str(path)).read(32768)

            if mode == "verify":
                phoff, = struct.unpack_from("<Q", header, 32)
                size, count = struct.unpack_from("<HH", header, 54)
                for i in range(count):
                    kind, flags = struct.unpack_from("<II", header, phoff + i * size)
                    assert kind != 1 or not flags & 1, f"Executable verify ODEX: {location}"

            def field(key):
                return header.split(b"\0" + key + b"\0", 1)[1].split(b"\0", 1)[0]

            assert field(b"bootclasspath-checksums").startswith(image), location
            assert field(b"bootclasspath").decode() == bootclasspath, location
            assert field(b"concurrent-copying") == b"true", location
            assert field(b"compiler-filter").decode() == mode, location
            assert re.sub(r"\*\d+", "", field(b"classpath").decode()) == context, location

            # VDEX 027 の先頭セクションには classes*.dex の CRC が格納される。
            vdex = archive.extractfile(str(path.with_suffix(".vdex"))).read()
            assert vdex[:8] == b"vdex027\0", location
            kind, start, size = struct.unpack_from("<III", vdex, 12)
            assert kind == 0, location
            dex = archive.extractfile(location.removeprefix("/")).read()
            assert vdex[start:start + size] == dex_checksums(dex), location
    print(f"PASS: {len(plans)} ODEX/VDEX pairs, boot image, classpaths and DEX checksums")
    return image


def check_data(data, image):
    """Check an offline /data tree after the ART background job."""
    profiles = data / "misc/profiles"
    refs = list((profiles / "ref").glob("*/primary.prof"))
    assert refs, "No reference profiles"
    for profile in [*refs, *(profiles / "cur/0").glob("*/primary.prof")]:
        # ART may truncate a current profile after merging it.
        if not profile.stat().st_size and profile.parent.parent.name != "ref":
            continue
        with profile.open("rb") as stream:
            assert stream.read(8) == b"pro\0" b"015\0", profile

    filters = Counter()
    for oat in (data / "dalvik-cache/x86_64").glob("*@classes.dex"):
        with oat.open("rb") as stream:
            header = stream.read(32768)
        assert header.startswith(b"\x7fELF"), oat
        assert b"bootclasspath-checksums\0" + image in header, oat
        assert b"concurrent-copying\0true\0" in header, oat
        with oat.with_suffix(".vdex").open("rb") as stream:
            assert stream.read(8) == b"vdex027\0", oat
        mode = header.split(b"compiler-filter\0", 1)[1].split(b"\0", 1)[0]
        filters[mode.decode()] += 1
    assert filters["speed-profile"], "No profile-guided compilation"
    print(f"PASS: {len(refs)} reference profiles, dalvik-cache {dict(filters)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", type=Path, help="offline /data directory after bg-dexopt-job")
    args = parser.parse_args()
    image = check(Path(os.getenv("ANDROID_FRAMEWORK_DIR", ROOT / "build/system")))
    if args.data:
        check_data(args.data, image)
