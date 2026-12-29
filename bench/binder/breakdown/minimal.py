"""Paired control and four markers only: two boundaries for each handoff."""
import csv
from pathlib import Path
from statistics import mean,median
from collections import defaultdict
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'profile'))
from timeline import read_data,samples,traces

root=Path(__file__).resolve().parents[3]/"build/binder-bench/breakdown"
base=root/"minimal"
scale=float((base/"environment.txt").read_text().splitlines()[0])*1000
totals=defaultdict(list)
values=defaultdict(list)
count=len(list(base.glob("control-*.log")))
assert count>=3
for run in range(1,count+1):
    for mode in ["control","minimal"]:
        text=read_data(base/f"{mode}-{run}.log")
        assert "PROFILE_DONE" in text and "FAIL:" not in text
        by_size=defaultdict(list)
        for n,i,a,b,c in samples(text):
            by_size[n].append((c-a)/scale)
        for size,obs in by_size.items():
            assert len(obs)==128
            totals[size,mode].append(median(obs))
        if mode=="control":
            continue
        for n,i,row in traces(text):
            ts={k:t for t,k in row}
            ack=ts["CK"] if "CK" in ts else ts["CA"]
            assert len(row)==7 and ts['SA']<=ts['Sy']<=ack<=ts['Cy']
            values[n].append(((ts['Sy']-ts['SA'])/scale,(ts['Cy']-ack)/scale,
                              (ts['end']-ts['start'])/scale))
with (root/'minimal.csv').open('w') as f:
    out=csv.writer(f)
    out.writerow('bytes count control_p50 minimal_p50 handoff resume combined total share'.split())
    for n,rows in values.items():
        a,b,c=map(mean,zip(*rows))
        out.writerow([n,len(rows),median(totals[n,'control']),median(totals[n,'minimal']),a,b,a+b,c,(a+b)/c])
