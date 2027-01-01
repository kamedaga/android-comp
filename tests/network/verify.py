from collections import Counter
import os
from pathlib import Path
import re
import sys

from check import capture, require

suite = sys.argv[1]
path = Path("build", suite + ".log")
log = capture(sys.argv[2:], path, int(os.getenv("L4RE_CHECK_TIMEOUT", "30")))
require("complete cases=1 failed=0" in log, f"Network test failed, see {path}")
if suite == "netd":
    markers = ["11 helpers exercised, longest prefix match verified",
               "cgroup manage verified", "bpffs reader verified", "PASS: netd.o on L4Re"]
    calls = Counter(re.findall(r"inet_socket_create uid=(\d+)", log))
    require(calls == {"10123": 7, "110123": 3, "10124": 4, "10125": 4, "110124": 4},
            f"Unexpected socket hooks {calls}, see {path}")
else:
    markers = ["Loaded object: /apex/com.android.tethering/etc/bpf/netd_shared/netd.o",
               "Loaded object: /apex/com.android.tethering/etc/bpf/net_shared/clatd.o",
               "path=/system/bin/bpfloader", "network: netbpfload exited with 0",
               "libnetd_updatable_init success", "path=/system/bin/iptables-restore",
               "path=/system/bin/ip6tables-restore", "Creating child chains",
               "Setting up FirewallController hooks", "Initializing RouteController:",
               "resolv_init: Initializing resolver",
               "bpffs traffic verified",
               "PASS: guest rtnetlink, UID isolation and virtio-net UDP/TCP",
               "PASS: Android BPF loader, netd hooks and Netstack3 loopback"]
    require(not re.search(r"netd +\| .*Guest exited:", log), f"netd terminated, see {path}")
    for error in ("Unable to start NetlinkManager", "Failed to initialize RouteController", "network: netd exited with", "iptables error:", "xtables: unsupported"):
        require(error not in log, f"{error}, see {path}")
for marker in markers:
    require(marker in log, f"Missing {marker}, see {path}")
    print(marker)
