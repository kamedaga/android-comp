"""Additive elapsed time, with concurrent spans explicitly kept separate."""
import argparse
from bisect import bisect_left
from collections import defaultdict
import csv
from pathlib import Path
import re
from statistics import mean, median
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'profile'))
from timeline import markers, read_data, samples

root = Path(__file__).resolve().parents[3]/"build/binder-bench/breakdown"
sizes = (0,64,432,433,480,481,1024,4096,65536)
# The direct and receiver paths both end with receive_reply(). Reconstruct the
# receive and acknowledgment endpoints from the path actually taken.
ends = dict(entry="Cg", gate="CG", encode_send="Cs", request_ipc="Sr",
            accept="SA", handoff="Sy", service="ST", reply_encode="SE",
            reply_prepare="SS", reply_ipc="recv", receive="CB", decode="ack",
            resume="Cy", return_user="reply", free="end")
latencies, stages, other, details, series, spans = [], [], [], [], [], []

def write(file, rows):
    with (root/file).open("w",newline="") as f:
        w = csv.DictWriter(f,fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)

def latency(key, data, scale):
    us = sorted(t/scale for t in data)
    latencies.append(dict(**key,count=len(us),mean=mean(us),p50=median(us),p99=us[int(.99*len(us))]))

def analyze(text, scale, key):
    events = markers(text)
    stamps = defaultdict(list)
    for tick, name in events:
        stamps[name].append(tick)
    assert len(stamps['SU'])==len(stamps['SV'])
    assert all(u<v for u,v in zip(stamps['SU'],stamps['SV']))
    for n,i,start,reply,end in samples(text):
        sample = dict(**key,bytes=n,sample=i)
        def between(name,lower=start,upper=end):
            times = stamps[name]
            return times[bisect_left(times,lower):bisect_left(times,upper)]
        def one(name,lower=start,upper=end):
            a=between(name,lower,upper)
            assert len(a)==1,(sample,name,a)
            return a[0]
        ts = dict(start=start,reply=reply,end=end)
        for name in ("Cg","CG","Cs","SA","Sy","ST","SE","CB","Cy"):
            ts[name]=one(name)
        ts['Sr']=between('Sr',ts['Cs'],ts['SA'])[-1]
        ts['SS']=(between('SS') or between('Ss'))[0]
        direct=bool(between('CK'))
        ts['recv']=between('CR' if direct else 'Cr',ts['SS'],ts['CB'])[-1]
        ts['ack']=one('CK' if direct else 'CA')
        cursor=start
        parts={}
        for k,name in ends.items():
            assert ts[name]>=cursor,(sample,name,ts)
            parts[k]=ts[name]-cursor
            cursor=ts[name]
        assert sum(parts.values())==end-start
        stages.append(dict(**sample,**{k:v/scale for k,v in parts.items()},total=(end-start)/scale))

        # Last-reference release may cross an RTT boundary. Match the reset
        # strictly by the server's own serial order, including warmup RPCs.
        idx=bisect_left(stamps['SU'],ts['SS'])
        u,v=stamps['SU'][idx],stamps['SV'][idx]
        last_u,last_v=stamps['SU'][idx-1],stamps['SV'][idx-1]
        assert last_u<last_v<ts['ST']<ts['SS']<u<v
        def overlap(a,b,c,d):
            return max(0,min(b,d)-max(a,c))/scale
        coverage=dict(direct=int(direct), Gate_reset=(v-u)/scale,
                      previous_pending=int(last_u<=start<last_v),
                      previous_end_in_handoff=int(ts['SA']<=last_v<=ts['Sy']),
                      prior_handoff_overlap=overlap(last_u,last_v,ts['SA'],ts['Sy']),
                      reset_resume_overlap=overlap(u,v,ts['ack'],ts['Cy']),
                      reset_past_end=int(v>end),
                      ack_call=(one('Ck')-ts['ack'])/scale if direct else 0,
                      combined=(parts['handoff']+parts['resume'])/scale)
        other.append(dict(**sample,**coverage))
        spans.append(dict(**sample,previous_start=(last_u-start)/scale,
                          previous_end=(last_v-start)/scale,reset_start=(u-start)/scale,
                          reset_end=(v-start)/scale))
        if key['mode']=='detail':
            def span(a,b,lower=start,upper=end):
                t=one(a,lower,upper)
                return (one(b,t,upper)-t)/scale
            sw=one('Sw',ts['SA'])
            waits=between('Ci',one('Ct'),ts['Sy'])
            delivered=ts['Sy']
            irq=between('CD')
            irq_times=[(stamps['CJ'][bisect_left(stamps['CJ'],t)]-t)/scale for t in irq]
            r=one("Sm",ts['Sr'],ts['SA'])
            l=one("SL",r,ts['SA'])
            lock=span('L1','L2',start,ts['Cg'])+span('L1','L2',reply,end)
            # The interval around mutex/cond syscalls can include a switch away.
            d=dict(entry_lock=lock, server_capture=(r-ts['Sr'])/scale,
                   server_lock=(l-r)/scale, server_decode=span("Sd","Sb"),
                   ack_to_send_return=span("SA","Ct"), wait_before_delivery=int(bool(waits)),
                   send_to_wait=(waits[0]-one('Ct'))/scale if waits else 0,
                   wake_to_delivery=max(0,delivered-sw)/scale,
                   server_was_asleep=int(bool(between("M8",ts['SA'],ts['Sy']))),
                   pop=span("Cp","Cq"),client_release=span('Cf','CF'), irq_count=len(between('CD')),
                   gate_reset=(v-u)/scale,
                   irq_service=sum(irq_times),
                   client_encode=span('Ce','CE'), syscall_before_ioctl=span('L1','Cu',start,ts['Cg']),
                   after_ioctl=span('Cx','L6',ts['Cy'],reply),
                   decode_to_user=(reply-ts['Cy'])/scale)
            details.append(dict(**sample,**d))
        if n==64 and key["run"]==1:
            first=bisect_left(events,(start,))
            last=bisect_left(events,(end,))
            for t,mark in sorted([(start,"start"),*events[first:last],(reply,"reply"),(end,"end")]):
                series.append(dict(**sample,us=(t-start)/scale,event=mark))

