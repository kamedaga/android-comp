"""起動試験用に、指定した APK を非特権の product/app に収録する。"""
import io
from pathlib import Path
import re
import shutil
import sys
import tarfile
import zipfile


def add(archive, path, data, mtime):
    block = tarfile.BLOCKSIZE
    if (archive.offset + block) % 4096:
        pad = tarfile.TarInfo(f"__pad/{archive.offset}")
        pad.size = -(archive.offset + 2 * block) % 4096
        archive.addfile(pad, io.BytesIO(bytes(pad.size)))
    item = tarfile.TarInfo(path)
    item.size = len(data)
    item.mtime = mtime
    archive.addfile(item, io.BytesIO(data))


def package(source, apk, output):
    directory = "product/app/TestApk"
    output.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(apk) as app:
        app.getinfo("AndroidManifest.xml")
        libraries = [name for name in app.namelist() if name.startswith("lib/") and name.endswith(".so")]
        native = [name for name in libraries if re.fullmatch(r"lib/x86_64/[A-Za-z0-9_+.-]+\.so", name)]
        if libraries and not native:
            raise ValueError("The APK does not contain x86_64 libraries")
        if len(set(native)) != len(native):
            raise ValueError("Duplicate native library in APK")
        shutil.copyfile(source, output)
        with tarfile.open(output, "a", format=tarfile.USTAR_FORMAT) as archive:
            mtime = int(apk.stat().st_mtime)
            folder = tarfile.TarInfo(directory)
            folder.type = tarfile.DIRTYPE
            folder.mode = 0o755
            folder.mtime = mtime
            archive.addfile(folder)
            add(archive, f"{directory}/TestApk.apk", apk.read_bytes(), mtime)
            for name in native:
                add(archive, f"{directory}/{name}", app.read(name), mtime)
    if output.stat().st_size > 1 << 30:
        raise ValueError("Framework and APK exceed the 1 GiB archive limit")


if __name__ == "__main__":
    package(*map(Path, sys.argv[1:]))
