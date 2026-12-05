"""Summarize trace-enabled retunes. Not USB wire timing or RF proof."""
import argparse
import json
import re
from collections import defaultdict
from pathlib import Path

BEGIN=re.compile(r"ep0 retune begin")
END=re.compile(r"retune phases us:.*?result=(-?\d+)")
CTRL=re.compile(r"ep0 timing us: submit=(-?\d+) callback=(-?\d+) wake=(-?\d+) value=([0-9a-f]+) index=([0-9a-f]+) attempt=(\d+) result=(-?\d+)", re.I)
SKIP=re.compile(r"ep0 v4l gpio: reused=(\d+) skipped=(\d+) result=(-?\d+)")

def category(v,i):
    if i in (0x0600,0x0610): return "tuner_i2c"
    if v in (0x3004,0x3003,0x3001) and i==0x0210: return "gpio"
    if v==0x2148 and i==0x0110: return "fifo"
    if v==0x0120 and i in (0x0011,0x000a): return "repeater"
    return "other"

def stats(xs):
    if not xs: return None
    xs=sorted(xs)
    def p(n): return xs[max(0,(n*len(xs)+99)//100-1)]
    return dict(n=len(xs),min=xs[0],p50=p(50),p95=p(95),p99=p(99),max=xs[-1],total=sum(xs))

def summarize(lines):
    # Ignore boot/initialization and unrelated transfers outside explicit windows.
    # Single receiver only; logs must be captured with TRACE ON.
    windows=[]; active=None
    for line in lines:
        if BEGIN.search(line):
            if active is not None: windows.append(active)
            active=dict(records=[],skipped=0,result=None)
        if active is None: continue
        m=CTRL.search(line)
        if m:
            submit,cb,wake=map(int,m.group(1,2,3))
            v,i=int(m[4],16),int(m[5],16)
            active["records"].append((category(v,i),submit,cb,wake,int(m[6]),int(m[7])))
        m=SKIP.search(line)
        if m and int(m[3])==0: active["skipped"]+=int(m[2])
        m=END.search(line)
        if m:
            active["result"]=int(m[1]);windows.append(active);active=None
    if active is not None: windows.append(active)
    complete=[w for w in windows if w["result"]==0 and w["records"]]
    groups=defaultdict(list)
    for w in complete:
        for row in w["records"]: groups[row[0]].append(row)
    def metrics(rs):
        return dict(attempts=len(rs),retry_attempts=sum(r[4]>0 for r in rs),failed_callbacks=sum(r[5]!=0 for r in rs),
                    submit_us=stats([r[1] for r in rs]),submit_to_callback_us=stats([r[2] for r in rs]),
                    callback_to_wake_us=stats([r[3] for r in rs]),submit_to_wake_us=stats([r[2]+r[3] for r in rs]))
    return dict(windows=len(windows),successful_traced_windows=len(complete),
                incomplete_or_failed=len(windows)-len(complete),
                skipped_gpio=stats([w["skipped"] for w in complete]),
                completed_attempts_per_retune=stats([len(w["records"]) for w in complete]),
                callback_wall_us_per_retune=stats([sum(r[2]+r[3] for r in w["records"]) for w in complete]),
                by_category={k:metrics(v) for k,v in sorted(groups.items())})

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("log",type=Path)
    a=p.parse_args()
    result=summarize(a.log.read_text(encoding="utf-8",errors="replace").splitlines())
    print(json.dumps(result,indent=2))
    return 0 if result["successful_traced_windows"] and not result["incomplete_or_failed"] else 1

if __name__=="__main__": raise SystemExit(main())
