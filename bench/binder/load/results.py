"""Decode one boot of the concurrent Binder benchmark."""
import re

pools = (1, 2, 4, 8)
header = ("guest vcpus run clients threads payload count rpc_s mean_us p50_us p99_us max_us "
          "active_threads min_count max_count start_skew_us elapsed_ms").split()
modes = ("plain", "object", "fd", "both")


def decode(text, path, ghz, guest, cpus, repeat, pool):
    expected = {(clients, 0) for clients in pools}
    if pool in (1, 8):
        expected.update((pool, mode) for mode in range(1, 4))
    if b"BENCH_DONE" not in text or b"FAIL:" in text:
        raise RuntimeError(f"guest did not finish: {path}")
    for row in re.findall(rb"LOAD ((?:[0-9]+ ){14}[0-9]+)", text):
        (clients, threads, mode, n, elapsed, total, p50, p99, peak, active,
         low, high, skew, interval, ns) = map(int, row.split())
        if (threads != pool or (clients, mode) not in expected or not 0 < active <= pool
                or not 0 < low <= n / clients <= high or not 0 < p50 <= p99 <= peak
                or not 0 <= skew < interval or abs(interval / ghz - ns) > ns * .03):
            raise RuntimeError(f"invalid measurement: {path}, {row!r}")
        expected.remove((clients, mode))
        us = ghz * 1000
        yield [guest, cpus, repeat, clients, pool, modes[mode], n, n * ghz * 1e9 / elapsed,
               total / n / us, p50 / us, p99 / us, peak / us, active, low, high,
               skew / us, elapsed / us / 1000]
    if expected:
        raise RuntimeError(f"missing results: {path}, {expected}")
