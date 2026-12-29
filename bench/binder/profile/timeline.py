"""Match echoes by client RTT boundaries using the common KVM guest TSC."""
from bisect import bisect_left
from collections import Counter
from pathlib import Path
import re

def read_data(path):
    return re.sub(rb"\033\[[0-9;]*m", b"", path.read_bytes()).decode(errors="replace")

def samples(text):
    rows = re.findall(r"RPC (\d+) (\d+) ([0-9a-f]+) ([0-9a-f]+) ([0-9a-f]+)", text)
    assert len(rows) == 9 * 128, len(rows)
    for n, idx, start, reply, end in rows:
        yield int(n), int(idx), int(start, 16), int(reply, 16), int(end, 16)

def markers(text):
    counts = {task:int(n) for task,n in re.findall(r"EVENTS ([CSLM]) (\d+)",text)}
    assert set(counts) in (set("CS"),set("CSLM"))
    events = []
    for task, length in counts.items():
        lines = re.findall(r"EV "+task+r" ([a-f0-9 ]+)", text)
        records = [int(x,16) for line in lines for x in line.split()]
        assert len(records)==4*((length+3)//4), (task,len(records),length)
        events.extend((x>>8, task+chr(x&255)) for x in records[:length])
    return sorted(events)

def traces(text):
    events = markers(text)
    for n,idx,start,reply,end in samples(text):
        assert start < reply < end < 2**56
        lo = bisect_left(events, (start,))
        hi = bisect_left(events, (end,))
        row = [(start,'start'), *events[lo:hi], (reply,'reply'), (end,'end')]
        yield n, idx, sorted(row)

if __name__ == "__main__":
    import sys
    path=Path(sys.argv[1])
    ghz=float((path.parent/'environment.txt').read_text().splitlines()[0])
    counts=Counter()
    for n, idx, row in traces(read_data(path)):
        counts[' '.join(name for t,name in row)] += 1
        if idx==4 and n in [64,433,1024]:
            print(n,' '.join(f'{name}={(t-row[0][0])/ghz/1000:.2f}' for t,name in row))
    for seq,count in counts.most_common(6):
        print(count,seq)
