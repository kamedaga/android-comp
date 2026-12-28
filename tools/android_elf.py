"""SDKから実行ファイルとDT_NEEDEDの依存先を個別に収集する。"""
import io
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile

work = Path(sys.argv[1])
system = work / 'android-image/system.ext4'
vendor = work / 'android-image/vendor.ext4'


def read(image, path):
    return subprocess.check_output(['debugfs', '-R', 'cat ' + path, image], stderr=subprocess.DEVNULL)


def add(archive, path, data):
    if not data:
        sys.exit('Missing Android file: ' + path)
    entry = tarfile.TarInfo(path.lstrip('/'))
    entry.size = len(data)
    archive.addfile(entry, io.BytesIO(data))


def package(name, image, path, extra=(), plugins=(), data_files=()):
    # android_platformですでに渡したライブラリは同じ実体を使う。
    seen = set('ld-android.so libc.so libm.so libdl.so libdl_android.so libbinder.so libbinder_ndk.so libbase.so libutils.so libcutils.so libvndksupport.so libapexsupport.so liblog.so libc++.so'.split())
    main = work / Path(path).name
    main.write_bytes(read(image, path))
    pending = [main.name, *plugins]
    with tempfile.TemporaryDirectory(dir=work) as tmp, tarfile.open(
            work / (name + '.tar'), 'w', format=tarfile.USTAR_FORMAT) as archive:
        # dlopenされるHALと設定ファイルはDT_NEEDEDからは得られない。
        for source, path in data_files:
            add(archive, ("vendor" if source == vendor else "") + path, read(source, path))
        while pending:
            lib = pending.pop()
            if lib in seen:
                continue
            seen.add(lib)
            if lib == main.name:
                file = main
            else:
                data = read(vendor, '/lib64/' + lib) if image == vendor else None
                target = '/vendor/lib64/' if data else '/system/lib64/'
                data = data or read(system, '/system/lib64/' + lib)
                for other in extra:
                    if not data:
                        data = read(other, "/lib64/" + lib)
                add(archive, target + lib, data)
                file = Path(tmp) / Path(lib).name
                file.write_bytes(data)
            elf = subprocess.check_output(['readelf', '-dW', file], text=True)
            pending.extend(re.findall(r'\(NEEDED\).*?\[([a-zA-Z0-9_.+@-]+)\]', elf))
