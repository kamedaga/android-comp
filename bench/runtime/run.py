"""Run one windowed KVM guest at a time, using a private disposable AVD."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time

here = Path(__file__).resolve().parent
root = here.parents[1]
work = root / "build/runtime-bench"
sdk = Path(os.getenv("ANDROID_HOME") or os.getenv("ANDROID_SDK_ROOT") or root.parent / "Android/Sdk").resolve()
parser = argparse.ArgumentParser()
parser.add_argument("--cpus", help="host CPU list for taskset")
parser.add_argument("--runs", type=int, default=3)
parser.add_argument("--port", type=int, default=5580)
args = parser.parse_args()
if args.runs < 1 or args.port % 2:
    parser.error("supply a positive run count and an even emulator port")
pin = ["taskset", "-c", args.cpus] if args.cpus else []
adb = [sdk / "platform-tools/adb", "-s", f"emulator-{args.port}"]
home = b"Displayed com.android.launcher3/.uioverrides.QuickstepLauncher"


@contextmanager
def guest(command, env, log, marker):
    if sp.run(["pgrep", "-x", "qemu-system-x86"], stdout=sp.DEVNULL).returncode == 0:
        raise RuntimeError("Another QEMU instance is running")
    sp.run(["sha256sum", "-c", "bench.sha"], cwd=work, check=True)
    print(log.name, flush=True)
    with log.open("wb") as output:
        proc = sp.Popen(pin + command, cwd=work, env=env, stdout=output, stderr=sp.STDOUT,
                        stdin=sp.DEVNULL)
        try:
            deadline = time.monotonic() + 150
            with log.open("rb") as stream:
                recent = b""
                while marker not in recent:
                    recent = recent[-256:] + stream.read()
                    if proc.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f"Guest did not reach {marker!r}, see {log}")
                    time.sleep(0.2)
            yield
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=12)
                except sp.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def l4re(i):
    cmd = ["qemu-system-x86_64", "-kernel", "bootstrap", "-initrd", (work / "modules").read_text(),
           "-machine", "q35", "-accel", "kvm", "-cpu", "host", "-m", "10240", "-smp", "6",
           "-vga", "none", "-device", "virtio-gpu-gl-pci", "-display", "gtk,gl=on,show-cursor=on",
           "-device", "virtio-tablet-pci", "-device", "virtio-keyboard-pci",
           "-serial", "stdio", "-monitor", "none", "-nic", "none", "-no-reboot"]
    env = os.environ.copy()
    if env.get("WAYLAND_DISPLAY"):
        env.setdefault("GDK_BACKEND", "wayland")
    with guest(cmd, env, work / f"full{i}.log", b"BENCH done"):
        pass


def linux(i):
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        avd = Path(tmp) / "Bench.avd"
        avd.mkdir()
        (Path(tmp) / "Bench.ini").write_text(f"avd.ini.encoding=UTF-8\npath={avd}\ntarget=android-36\n")
        (avd / "config.ini").write_text("""abi.type=x86_64
image.sysdir.1=system-images/android-36/default/x86_64/
hw.cpu.arch=x86_64
hw.cpu.ncore=6
hw.ramSize=10240
hw.gpu.enabled=yes
hw.gpu.mode=host
hw.lcd.width=960
hw.lcd.height=540
hw.lcd.density=160
hw.initialOrientation=landscape
hw.keyboard=yes
hw.mainKeys=no
disk.dataPartition.size=10G
skin.name=960x540
skin.path=960x540
tag.id=default
""")
        env = dict(os.environ, ANDROID_SDK_ROOT=str(sdk), ANDROID_AVD_HOME=tmp,
                   ANDROID_USER_HOME=tmp, QT_QPA_PLATFORM="xcb")
        cmd = [sdk / "emulator/emulator", "-avd", "Bench", "-port", str(args.port),
               "-no-snapshot", "-no-audio", "-no-metrics", "-gpu", "host", "-accel", "on",
               "-cores", "6", "-memory", "10240", "-logcat", "*:I"]
        with guest(cmd, env, work / f"linux{i}.log", home):
            sp.run(adb + ["push", "bench.jar", "libbench.so", "/data/local/tmp/"],
                   cwd=work, check=True, timeout=20)
            sp.run(adb + ["shell", "chmod 444 /data/local/tmp/bench.jar"], check=True, timeout=10)
            time.sleep(5)
            program = "CLASSPATH=/data/local/tmp/bench.jar app_process64 /system/bin Bench /data/local/tmp/libbench.so"
            with (work / f"linux{i}.bench").open("wb") as result:
                sp.run(adb + ["shell", program], stdout=result, check=True, timeout=90)


for run in range(1, args.runs + 1):
    l4re(run)
    linux(run)
sp.run([sys.executable, here / "summary.py", work, str(args.runs)], check=True)
