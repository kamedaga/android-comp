"""Summarize paired KVM runs. Each column uses one median per guest."""
import csv
from pathlib import Path
import re
from statistics import median
import sys

directory = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/runtime-bench")
runs = int(sys.argv[2]) if len(sys.argv) > 2 else 3


def rate(raw):
    cycles, ns = map(int, re.search(r"BENCH calibration (\d+) (\d+)", raw).groups())
    return cycles / ns


# Both guests use the host invariant TSC with KVM. Use a single reference rate
# because the L4Re monotonic clock can lose ticks when the guest is busy.
ghz = median(rate((directory / f"linux{i}.bench").read_text()) for i in range(1, runs + 1))
print(f"Reference TSC: {ghz:.6f} GHz")


def load(path):
    raw = path.read_text(errors="replace")
    if raw.count("BENCH begin") != 1 or raw.count("BENCH done") != 1:
        raise ValueError(f"{path}: incomplete test")
    if path.suffix == ".log":
        if "Displayed com.android.launcher3" not in raw.split("BENCH begin")[0]:
            raise ValueError(f"{path}: test started before launcher")
    print(path.name, "guest monotonic / TSC", round(ghz / rate(raw), 5))
    data = {}
    for test, threads, count, ticks, check in re.findall(
            r"BENCH (\w+) (\d+) (\d+) (\d+) (-?\d+)", raw):
        key = (test, int(threads))
        if key in data or int(ticks) <= 0:
            raise ValueError((path, key))
        data[key] = (int(count), int(check), int(ticks) / ghz / 1e6)
    if len(data) != 28:
        raise ValueError(f"{path}: unexpected tests {list(data)}")
    return data


samples = [load(directory / f"{name}{i}.{ext}")
           for name, ext in [("linux", "bench"), ("full", "log")]
           for i in range(1, runs + 1)]
with (directory / "summary.csv").open("w", newline="") as out:
    writer = csv.writer(out)
    writer.writerow(["test", "threads", "operations", "checksum", "linux_ms", "l4re_ms",
                     "ratio", "linux_speedup", "l4re_speedup"] +
                    [f"{name}{i}_ms" for name in ("linux", "l4re") for i in range(1, runs + 1)])
    for key in samples[0]:
        count, check, _ = samples[0][key]
        if not all(sample[key][:2] == (count, check) for sample in samples):
            raise ValueError(f"workload mismatch: {key}")
        times = [sample[key][2] for sample in samples]
        one = [sample[key[0], 1][2] for sample in samples]
        linux, l4 = median(times[:runs]), median(times[runs:])
        stats = [linux, l4, l4 / linux, median(one[:runs]) / linux, median(one[runs:]) / l4]
        print(f"{key[0]:16} {key[1]}  " + " ".join(f"{v:8.3f}" for v in stats))
        writer.writerow([*key, count, check, *[round(v, 6) for v in stats + times]])


def layout(path):
    rows = re.findall(r"LAYOUT (\d+) (\d+) (\d+) (\d+) (\d+)", path.read_text(errors="replace"))
    if [(int(a), int(b), int(c)) for a, b, c, _, _ in rows] != [
            (step, extra, i) for step, extra in enumerate((0, 512, 2048, 0)) for i in range(3)]:
        raise ValueError(f"Incomplete mprotect experiment in {path}")
    return [median(int(ticks) / ghz / int(n) / 1000 for _, _, _, n, ticks in rows[i:i+3])
            for i in range(0, 12, 3)]


if "LAYOUT " in (directory / "linux1.bench").read_text():
    print("mprotect pair, microseconds")
    with (directory / "layout.csv").open("w", newline="") as out:
        writer = csv.writer(out)
        writer.writerow(["os", "run", "initial", "plus512", "plus2048", "restored"])
        for name, ext in [("linux", "bench"), ("full", "log")]:
            for i in range(1, runs + 1):
                values = layout(directory / f"{name}{i}.{ext}")
                row = ["linux" if name == "linux" else "l4re", i, *[round(v, 4) for v in values]]
                writer.writerow(row)
                print(*row)
