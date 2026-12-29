"""Aggregate cumulative CPU counters into host-clock intervals."""

import csv
import itertools
import json
import math
import re
import statistics as stats
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = ROOT / "build/cpu-profile"
STEP = 0.5
NCPU = 6
MARKERS = {
    "ART": "Using default boot image",
    "Preload 完了": " classes in ",
    "SystemServer": "Entered the Android system server",
    "System ready": "System now ready",
    "ホーム表示": "Displayed com.android.launcher3",
}
SERVICES = {
    int(pid): name
    for name, pid in re.findall(
        r'(?:name = |hal_task\()"([^"]+)"[^\n]*?(?:pid = |, )(\d+)',
        (ROOT / "boot/services.lua").read_text(),
    )
}
SERVICES.pop(101, None)


def split(a, b, home):
    """Seconds overlapping each bucket. Interpolate between real sample times."""
    a, b = max(a, 0), min(b, home)
    while b > a:
        i = int(a / STEP)
        end = min(b, (i + 1) * STEP)
        yield i, end - a
        a = end


def intervals(data, a, b, total, home):
    if b <= a:
        if total:
            raise ValueError("non-positive sample duration")
        return
    for i, duration in split(a, b, home):
        data[i] += total * duration / (b - a)


def host(name, home, bins):
    latest = {}
    run, wait = ([[0.0] * bins for c in range(NCPU)] for _ in range(2))
    with (OUT / (name + ".host.csv")).open() as f:
        for row in list(csv.reader(f))[1:]:
            t = float(row[0])
            c, tid, r, w, _ = map(int, row[1:])
            a, oldtid, oldr, oldw = latest.get(c, (0, tid, 0, 0))
            if tid != oldtid or r < oldr or w < oldw:
                raise ValueError("vCPU thread changed")
            for data, value in ((run, r - oldr), (wait, w - oldw)):
                intervals(data[c], a, t, value / 1e9, home)
            latest[c] = (t, tid, r, w)
    if len(latest) != NCPU or min(v[0] for v in latest.values()) < home:
        raise ValueError(f"{name}: incomplete host data")
    return run, wait


def guest(events, home, bins, apps):
    pulses = [t - int(x[0]) / 1e6 for t, k, x in events if k == "sync"]
    offset = stats.median(pulses)
    jitter = sorted(abs(p - offset) for p in pulses)[int(0.95 * len(pulses))]
    if (
        not any(k == "done" for t, k, x in events)
        or not any(
            k == "freeze" and int(x[0]) / 1e6 + offset > home and x[2] == "0"
            for t, k, x in events
        )
        or any(k == "error" for t, k, x in events)
    ):
        raise ValueError("incomplete trace")
    busy, coverage = ([[0.0] * bins for _ in range(NCPU)] for _ in range(2))
    idle, threads, main = {}, {}, {}
    last = offset
    gaps = []
    overhead = 0
    for _, k, x in events:
        if k not in ("s", "b", "n", "e", "d", "lost", "i"):
            continue
        t = offset + int(x[0]) / 1e6
        if k == "s":
            end = offset + int(x[1]) / 1e6
            if last <= home:
                gaps.append(end - last)
                overhead = int(x[3]) / 1000
            last = end
            continue
        key = int(x[1])
        if k == "i":
            err, value = map(int, x[2:])
            if err:
                raise ValueError("idle_time failed")
            if key in idle:
                a, old = idle[key]
                intervals(busy[key], a, t, t - a - (value - old) / 1e6, home)
                intervals(coverage[key], a, t, t - a, home)
            idle[key] = t, value
        elif k == "b":
            pid, tid, cpu = map(int, x[2:5])
            task = x[5]
            if key in threads:
                raise ValueError("duplicate serial")
            threads[key] = {
                "id": key,
                "pid": pid,
                "tid": tid,
                "cpu": cpu,
                "task": task,
                "name": " ".join(x[6:]),
                "start": t,
                "end": None,
                "state": "active",
                "changed": False,
                "v": [0.0] * bins,
                "total": 0,
            }
            if pid and pid == tid:
                main.setdefault(task, key)
        else:
            th = threads[key]
            if k in ("d", "e"):
                value = int(x[-1])
                delta = value - th["total"]
                if delta < 0:
                    raise ValueError("counter regression")
                intervals(th["v"], max(th["start"], last), t, delta / 1000, home)
                th["total"] = value
            if t > home:
                continue
            if k in ("e", "lost"):
                th.update(end=t, state=k)
            if k in ("n", "e"):
                th["changed"] |= th["cpu"] != int(x[4 if k == "n" else 2])
            if k == "n":
                th["name"] = " ".join(x[6:])
    if len(idle) != NCPU or min(t for t, _ in idle.values()) < home:
        raise ValueError("missing guest counter")
    services = set()
    initial = {}
    for task, i in main.items():
        initial.setdefault(threads[i]["pid"], i)
    rows = []
    for th in threads.values():
        if th["start"] > home:
            continue
        root = threads.get(main.get(th["task"]))
        proc = apps.get(root["pid"], root["name"]) if root else "?"
        if root and root["pid"] == 101:
            proc = "zygote64"
        if root and root["pid"] in SERVICES and root["id"] == initial[root["pid"]]:
            service = SERVICES[root["pid"]]
            proc = {
                "sm": "servicemanager",
                "sf": "surfaceflinger",
                "hwsm": "hwservicemanager",
                "audio": "audioserver",
                "media": "mediaserver",
                "metrics": "mediametrics",
                "gkd": "gatekeeperd",
                "keystore": "keystore2",
            }.get(service, service)
            if th is root:
                services.add((root["cpu"], proc))
        th["process"] = proc
        th["total"] = round(sum(th["v"]), 3)
        th["v"] = [round(v, 3) for v in th["v"]]
        rows.append(th)
    rows.sort(key=lambda r: -r["total"])
    return {
        "busy": busy,
        "coverage": coverage,
        "threads": rows,
        "offset": offset,
        "jitter": jitter,
        "maxgap": max(gaps),
        "period": stats.median(gaps),
        "monitor_ms": overhead,
        "services": sum(c == 0 for c, p in services),
    }


