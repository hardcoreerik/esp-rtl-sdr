"""Summarize one or more serial benchmark logs. Missing runs/failures are not hidden."""
import argparse
import math
import re
from pathlib import Path

def fields(line):
    return dict(re.findall(r"(\w+)=([^\s]+)", line))

def summarize(values):
    if not values:
        return "not measured"
    v = sorted(values)
    q = lambda p: v[max(0, math.ceil(p*len(v))-1)]/1000
    return f"n={len(v)} min={v[0]/1000:.3f} p50={q(.5):.3f} p95={q(.95):.3f} p99={q(.99):.3f} max={v[-1]/1000:.3f} ms"

def runs(lines):
    current = None
    for line in lines:
        if "BENCH BEGIN " in line:
            if current is not None:
                yield current
            current = (fields(line), [], None)
        elif current is not None and "BENCH HOP " in line:
            current[1].append(fields(line))
        elif current is not None and "BENCH END " in line:
            yield (current[0],current[1],fields(line))
            current=None
    if current is not None:
        yield current

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("logs",nargs="+",type=Path)
    args=ap.parse_args()
    bad=0
    for p in args.logs:
        found=False
        for cfg,rows,end in runs(p.read_text(encoding="utf-8",errors="replace").splitlines()):
            found=True
            good=[r for r in rows if r.get("ok")=="1"]
            expected=int(cfg["hops"])
            passed=(end is not None and end.get("failures")=="0" and
                    int(end.get("completed","-1"))==expected and len(rows)==len(good)==expected and
                    [int(r["i"]) for r in rows]==list(range(expected)))
            print(f"{p}: {cfg} rows={len(rows)} successful={len(good)} status={'PASS' if passed else 'FAIL/INCOMPLETE'}")
            for key in ("control_us","metadata_us","guard_passed_us","rf_us"):
                print(" ",key,summarize([int(r[key]) for r in good if int(r.get(key,-1))>=0]))
            bad+=not passed
        if not found:
            print(f"{p}: NO RUNS")
            bad+=1
    return int(bool(bad))

if __name__=="__main__":
    raise SystemExit(main())
