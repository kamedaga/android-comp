"""Compare the unmodified and IPI-enabled Fiasco kernels, incl. prior baseline."""
from collections import defaultdict
import csv
from statistics import median
from summary import base, summarize

summarize(["rcu-gate"], "rcu-gate.csv", ["guest", "vcpus", "operation"],
          ["mean_us", "p99_us", "p50_us"])
data = defaultdict(list)
for tag in ["baseline", "rcu-control", "rcu-binder"]:
    with (base / tag / "results.csv").open() as src:
        for row in csv.DictReader(src):
            if row["guest"] in ("l4", "l4-ipi"):
                key = tuple(int(row[k]) for k in ("vcpus", "bytes", "window"))
                data[key, row["guest"]].append(row)

keys = sorted({key for key, _ in data})
if len(keys) != 4 * 26:
    raise ValueError("Expected 26 cases per CPU configuration")
with (base / "rcu-binder.csv").open("w", newline="") as out:
    writer = csv.writer(out)
    metrics = ["batch_p50_us", "batch_p99_us", "messages_per_s"]
    writer.writerow(["vcpus", "bytes", "window", "stock_runs", "ipi_runs"] +
                    [prefix + field for prefix in ("stock_", "ipi_") for field in metrics])
    for key in keys:
        cases = [data[key, guest] for guest in ("l4", "l4-ipi")]
        for rows in cases:
            if len(rows) < 3 or sorted(int(r["run"]) for r in rows) != list(range(1, len(rows)+1)):
                raise ValueError(f"Missing or duplicate measurements {key}")
        writer.writerow([*key, *(len(rows) for rows in cases),
                         *(round(median(float(r[m]) for r in rows), 6) for rows in cases for m in metrics)])
print(base / "rcu-binder.csv")
