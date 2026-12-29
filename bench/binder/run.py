"""Run the identical x86-64 ELF on both kernels. Invoke from android-comp."""
import argparse
import csv
import hashlib
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import time

base = Path("build/binder-bench").resolve()
sdk = Path(os.getenv("ANDROID_HOME") or os.getenv("ANDROID_SDK_ROOT") or
           ("../Android/Sdk" if Path("../Android/Sdk").exists() else "~/Android/Sdk")).expanduser()
kernel = sdk / "system-images/android-36/default/x86_64/kernel-ranchu"
parser = argparse.ArgumentParser()
parser.add_argument("--kernel", type=Path, default=kernel)
parser.add_argument("--cpus", default=",".join(map(str, sorted(os.sched_getaffinity(0))[:2])), help="host CPUs for taskset")
parser.add_argument("--vcpus")
parser.add_argument("--runs", type=int, default=5)
parser.add_argument("--guests")
parser.add_argument("--tag", default="baseline")
parser.add_argument("--load", action="store_true", help="run concurrent RPC and transfer tests")
parser.add_argument("--spread", action="store_true", help="pin L4 clients to separate guest CPUs")
opts = parser.parse_args()
if opts.guests is None:
    opts.guests = "l4-ipi" if opts.spread else "linux,l4-ipi" if opts.load else "linux,l4"
if opts.vcpus is None:
    opts.vcpus = "8" if opts.load else "1,2"
if opts.spread and (not opts.load or opts.vcpus != "8" or opts.guests != "l4-ipi"):
    parser.error("--spread requires --load --vcpus 8 --guests l4-ipi")
if opts.load:
    from load import results
    base /= "load"
    if opts.spread:
        base /= "spread"
    if not set(opts.guests.split(",")) <= {"linux", "l4-ipi"}:
        parser.error("use --guests linux,l4-ipi for --load")
dest = base / opts.tag
dest.mkdir(exist_ok=True)
pin = ["taskset", "-c", opts.cpus]
common = pin + ["qemu-system-x86_64", "-machine", "q35", "-accel", "kvm", "-cpu", "host",
                "-m", "1024" if opts.load else "512", "-display", "none", "-monitor", "none", "-serial", "stdio",
                "-no-reboot", "-nic", "none"]
linux = ["-kernel", str(opts.kernel), "-initrd", str(base / "initrd"), "-append",
         "console=ttyS0,115200n8 rdinit=/init panic=-1 8250.nr_uarts=1"]
ghz = median(float(subprocess.check_output(pin + [base / "binder-bench", "clock"])) for _ in range(3))
print("TSC GHz", ghz, flush=True)
guests = opts.guests.split(",")
if not set(guests) <= {"linux", "l4-direct", "l4-before", "l4", "l4-up", "gate", "gate-up", "gate-tick500", "l4-tick500", "gate-ipi", "l4-ipi", "l4-separate"}:
    parser.error("Unknown guest")
gate_mode = all(g.startswith("gate") for g in guests)
if not gate_mode and any(g.startswith("gate") for g in guests):
    parser.error("Run gate controls separately")
if any(g.endswith("-up") for g in guests) and opts.vcpus != "1":
    parser.error("Use --vcpus 1 for the UP kernel")
if opts.runs < 1:
    parser.error("Run count must be positive")
with (dest / "environment.txt").open("w") as env:
    print(subprocess.check_output(["qemu-system-x86_64", "--version"], text=True).splitlines()[0], file=env)
    print(next(s for s in Path("/proc/cpuinfo").read_text().splitlines() if "model name" in s), file=env)
    print("TSC GHz", ghz, file=env)
    if opts.load:
        print("L4 client placement", "spread" if opts.spread else "default", file=env)
    print(*common, file=env)
    print(*linux, file=env)
    paths = [base / "binder-bench"]
    if "linux" in guests:
        paths.extend([base / "initrd", opts.kernel])
    pools = results.pools if opts.load else (None,)
    images = {(g, pool): base / (g + (f"-{pool}" if pool else "") + ".elf")
              for g in guests if g != "linux" for pool in pools}
    for path in paths + list(images.values()):
        print(hashlib.sha256(path.read_bytes()).hexdigest(), path.name, file=env)