def group(rows, keys, measure, fn):
    groups=defaultdict(list)
    for row in rows:
        groups[tuple(row[k] for k in keys)].append(row)
    return [dict(zip(keys,key),count=len(items),**{m:round(fn(r[m] for r in items),6) for m in measure})
            for key,items in sorted(groups.items())]

def read_boot(path,mode,cpu,run,scale):
    text=read_data(path)
    assert "FAIL:" not in text
    key=dict(cpu=cpu,mode=mode,run=run)
    if mode=='raw':
        raw=re.findall(r"RAW (\d+) (\d+) (\d+) (\d+) (\d+)",text)
        assert len(raw)==5 and "RAW_DONE" in text
        for row in raw:
            n,count,total,p50,p99=map(int,row)
            latencies.append(dict(**key,bytes=n,count=count,mean=total/count/scale,p50=p50/scale,p99=p99/scale))
    else:
        assert "PROFILE_DONE" in text,path
        obs=defaultdict(list)
        for n,i,x,y,z in samples(text):
            assert x<y<z and i==len(obs[n])
            obs[n].append(z-x)
        assert list(obs)==list(sizes)
        for n,values in obs.items():
            assert len(values)==128
            latency(dict(**key,bytes=n),values,scale)
        if mode!="control":
            analyze(text,scale,key)

if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("tags",nargs="+")
    parser.add_argument("--limit",type=int)
    args=parser.parse_args()
    for tag in args.tags:
        base=root/tag
        env=(base/"environment.txt").read_text()
        scale=float(env.splitlines()[0])*1000
        cpu=int(re.search(r"-smp (\d+)",env)[1])
        for mode in ["raw","control","light","detail"]:
            runs=args.limit or len(list(base.glob('raw-*.log')))
            assert runs>0
            for run in range(1,runs+1):
                read_boot(base/f"{mode}-{run}.log",mode,cpu,run,scale)
    write("boots.csv",latencies)
    keys=['cpu','mode','bytes']
    write("latency.csv",group(latencies,keys,['mean','p50','p99'],median))
    for name,rows in [('stages',stages),('overlap',other),('details',details)]:
        write(name+"-samples.csv",rows)
        write(name+".csv",group(rows,keys,list(rows[0])[5:],mean))
    write("timeline64.csv",series)
    write("release.csv",spans)
    write("scheduling.csv",group([dict(**s,prior=o['previous_end_in_handoff']) for s,o in zip(stages,other)],
                                  keys+['prior'],['handoff','resume','total'],mean))
