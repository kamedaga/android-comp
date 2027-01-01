import os
from pathlib import Path
import sys
from check import capture, require

log = Path("build/launcher.log")
try:
    output = capture(sys.argv[1:], log, int(os.getenv("L4RE_CHECK_TIMEOUT", "40")))
    require("[capcomp-suite] complete cases=2 failed=0" in output, "Launcher test failed")
    for event in ("spawn", "specialized", "reap"):
        require(output.count("[launcher] " + event + " ") == 3, "Unexpected count for " + event)
    for line in ("[launcher] reserved request=", "[launcher] approved owner=",
                 "uid=1000 context=u:r:system_server:s0", "uid=1000 context=u:r:platform_app:s0",
                 "PASS: independent app CoW budgets.",
                 "PASS: Launcher signal grants for equal UIDs.",
                 "PASS: read-only process snapshots and remote profile targets.",
                 "PASS: cross-task profile and priority.", "PASS: fixed child grants.", "PASS: separate grants for same UID."):
        require(line in output, "Missing " + line)
        print(line)
except (OSError, RuntimeError) as error:
    sys.exit(f"FAIL: {error}. See {log}")