def run(guest, cpus, repeat, pool):
    extra = linux.copy() if guest == "linux" else ["-kernel", str(images[guest, pool])]
    if pool and guest == "linux":
        extra[-1] += f" BINDER_POOL={pool}"
    suffix = f"-pool{pool}" if pool else ""
    path = dest / f"{guest}-{cpus}-{repeat}{suffix}.log"
    marker = b"GATE_DONE" if gate_mode else b"BENCH_DONE"
    start = time.monotonic()
    with path.open("wb") as log:
        vm = subprocess.Popen(common + ["-smp", str(cpus)] + extra, stdout=log, stderr=subprocess.STDOUT,
                              stdin=subprocess.DEVNULL)
        try:
            while vm.poll() is None and time.monotonic() - start < 90:
                text = path.read_bytes()
                if marker in text and guest.startswith("l4") and not opts.load:
                    # Observe teardown of the client and its shared buffers.
                    time.sleep(.25)
                    break
                if marker in text or b"FAIL:" in text:
                    break
                time.sleep(.04)
        finally:
            vm.terminate()
            try:
                vm.wait(timeout=3)
            except subprocess.TimeoutExpired:
                vm.kill()
                vm.wait()
    text = re.sub(rb"\033\[[0-9;]*m", b"", path.read_bytes())
    if b"l4re_itas: FATAL:" in text or b"mapping for page fault failed" in text:
        raise RuntimeError(f"guest fault: {path}")
    if opts.load:
        yield from results.decode(text, path, ghz, guest, cpus, repeat, pool)
        return
    if gate_mode:
        rows = re.findall(rb"GATE (\w+) (\d+) (\d+) (\d+) (\d+)", text)
        if marker not in text or len(rows) != 4:
            raise RuntimeError(f"invalid gate output: {path}")
        for name, *data in rows:
            count, total, p50, p99 = map(int, data)
            yield [guest, cpus, repeat, name.decode(), count, total, total / ghz / 1000 / count,
                   p50 / ghz / 1000, p99 / ghz / 1000]
        return
    rows = re.findall(rb"RESULT (\d+) (\d+) (\d+) (\d+) (\d+) (\d+) (\d+)", text)
    if b"BENCH_DONE" not in text or b"FAIL:" in text or len(rows) != 26:
        raise RuntimeError(f"invalid benchmark output: {path}")
    for row in rows:
        size, window, loops, ticks, ns, p50, p99 = map(int, row)
        count = loops * (window or 1)
        seconds = ticks / ghz / 1e9
        if abs(ticks / ghz - ns) > max(5000000, ns * .04):
            raise RuntimeError(f"clock mismatch: {path}, {row!r}")
        yield [guest, cpus, repeat, size, window, count, ticks, ns, seconds * 1e6 / count,
               p50 / ghz / 1000, p99 / ghz / 1000, count / seconds]

with (dest / "results.csv").open("w", newline="") as f:
    writer = csv.writer(f)
    if opts.load:
        writer.writerow(results.header)
    elif gate_mode:
        writer.writerow("guest vcpus run operation count ticks mean_us p50_us p99_us".split())
    else:
        writer.writerow("guest vcpus run bytes window count ticks clock_ns us_per_msg batch_p50_us batch_p99_us messages_per_s".split())
    for cpus in map(int, opts.vcpus.split(",")):
        for repeat in range(1, opts.runs + 1):
            for pool in pools:
                for guest in (guests if repeat % 2 else guests[::-1]):
                    print(guest, cpus, repeat, pool or "", flush=True)
                    writer.writerows(list(run(guest, cpus, repeat, pool)))
                    f.flush()
