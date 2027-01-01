"""Run the L4Re storage task and native Linux on the same disposable F2FS disk."""

import errno
import os
from pathlib import Path
import re
import runpy
import select
import shutil
import subprocess
import sys
import tempfile
import time

BUILD = Path(__file__).resolve().parents[1] / "build"


def qemu(disk, cpus, readonly=False):
    drive = f"if=none,id=disk,format=raw,cache=none,file={disk}"
    if readonly:
        drive += ",readonly=on"
    return [
        "qemu-system-x86_64", "-machine", "q35", "-accel", "kvm", "-cpu", "host",
        "-smp", str(cpus), "-m", "1024", "-display", "none", "-nic", "none",
        "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-drive", drive, "-device", "virtio-blk-pci,drive=disk,disable-legacy=on",
    ]


def l4re(disk, phase, cpus=4, readonly=False):
    production = phase in ("blank", "io-error", "mount")
    if phase == "io-error":
        config = disk.parent / "read-error.conf"
        config.write_text('[inject-error]\nevent = "read_aio"\nerrno = "5"\n')
        disk = f"blkdebug:{config}:{disk}"
    elf = "f2fs_storage.elf" if production else "f2fs_storage_test.elf"
    vfs = phase in ("vfs-create", "vfs-reboot")
    if vfs:
        elf = "f2fs_storage_vfs.elf"
    marker = {
        "vfs-create": "storage VFS passed",
        "vfs-reboot": "storage VFS passed",
        "blank": "f2fs-storage failed: mount error=",
        "io-error": f"f2fs-storage failed: mount error={errno.EIO}",
        "mount": f"f2fs-storage ready: CPUs={cpus} recovered=0",
        "crash": "storage test: crash point",
    }.get(phase, f"storage test: {phase} passed")
    command = qemu(disk, cpus, readonly) + ["-kernel", BUILD / elf]
    log = ""
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as vm:
        deadline = time.monotonic() + 45
        try:
            while time.monotonic() < deadline:
                if not select.select([vm.stdout], [], [], 0.2)[0]:
                    continue
                chunk = os.read(vm.stdout.fileno(), 8192)
                if not chunk:
                    break
                log += chunk.decode(errors="replace")
                log = re.sub(r"\x1b\[[0-9;]*m", "", log)
                if marker in log or "storage VFS failed" in log or re.search(r"f2fs-storage failed:.*\n", log):
                    break
        finally:
            # In particular, do not allow a guest unmount after the fsync marker.
            vm.kill()
            vm.wait()
    mode = "ro" if readonly else "rw"
    expected = [marker, f"98304 blocks, {mode},"]
    if vfs:
        action = "create" if phase == "vfs-create" else "verify"
        expected.extend([f"VFS writer {action} OK", "VFS reader verify OK",
                         "PASS: F2FS fork and Binder FD transfer."])
    elif not production:
        expected.append(f"storage test CPUs={cpus} recovered={int(phase == 'recovery')}")
    if not all(text in log for text in expected):
        raise RuntimeError(f"{phase}: expected {expected}\n{log[-2500:]}")
    print(f"L4Re {phase} ({cpus} CPU, {mode}) OK", flush=True)


