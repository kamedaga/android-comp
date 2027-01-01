import os
from pathlib import Path
import sys
from check import capture, require

log = Path("build/binder.log")
try:
    output = capture(sys.argv[1:], log, int(os.getenv("L4RE_CHECK_TIMEOUT", "40")))
    require("[capcomp-suite] complete cases=5 failed=0" in output, "Binder tasks failed")
    for case in ("denied", "fork", "manager", "owner", "delegated"):
        require(f"[capcomp-result] case={case} status=0" in output, f"Missing task {case}")
    for feature in ("Binder credential absent", "Binder module restored on fork",
                    "Binder blocked reader wakes on descriptor close",
                    "Direct Binder RPC with capability credentials",
                    "Large Binder transaction and reply",
                    "Binder priority inheritance and restoration",
                    "Binder registered callback flags and nested RPC",
                    "Binder rotating FD identity and reuse",
                    "Binder nested RPC, thread pool and ordered oneway",
                    "Binder oneway fallback and ring growth",
                    "Binder oneway after last handle release",
                    "Binder node identity and owner reference release",
                    "Binder transfer reuse and fallback", "Binder overlapping transfers",
                    "Binder reply before read", "Binder death during RPC",
                    "Binder death notification and polling",
                    "Binder fd and shared memory transfer",
                    "Binder stream multi-part SCM_RIGHTS",
                    "Binder borrowed FD lifetime and reuse",
                    "Binder nodes transferred to third Task"):
        require(f"PASS: {feature}." in output, f"Missing test {feature}")
        print(f"PASS: {feature}")
except (OSError, RuntimeError) as error:
    sys.exit(f"FAIL: {error}. See {log}")
