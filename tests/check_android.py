import os
from pathlib import Path
import sys
from check import capture, require

log = Path("build/android.log")
try:
    output = capture(sys.argv[1:], log, int(os.getenv("L4RE_CHECK_TIMEOUT", "40")))
    require("[capcomp-suite] complete cases=5 failed=0" in output, "Android tasks failed")
    for role in ("parent", "child", "app"):
        require(f"!{role}-debug" not in output, f"Compact logging lost in {role}")
    require("kmsg-debug" not in output, "Boot logging printed a kmsg debug record")
    require("boot-filtered" not in output, "Boot logging printed an unrelated tag")
    for role in ("writer", "reader", "app", "legacy", "boot"):
        require(f"[capcomp-result] case={role} status=0" in output, f"Missing task {role}")
    for line in ("<4>kmsg-warning", "<3>kmsg-error",
                 "I/probe: legacy-options", "I/Zygote: boot-visible",
                 "F/probe: boot-fatal", "E/probe: boot-crash",
                 "I/probe: profile-groups-and-timer-slack",
                 "PASS: private tmpfs, user symlink and CE/DE mounts.",
                 "PASS: saved IDs and suspend capability.",
                 "PASS: Launcher reaped failed fork.",
                 "PASS: external PID allocation, retry and retirement.",
                 "PASS: app thread shares identity without process creation.",
                 "PASS: Launcher credentials on Binder RPC.",
                 "PASS: Binder RAM file delegation and failed reply recovery.",
                 "PASS: Launcher reaped app.",
                 "PASS: control sockets and read-only property.",
                 "PASS: abstract socket uses Linux transport.",
                 "PASS: private storage bind and mount table.",
                 "PASS: Zygote request and reply.",
                 "PASS: property service and descriptor aliases.",
                 "PASS: cross-task property mapping and futex notification.",
                 "PASS: shared directories, SELinux access and Binder registration.",
                 "PASS: connected cross-task socket survived fork.",
                 "PASS: three modules, fork, logdw and disconnect.",
                 "I/probe: parent-log", "I/probe: child-log", "I/probe: app-log"):
        require(line in output, f"Missing output {line}")
        print(line)
except (OSError, RuntimeError) as error:
    sys.exit(f"FAIL: {error}. See {log}")
