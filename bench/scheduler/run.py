"""Paired KVM tests. Use the same musl executable in both images."""

import argparse
import csv
import os
import re
import statistics
import subprocess as sp
import sys
import time
from pathlib import Path

here = Path(__file__).resolve().parent
root = here.parents[1]
sys.path.insert(0, str(root / "bench/binder/load"))
import results

parser = argparse.ArgumentParser()
parser.add_argument("tag")
parser.add_argument("--runs", type=int, default=3)
parser.add_argument("--guests", default="linux,place,balance")
parser.add_argument("--tests", default="work,1,2,4,8")
parser.add_argument("--runtime", type=Path, default=root / "build", help="L4Re binaries for place and balance")
parser.add_argument("--cpus", default="16-23")
parser.add_argument("--vcpus", type=int, default=6)
args = parser.parse_args()
work = root / "build/scheduling"
dest = work / args.tag
dest.mkdir()
lab = Path(os.getenv("L4RE_LAB_DIR", root / "capcomp/l4re")).resolve()
sdk = Path(os.getenv("ANDROID_HOME", root.parent / "Android/Sdk")).resolve()
binary = lab / "build/l4re-amd64/bin/amd64_gen"
lib = binary / "l4f"
pin = ["taskset", "-c", args.cpus]
common = pin + [
    "qemu-system-x86_64",
    "-machine",
    "q35",
    "-accel",
    "kvm",
    "-cpu",
    "host",
    "-m",
    "1024",
    "-smp",
    str(args.vcpus),
    "-display",
    "none",
    "-monitor",
    "none",
    "-serial",
    "stdio",
    "-no-reboot",
    "-nic",
    "none",
]
ghz = statistics.median(
    float(sp.check_output(pin + [work / "binder-bench", "clock"])) for _ in range(3)
)
print("TSC GHz", ghz, flush=True)


def image(guest, test):
    binder = test.isdigit()
    app = "binder-bench" if binder else test
    if guest == "linux":
        extra = " BINDER_POOL=" + test if binder else ""
        return [
            "-kernel",
            sdk / "system-images/android-36/default/x86_64/kernel-ranchu",
            "-initrd",
            work / (app + ".cpio"),
            "-append",
            "console=ttyS0,115200n8 rdinit=/init panic=-1 8250.nr_uarts=1" + extra,
        ]
    if guest not in ("place", "balance", "fixed"):
        raise ValueError(guest)
    runtime = work / "fixed" if guest == "fixed" else args.runtime.resolve()
    for f in ["capcomp-runtime", "linux-comp.so"]:
        if not (runtime / f).is_file():
            raise FileNotFoundError(runtime / f)
    cfg = "binder.cfg" if binder else "work.cfg"
    # The script's arguments are independent of the host path used by QEMU.
    lua = f"local arg = {{[1]='{guest}',[2]='{test}'}}\n"
    (dest / cfg).write_text(lua + (here / cfg).read_text())
    mods = [
        str(lab / "build/rcu-ipi/kernel/fiasco") + " -serial_esc -noscreen",
        lib / "sigma0",
        str(lib / "moe") + " rom/" + cfg,
        lib / "l4re",
        lib / "ned",
        dest / cfg,
        runtime / "capcomp-runtime",
        runtime / "linux-comp.so",
        work / app,
    ]
    if test == "share":
        mods.append(runtime / "android-comp.so")
    if guest != "fixed":
        mods.append(runtime / "scheduler-proxy")
    if binder:
        mods.extend(
            [
                root / "build/android-launcher",
                root / "bench/binder/bench.lua",
                runtime / "android-comp.so",
                runtime / "binder-comp.so",
            ]
        )
        mods.extend(
            root / "launcher" / name
            for name in ["launcher.lua", "policy.lua", "files.lua"]
        )
    return ["-kernel", binary / "plain/bootstrap", "-initrd", ",".join(map(str, mods))]