def linux(disk, pf2fs, final):
    # Reuse the same kernel module and busybox packaging as portable-f2fs.
    tools = runpy.run_path(str(pf2fs / "tests/linux/run.py"))
    guest = disk.parent / ("final" if final else "exchange")
    for directory in ("mnt", "dev", "proc", "sys", "lib64", "bin", "modules", "tmp", "etc"):
        (guest / directory).mkdir(parents=True)
    (guest / "lib").symlink_to("lib64")
    tools["install_modules"](guest)
    tools["copy_binary"](shutil.which("busybox"), "bin/busybox", guest)
    script = """#!/bin/busybox sh
set -eu
export PATH=/bin
/bin/busybox --install -s /bin
trap 'echo LINUX-FAIL; poweroff -f' EXIT
mount -t devtmpfs dev /dev
mount -t proc proc /proc
mount -t sysfs sys /sys
for m in /modules/*.ko; do insmod "$m"; done
mount -t f2fs /dev/vda /mnt
"""
    for i in range(4):
        data = bytearray((j + j // 4096 + i * 13) % 251 for j in range(1024 * 1024 + 73))
        if final and i == 0:
            data[7] = 255
        (guest / f"expected{i}").write_bytes(data)
        script += f"cmp /expected{i} /mnt/probe{i}.dat\n"
    if final:
        for i in range(4):
            data = bytes((j + 7 * i) % 251 for j in range(3 * 128 * 1024 + 71))
            (guest / f"vfs{i}").write_bytes(data)
            script += f"cmp /vfs{i} /mnt/ipc/file{i}\n"
        script += 'test "$(cat /mnt/linux.dat)" = linux-write\n'
        script += 'test "$(dd if=/mnt/inherited bs=1 count=2 2>/dev/null)" = CX\n'
        script += 'test "$(readlink /mnt/ipc/relative)" = ../linux.dat\n'
        script += 'test "$(readlink /mnt/absolute)" = /data/ipc\n'
        script += 'cmp /mnt/ipc/relative /mnt/linux.dat\n'
        for directory in ("data/test.client/files", "media/test.client", "obb/test.client"):
            script += f'test "$(cat /mnt/media/0/Android/{directory}/probe)" = persist\n'
        script += 'test "$(dd if=/mnt/ipc/mapped bs=1 count=6 2>/dev/null)" = "Hello!"\n'
    else:
        script += "printf linux-write >/mnt/linux.dat\nln -s linux.dat /mnt/linux-link\nsync\n"
        script += """
cd /mnt
mkdir -p dalvik-cache/x86_64 misc/profiles/ref/test.client
for package in test.client shared.client other.client; do
    mkdir -p misc/profiles/cur/0/$package
    chown 10001:10002 misc/profiles/cur/0/$package
done
chown 10003:10003 misc/profiles/cur/0/other.client
echo reference >misc/profiles/ref/test.client/primary.prof
for name in mine other; do
    echo cache >dalvik-cache/x86_64/$name
    chmod 0640 dalvik-cache/x86_64/$name
done
chown 1000:50001 dalvik-cache/x86_64/mine
chown 1000:50003 dalvik-cache/x86_64/other
cd /
"""
    script += "umount /mnt\ntrap - EXIT\necho LINUX-PASS\npoweroff -f\n"
    (guest / "init").write_text(script)
    (guest / "init").chmod(0o755)
    image = disk.parent / "linux.cpio"
    with image.open("wb") as out:
        files = subprocess.check_output(["find", "."], cwd=guest)
        subprocess.run(["cpio", "-o", "--quiet", "-H", "newc"], cwd=guest,
                       input=files, stdout=out, check=True)
    command = qemu(disk, 4) + [
        "-kernel", "/boot/vmlinuz-" + os.uname().release, "-initrd", image,
        "-append", "console=ttyS0 panic=1 quiet loglevel=3",
    ]
    log = subprocess.check_output(command, timeout=45, stderr=subprocess.STDOUT)
    if b"LINUX-PASS" not in log:
        raise RuntimeError(log.decode(errors="replace")[-2500:])
    print(f"Linux {guest.name} OK", flush=True)


def check(disk):
    log = subprocess.check_output(["fsck.f2fs", "-f", "--dry-run", disk],
                                  stderr=subprocess.STDOUT, text=True)
    if re.search(r"\[ASSERT\]|\[Fail\]|\[FIX\]|Corrupted", log):
        raise RuntimeError(log)
    print("fsck.f2fs OK", flush=True)


def main(pf2fs):
    with tempfile.TemporaryDirectory() as temp:
        disk = Path(temp) / "scratch.img"
        with disk.open("wb") as stream:
            stream.truncate(384 * 1024 * 1024)
        l4re(disk, "blank")
        subprocess.run(["mkfs.f2fs", "-f", disk], check=True, stdout=subprocess.DEVNULL)
        l4re(disk, "io-error")
        l4re(disk, "mount", cpus=2, readonly=True)
        l4re(disk, "mount", cpus=6)
        l4re(disk, "create")
        l4re(disk, "reboot", cpus=1)
        check(disk)
        linux(disk, pf2fs, final=False)
        check(disk)
        l4re(disk, "crash")
        l4re(disk, "recovery")
        check(disk)
        l4re(disk, "vfs-create")
        l4re(disk, "vfs-reboot", cpus=1)
        linux(disk, pf2fs, final=True)
        check(disk)
        l4re(disk, "vfs-reboot", cpus=2, readonly=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
