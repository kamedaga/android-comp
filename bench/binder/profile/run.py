"""Run paired KVM trials with a common guest timebase."""
import argparse
import hashlib
import statistics
import subprocess
import time
from pathlib import Path

work = Path(__file__).resolve().parents[3] / "build/binder-bench/profile"
parser = argparse.ArgumentParser()
parser.add_argument("--cpus", default="6,7")
parser.add_argument("--runs", type=int, default=3)
parser.add_argument("--tag")
group = parser.add_mutually_exclusive_group()
group.add_argument("--variants", action="store_true")
group.add_argument("--breakdown", action="store_true", help="use current Binder and Linux probes")
parser.add_argument("--minimal", action="store_true", help="only four handoff timestamps per RPC")
parser.add_argument("--vcpus", type=int, default=1)
args = parser.parse_args()
if args.minimal and not args.breakdown:
    parser.error("--minimal requires --breakdown")
if args.breakdown:
    work = work.with_name("breakdown")
elif args.vcpus != 1:
    parser.error("the original profile requires one vCPU")
dest = work / (args.tag or ("variants-test" if args.variants else "measurement"))
dest.mkdir(exist_ok=True)
pin = ["taskset", "-c", args.cpus]
cmd = pin + ["qemu-system-x86_64", "-accel", "kvm", "-cpu", "host", "-machine", "q35",
             "-smp", str(args.vcpus), "-m", "512", "-nic", "none", "-display", "none", "-monitor", "none",
             "-serial", "stdio", "-no-reboot"]
modes = {"raw": b"RAW_DONE", "control": b"PROFILE_DONE", "probed": b"PROFILE_DONE"}
if args.variants:
    modes = dict.fromkeys(["control", "noirq", "fixed"], b"PROFILE_DONE")
if args.breakdown:
    modes = {"raw": b"RAW_DONE", **dict.fromkeys(["control", "light", "detail"], b"PROFILE_DONE")}
if args.minimal:
    modes = dict.fromkeys(["control", "minimal"], b"PROFILE_DONE")
ghz = statistics.median(float(subprocess.check_output(pin + [work.parent / "binder-bench", "clock"]))
                        for _ in range(3))
print(ghz, flush=True)
with (dest / "environment.txt").open("w") as env:
    print(ghz, file=env)
    print(*cmd, file=env)
    print(subprocess.check_output(["qemu-system-x86_64", "--version"], text=True).splitlines()[0], file=env)
    for name in [*(work/(m+".elf") for m in modes), work/"binder-bench",
                 *(work/m/"binder-comp.so" for m in modes if m not in ("control", "raw")),
                 work.parents[1]/"binder-comp.so",
                 *([work/"detail/linux-comp.so",work.parents[1]/"linux-comp.so"] if args.breakdown else [])]:
        print(hashlib.sha256(name.read_bytes()).hexdigest(), name, file=env)

def boot(mode, trial):
    log = dest / f"{mode}-{trial}.log"
    with log.open("wb") as f:
        vm = subprocess.Popen(cmd + ["-kernel", work / (mode + ".elf")], stdout=f,
                              stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        deadline = time.monotonic() + (240 if args.breakdown else 100)
        try:
            with log.open("rb") as serial:
                tail = b""
                while vm.poll() is None and time.monotonic() < deadline:
                    text = tail + serial.read()
                    if modes[mode] in text or b"FAIL:" in text:
                        break
                    tail = text[-32:]
                    time.sleep(.08)
        finally:
            vm.terminate()
            try:
                vm.wait(timeout=4)
            except subprocess.TimeoutExpired:
                vm.kill()
                vm.wait()
    data = log.read_bytes()
    if modes[mode] not in data or b"FAIL:" in data:
        raise RuntimeError(log)

for trial in range(1, args.runs+1):
    for mode in (modes if trial % 2 else reversed(modes)):
        print(mode, trial, flush=True)
        boot(mode, trial)