def run(guest, test, i, attempt=1):
    if (
        sp.run(
            ["pgrep", "-x", "qemu-system-x86"], stdout=sp.DEVNULL, check=False
        ).returncode
        == 0
    ):
        raise RuntimeError("another QEMU is running")
    log = dest / f"{guest}-{test}-{i}.log"
    print(log.name, flush=True)
    with log.open("wb") as f:
        vm = sp.Popen(
            common + image(guest, test), stdin=sp.DEVNULL, stdout=f, stderr=sp.STDOUT
        )
        deadline = time.monotonic() + 45
        try:
            while vm.poll() is None and time.monotonic() < deadline:
                text = log.read_bytes()
                if any(
                    s in text
                    for s in [
                        b"BENCH_DONE",
                        b"FAIL:",
                        b"lua error:",
                        b"Kernel panic",
                        b"FATAL:",
                    ]
                ):
                    break
                time.sleep(0.05)
        finally:
            vm.terminate()
            try:
                vm.wait(3)
            except sp.TimeoutExpired:
                vm.kill()
                vm.wait()
    data = re.sub(rb"\033\[[0-9;]*m", b"", log.read_bytes())
    if b"BENCH_DONE" not in data or b"FAIL:" in data:
        raise RuntimeError(log)
    if guest == "linux":
        online = re.search(rb"smp: Brought up .*?, (\d+) CPUs?", data)
        if not online or int(online[1]) != args.vcpus:
            raise RuntimeError(f"unexpected Linux CPU count: {log}")
    elif guest != "fixed":
        online = re.search(rb"sched online=([a-f0-9]+) mode=(\w+)", data)
        if not online or int(online[1], 16).bit_count() != args.vcpus or online[2].decode() != guest:
            raise RuntimeError(f"unexpected scheduler topology: {log}")
        if re.search(rb"sched .*? (?:errors|reassigned)=[1-9]", data):
            raise RuntimeError(f"scheduler failure: {log}")
    if test == "share":
        rows = re.findall(rb"SHARE (\d+) (\d+) (\d+)", data)
        if [int(row[0]) for row in rows] != [0, 2, 5, 10, 19]:
            raise RuntimeError(log)
        for row in rows:
            nice, normal, low = map(int, row)
            share.writerow([guest, i, nice, normal, low, 100 * low / (normal + low)])
        return
    if test != "work":
        # Never mix partial measurements from different boots. Retain the
        # raw log if the guest clock diverged from the host reference.
        try:
            rows = list(results.decode(data, log, ghz, guest, args.vcpus, i, int(test)))
        except RuntimeError as error:
            if not str(error).startswith("invalid measurement:") or attempt >= 3:
                raise
            stamp = re.findall(rb"LOAD ((?:[0-9]+ ){14}[0-9]+)", data)
            drift = max(
                abs(int(v.split()[-2]) / ghz / int(v.split()[-1]) - 1) for v in stamp
            )
            if drift <= 0.03:
                raise
            print(f"clock mismatch {drift:.1%}, retrying {log.name}", flush=True)
            log.rename(log.with_suffix(f".clock-{attempt}.log"))
            return run(guest, test, i, attempt + 1)
        binder.writerows(rows)
        return
    rows = re.findall(rb"WORK (\w+) (\d+) (\d+) (\d+)", data)
    if len(rows) != 5:
        raise RuntimeError(log)
    for k, t, m, c in rows:
        name = k.decode()
        if checks.setdefault(name, c) != c:
            raise ValueError("checksum mismatch")
        cpu.writerow([guest, i, name, int(t) / ghz / 1e6, int(m) / ghz / 1e6, int(c)])


checks = {}
with (
    (dest / "work.csv").open("w", buffering=1) as a,
    (dest / "share.csv").open("w", buffering=1) as shares,
    (dest / "binder.csv").open("w", buffering=1) as b,
):
    cpu, binder = csv.writer(a), csv.writer(b)
    cpu.writerow(["guest", "run", "test", "elapsed_ms", "first_move_ms", "checksum"])
    binder.writerow(results.header)
    share = csv.writer(shares)
    share.writerow(["guest", "run", "nice", "normal", "lower", "percent"])
    for i in range(1, args.runs + 1):
        for test in args.tests.split(","):
            if test == "share" and args.vcpus != 1:
                raise ValueError("share requires --vcpus 1")
            if test not in ("work", "share", "1", "2", "4", "8"):
                raise ValueError(test)
            for guest in args.guests.split(","):
                run(guest, test, i)
