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
                    "Direct Binder RPC with capability credentials",
                    "Large Binder transaction and reply",
                    "Binder nested RPC, thread pool and ordered oneway",
                    "Binder node identity and owner reference release",
                    "Binder death notification and polling",
                    "Binder fd and shared memory transfer",
                    "Binder borrowed FD lifetime and reuse",
                    "Binder nodes transferred to third Task"):
        require(f"PASS: {feature}." in output, f"Missing test {feature}")
        print(f"PASS: {feature}")
except (OSError, RuntimeError) as error:
    sys.exit(f"FAIL: {error}. See {log}")
