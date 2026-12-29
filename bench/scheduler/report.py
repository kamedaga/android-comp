"""Summarize scheduler KVM runs without pooling latencies across boots."""

import argparse
import csv
import re
import statistics
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "cpu"))
import analyze

parser = argparse.ArgumentParser()
parser.add_argument("--work", type=Path)
parser.add_argument("--binder", type=Path, nargs="+")
parser.add_argument("--share", type=Path)
parser.add_argument("--boots", type=Path, default=analyze.OUT)
parser.add_argument("--names", nargs="*", default=[], help="boot names or balance1=experiment1 aliases")
parser.add_argument(
    "--out", type=Path, default=here.parents[1] / "build/scheduling/report"
)
args = parser.parse_args()
args.out.mkdir(exist_ok=True, parents=True)


def summarize(paths, keys, columns):
    groups = {}
    name = paths[0].name
    for path in paths:
        with path.open() as file:
            for sample in csv.DictReader(file):
                key = tuple(sample[k] for k in keys)
                groups.setdefault(key, []).append(sample)
    binder = name == "binder.csv"
    extra = ["worst_max_us", "worst_min_max_ratio"] if binder else []
    with (args.out / name).open("w") as out:
        writer = csv.writer(out)
        writer.writerow([*keys, "runs", *columns, *extra])
        for key, items in groups.items():
            if len({x["run"] for x in items}) != len(items):
                raise ValueError("duplicate runs")
            worst = []
            if binder:
                worst = [
                    max(float(r["max_us"]) for r in items),
                    min(int(r["min_count"]) / int(r["max_count"]) for r in items),
                ]
            writer.writerow(
                [
                    *key,
                    len(items),
                    *[statistics.median(float(r[k]) for r in items) for k in columns],
                    *worst,
                ]
            )


def boot_summary():
    markers = ["ART", "Preload 完了", "SystemServer", "System ready", "ホーム表示"]
    stats = [
        "live",
        "new",
        "update",
        "retired",
        "moves",
        "errors",
        "cpu_us",
        "move_us",
        "vanished",
    ]
    with (args.out / "boot.csv").open("w") as f, (args.out / "host.csv").open("w") as g:
        out, host = csv.writer(f), csv.writer(g)
        out.writerow(["mode", "trial", *markers, "host_cpu_s", "stats_s", *stats])
        host.writerow(
            [
                "mode",
                "trial",
                "from_s",
                "to_s",
                *[f"cpu{i}" for i in range(analyze.NCPU)],
            ]
        )
        for spec in args.names:
            key, _, path = spec.partition("=")
            name = path or key
            match = re.fullmatch(r"(linux|fixed|place|balance)([0-9]+)", key)
            if not match:
                raise ValueError(name)
            mode, trial = match.groups()
            analyze.OUT = args.boots
            d = analyze.measure(name)
            times = [
                d["points"].get(key, "") if mode == "linux" else d["points"][key] for key in markers[:-1]
            ]
            fields = [""] * (len(stats) + 1)
            if mode in ("place", "balance"):
                log = (args.boots / f"{name}.log").read_text(errors="replace")
                if f"sched online=3f mode={mode}" not in log:
                    raise ValueError(name)
                sample = next(
                    line
                    for line in reversed(log.splitlines())
                    if "sched live=" in line and float(line.split()[0]) <= d["home"]
                )
                counters = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", sample)}
                counters.setdefault("vanished", "")
                if (
                    counters["new"] - counters["retired"] != counters["live"]
                    or counters["errors"]
                ):
                    raise ValueError(sample)
                if mode == "place" and counters["moves"]:
                    raise ValueError(sample)
                fields = [float(sample.split()[0]), *[counters[k] for k in stats]]
            out.writerow(
                [mode, trial, *times, d["home"], sum(map(sum, d["run"])), *fields]
            )
            for j, t in enumerate(d["dur"]):
                host.writerow(
                    [
                        mode,
                        trial,
                        j * analyze.STEP,
                        j * analyze.STEP + t,
                        *[a[j] / t for a in d["run"]],
                    ]
                )


if args.names:
    boot_summary()
if args.share:
    summarize([args.share / "share.csv"], ["guest", "nice"], ["percent"])
if args.work:
    summarize(
        [args.work / "work.csv"],
        ["guest", "test"],
        ["elapsed_ms", "first_move_ms", "checksum"],
    )
if args.binder:
    summarize(
        [path / "binder.csv" for path in args.binder],
        ["guest", "vcpus", "clients", "threads", "payload"],
        [
            "rpc_s",
            "mean_us",
            "p50_us",
            "p99_us",
            "max_us",
            "active_threads",
            "min_count",
            "max_count",
        ],
    )