def measure(name):
    points = {}
    apps = {}
    events = []
    size = 0
    for line in (OUT / (name + ".log")).read_text(errors="replace").splitlines():
        if not line:
            continue
        if m := re.search(r"ActivityManager: Start proc (\d+):([^/ ]+)/", line):
            apps[int(m[1])] = m[2]
        for key, pat in MARKERS.items():
            if pat in line and (key != "Preload 完了" or "preloaded " in line):
                points.setdefault(key, float(line.split()[0]))
        if "capcomp-| CT " in line:
            k, *x = line.split("capcomp-| CT ", 1)[1].split()
            events.append((float(line.split()[0]), k, x))
            if k in ("d", "n", "b", "e", "s", "i", "lost"):
                size += len(line.split("capcomp-| ", 1)[1].encode()) + 1
    expected = next((int(x[1]) for _, k, x in events if k == "freeze"), 0)
    if size != expected or (name.startswith("sample") and not events):
        raise ValueError(f"{name}: bad console trace size {size}/{expected}")
    home = points["ホーム表示"]
    bins = math.ceil(home / STEP)
    durations = [d for i, d in split(0, home, home)]
    run, wait = host(name, home, bins)
    result = {
        "name": name,
        "points": points,
        "home": home,
        "dur": durations,
        "run": run,
        "wait": wait,
    }
    if events:
        result.update(guest(events, home, bins, apps))
    return result


def snapshots():
    """One stopped VM per milestone. Never splice these into the live trace."""
    stages = {
        "3s": "3 秒付近",
        "8s": "8 秒付近",
        "server": "SystemServer",
        "ready": "System ready",
        "home": "ホーム表示",
    }
    points = []
    for stage, label in stages.items():
        for path in sorted(OUT.glob(f"moe-{stage}-*.log")):
            trigger = None
            elapsed = None
            for line in path.read_text(errors="replace").splitlines():
                if not line:
                    continue
                t = float(line.split()[0])
                if trigger is None and (
                    t >= int(stage[:-1])
                    if stage.endswith("s")
                    else MARKERS[label] in line
                ):
                    trigger = t
                m = re.search(r"\[Thread\] \{moe\} C=(\d+) .*?([\d.]+) (ms|s)$", line)
                if m:
                    cpu, amount, unit = m.groups()
                    elapsed = float(amount) / (1000 if unit == "ms" else 1)
                    break
            if elapsed is None or trigger is None:
                raise ValueError(f"{path.name}: missing MOE or checkpoint")
            points.append(
                {
                    "name": path.stem,
                    "stage": label,
                    "trigger_s": trigger,
                    "cpu": int(cpu),
                    "moe_s": elapsed,
                }
            )
    if points:
        with (OUT / "moe.csv").open("w") as file:
            out = csv.DictWriter(file, fieldnames=points[0].keys())
            out.writeheader()
            out.writerows(points)
    return points


