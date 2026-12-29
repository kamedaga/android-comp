"""Aggregate complete sets of VM boots. Run from android-comp."""
import csv
from collections import defaultdict
from pathlib import Path
from statistics import median

base = Path("build/binder-bench")


def summarize(tags, name, keys, metrics):
    groups = defaultdict(list)
    for tag in tags:
        with (base / tag / "results.csv").open(newline="") as source:
            for row in csv.DictReader(source):
                groups[tuple(row[k] for k in keys)].append(row)
    boots = {int(r["run"]) for rows in groups.values() for r in rows}
    if not boots or sorted(boots) != list(range(1, max(boots) + 1)):
        raise ValueError("Missing runs")
    expected = 4 if "operation" in keys else 26
    for guest in {key[:2] for key in groups}:
        if sum(key[:2] == guest for key in groups) != expected:
            raise ValueError(f"Incomplete cases for {guest}")
    for key, rows in groups.items():
        if sorted(int(r["run"]) for r in rows) != sorted(boots):
            raise ValueError(f"Incomplete or duplicate runs for {key}")

    with (base / name).open("w", newline="") as out:
        writer = csv.writer(out)
        writer.writerow([*keys, "runs", *metrics, metrics[-1] + "_min", metrics[-1] + "_max"])
        for key, rows in groups.items():
            values = [[float(r[m]) for r in rows] for m in metrics]
            stats = [median(v) for v in values] + [min(values[-1]), max(values[-1])]
            writer.writerow([*key, len(rows), *(f"{x:.6f}" for x in stats)])
    print(base / name, len(groups), "cases,", len(boots), "boots each")


if __name__ == "__main__":
    summarize(["baseline", "up-run", "tick-run"], "summary.csv", ["guest", "vcpus", "bytes", "window"],
              ["us_per_msg", "batch_p50_us", "batch_p99_us", "messages_per_s"])
    summarize(["gates", "gates2", "gate500"], "gate-summary.csv", ["guest", "vcpus", "operation"],
              ["mean_us", "p99_us", "p50_us"])
