"""Generate additive (wall clock) intervals and independent component timings."""
from collections import defaultdict
from statistics import median, mean
import csv
from pathlib import Path
import re
from timeline import read_data, samples, traces

root = Path(__file__).resolve().parents[3] / "build/binder-bench/profile"
rows = []
segments = []
component = []

def write(name, items):
    with (root/name).open("w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=items[0].keys())
        w.writeheader()
        w.writerows(items)

def profile(text, scale, run):
    for n, seq, events in traces(text):
        # A deletion IRQ also returns from ipc_wait. Pair only the receive
        # immediately preceding the actual frame with the matching IPC.
        ts = {name:t for t,name in events}
        ts["recv"] = max(t for t,name in events if name=="Cr" and t<ts["Cd"])
        points = [
            ("request_entry","Cg"),("reply_gate_create","CG"),("request_encode","Cs"),
            ("request_transport","Sr"),("server_before_decode","Sd"),("request_decode","SA"),
            ("request_ack","Ct"),("server_handoff","Sy"),("server_ioctl","ST"),
            ("reply_encode","Ss"),("reply_transport","recv"),("client_before_decode","Cd"),
            ("reply_decode","CA"),("reply_ack","St"),("client_handoff","Cy"),
            ("return_to_guest","reply"),("free_buffer","end")]
        start = ts["start"]
        fields = dict(run=run,bytes=n,sample=seq)
        for name, tag in points:
            if ts[tag]<start:
                raise ValueError(f"Unexpected scheduling order, run={run} n={n} seq={seq}: {events}")
            fields[name] = (ts[tag]-start)/scale
            start = ts[tag]
        fields["total"] = (ts["end"]-ts["start"])/scale
        assert abs(sum(fields[name] for name,_ in points) - fields["total"]) < 1e-6
        segments.append(fields)

        def span(a,b):
            assert ts[b]>=ts[a],(n,seq,a,b)
            return (ts[b]-ts[a])/scale
        detail = dict(run=run,bytes=n,sample=seq)
        for task, direction in [("C","request"),("S","reply")]:
            detail[direction+"_alloc_attach"] = span(task+"a",task+"b") if task+"a" in ts else 0
            other = 'S' if task=='C' else 'C'
            detail[direction+"_info_attach"] = span(other+"i",other+"j") if other+"i" in ts else 0
            detail[direction+"_copy_detach"] = span(other+"j",other+"k") if other+"j" in ts else 0
        detail["previous_cleanup_at_server"] = int(any(ts['Sr']<t<ts['Sd'] and name=='Sq' for t,name in events))
        detail["deletion_irqs"] = sum(name=='CD' for t,name in events)
        detail["client_call_pop"] = span('Cp','Cq')
        component.append(detail)

def run(tag, modes):
    base = root/tag
    scale = 1000*float((base/'environment.txt').read_text().splitlines()[0])
    expected = None
    for mode in modes:
        paths = sorted(base.glob(mode+'-*.log'))
        ids = sorted(int(f.stem.split("-")[-1]) for f in paths)
        if expected is None:
            expected = list(range(1, len(ids) + 1))
        assert ids == expected and len(ids) >= 3, mode
        for path in paths:
            trial = int(path.stem.split('-')[-1])
            text = read_data(path)
            series = defaultdict(list)
            if mode=='raw':
                raw = re.findall(r"RAW (\d+) (\d+) (\d+) (\d+) (\d+)",text)
                assert len(raw)==5 and "RAW_DONE" in text
                for line in raw:
                    n,count,total,p50,p99 = map(int,line)
                    rows.append(dict(test=tag,mode=mode,run=trial,bytes=n,count=count,
                                     p50_us=p50/scale,p99_us=p99/scale,mean_us=total/count/scale))
                continue
            assert 'PROFILE_DONE' in text and 'FAIL:' not in text
            for n,seq,x,y,z in samples(text):
                assert seq==len(series[n]) and x<y<z
                series[n].append((z-x)/scale)
            for n,v in series.items():
                assert len(v)==128
                rows.append(dict(test=tag,mode=mode,run=trial,bytes=n,count=len(v),
                                 p50_us=median(v),p99_us=sorted(v)[int(len(v)*.99)],mean_us=mean(v)))
            if mode=='probed':
                profile(text, scale, trial)

def group(values, keys, fields, aggregate):
    groups=defaultdict(list)
    for row in values:
        groups[tuple(row[k] for k in keys)].append(row)
    for key,group_rows in groups.items():
        yield dict(zip(keys,key),count=len(group_rows),
                   **{k:round(aggregate(row[k] for row in group_rows),5) for k in fields})

run("measurement", ["raw","control","probed"])
run("variants-test", ["control","noirq","fixed"])
write("boots.csv",rows)
write("latency.csv",list(group(rows,["test","mode","bytes"],["p50_us","p99_us","mean_us"],median)))
for name,values in (("stages",segments),("components",component)):
    write(name+"-samples.csv",values)
    write(name+".csv",list(group(values,["bytes"],list(values[0])[3:],mean)))