def export(runs):
    with (
        (OUT / "boots.csv").open("w") as f,
        (OUT / "cpu.csv").open("w") as g,
        (OUT / "threads.csv").open("w") as h,
    ):
        boots, cpus, threads = map(csv.writer, (f, g, h))
        boots.writerow(
            [
                "run",
                "home_s",
                "vcpu_run_s",
                "vcpu_wait_s",
                "registrations",
                "lost",
                "guest_monitor_ms",
                "sync_p95_ms",
                "max_interval_s",
            ]
        )
        cpus.writerow(
            [
                "run",
                "from_s",
                "to_s",
                "cpu",
                "host_run_s",
                "host_wait_s",
                "guest_coverage_s",
                "guest_busy_s",
            ]
        )
        threads.writerow(
            [
                "run",
                "serial",
                "task",
                "process",
                "pid",
                "tid",
                "comm",
                "registration_cpu",
                "cpu_changed",
                "start_s",
                "end_s",
                "state",
                "cpu_ms",
            ]
            + [f"{i * STEP:g}s_ms" for i in range(max(len(r["dur"]) for r in runs))]
        )
        for r in runs:
            rows = r.get("threads", [])
            boots.writerow(
                [
                    r["name"],
                    r["home"],
                    sum(map(sum, r["run"])),
                    sum(map(sum, r["wait"])),
                    len(rows) if rows else "",
                    sum(t["state"] == "lost" for t in rows) if rows else "",
                    r.get("monitor_ms", ""),
                    r.get("jitter", 0) * 1000 if rows else "",
                    r.get("maxgap", ""),
                ]
            )
            for i, d in enumerate(r["dur"]):
                for c in range(NCPU):
                    cpus.writerow(
                        [
                            r["name"],
                            i * STEP,
                            i * STEP + d,
                            c,
                            r["run"][c][i],
                            r["wait"][c][i],
                        ]
                        + ([r["coverage"][c][i], r["busy"][c][i]] if rows else ["", ""])
                    )
            for t in rows:
                threads.writerow(
                    [r["name"]]
                    + [
                        t[k]
                        for k in (
                            "id",
                            "task",
                            "process",
                            "pid",
                            "tid",
                            "name",
                            "cpu",
                            "changed",
                            "start",
                            "end",
                            "state",
                            "total",
                        )
                    ]
                    + t["v"]
                    + [""] * (max(len(x["dur"]) for x in runs) - len(t["v"]))
                )
    with (OUT / "intervals.csv").open("w") as file:
        table = csv.writer(file)
        table.writerow(
            [
                "run",
                "from_s",
                "to_s",
                "cpu",
                "guest_busy_pct",
                "tracked_ms",
                "host_run_pct",
            ]
        )
        for r in runs:
            if "busy" not in r:
                continue
            edges = [t for t in (0, 3, 8, 14, 22.5, 30) if t < r["home"]] + [r["home"]]
            for a, z in itertools.pairwise(edges):
                if z <= a:
                    continue
                span = slice(int(a / STEP), math.ceil(z / STEP))
                for c in range(NCPU):
                    coverage = sum(r["coverage"][c][span])
                    tracked = sum(
                        sum(t["v"][span]) for t in r["threads"] if t["cpu"] == c
                    )
                    table.writerow(
                        [
                            r["name"],
                            a,
                            z,
                            c,
                            100 * sum(r["busy"][c][span]) / coverage
                            if coverage
                            else "",
                            round(tracked, 3),
                            100 * sum(r["run"][c][span]) / (z - a),
                        ]
                    )
    template = HERE / "view.html"
    if template.exists():
        payload = json.dumps(
            {"runs": runs, "step": STEP, "snapshots": snapshots()},
            separators=(",", ":"),
        ).replace("<", "\\u003c")
        (OUT / "index.html").write_text(
            template.read_text().replace("/*DATA*/", payload)
        )


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: python3 bench/cpu/analyze.py sample1 control1 linux1 ...")
    runs = [measure(name) for name in sys.argv[1:]]
    export(runs)
    for r in runs:
        print(r["name"], r["home"], *[round(sum(v), 2) for v in r["run"]])
        if "busy" in r:
            print(
                "services on 0",
                r["services"],
                "busy",
                *[round(sum(v), 2) for v in r["busy"]],
            )
