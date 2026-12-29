"""Timestamp guest console and collect host vCPU runtime (including VM exits)."""

import csv
import os
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

from qmp import request

name = sys.argv[1]
# A diagnostic boot stops once, after the requested milestone. JDB therefore
# cannot delay that milestone. Keep these runs out of the timing comparison.
snapshot = os.environ.get("CPU_SNAPSHOT")
markers = {
    "server": "Entered the Android system server",
    "ready": "System now ready",
    "home": "Displayed com.android.launcher3",
}
start = time.monotonic()
p = subprocess.Popen(
    sys.argv[2:],
    stdout=subprocess.PIPE,
    stderr=subprocess.STDOUT,
    stdin=subprocess.PIPE if snapshot else subprocess.DEVNULL,
)
Path(name + ".pid").write_text(str(p.pid))
stop = threading.Event()


def sample():
    group = Path(f"/proc/{p.pid}/task")
    cpus = {}
    with open(name + ".host.csv", "w", buffering=1) as f:
        out = csv.writer(f)
        out.writerow(["seconds", "cpu", "tid", "run_ns", "wait_ns", "slices"])
        while not stop.is_set():
            try:
                if not cpus and "-qmp" in sys.argv and Path(name + ".qmp").exists():
                    try:
                        results = request(name + ".qmp", "query-cpus-fast")
                    except ValueError:
                        results = request(name + ".qmp", "query-cpus")
                    cpus = {
                        v["cpu-index" if "cpu-index" in v else "CPU"]: group
                        / str(v["thread-id" if "thread-id" in v else "thread_id"])
                        for v in results
                    }
                if len(cpus) != 6:
                    for task in group.iterdir():
                        try:
                            m = re.match(r"CPU (\d+)/KVM", (task / "comm").read_text())
                        except (OSError, UnicodeError):
                            continue
                        if m:
                            cpus[int(m[1])] = task
                t = round(time.monotonic() - start, 6)
                for cpu, task in sorted(cpus.items()):
                    out.writerow(
                        [t, cpu, task.name, *(task / "schedstat").read_text().split()]
                    )
            except (OSError, ValueError, EOFError, KeyError):
                cpus.clear()
            stop.wait(0.1)


worker = threading.Thread(target=sample, daemon=True)
worker.start()
with open(name + ".log", "w", buffering=1) as out:
    for data in p.stdout:
        t = time.monotonic() - start
        s = re.sub(r"\x1b\[[\d;]*[a-zA-Z]", "", data.decode("utf8", "replace")).rstrip()
        print(f"{t:.6f}", s, file=out)
        if snapshot:
            if snapshot in markers:
                trigger = markers[snapshot] in s
            else:
                trigger = t >= float(snapshot.removesuffix("s"))
            if trigger:
                snapshot = None
                p.stdin.write(b"\x1b")
                p.stdin.flush()
                time.sleep(0.12)
                p.stdin.write(b"Q")
                p.stdin.flush()
stop.set()
worker.join()
sys.exit(p.wait())
