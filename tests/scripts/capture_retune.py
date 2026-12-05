"""Capture one already-flashed, idle benchmark board. Does not flash or control RF."""
import argparse
from datetime import datetime, timezone
from pathlib import Path
import time
import serial

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--port",required=True)
    p.add_argument("--rate",type=int,default=240000)
    p.add_argument("--bytes",type=int,default=4096)
    p.add_argument("--count",type=int,default=4)
    p.add_argument("--fa",type=int,required=True)
    p.add_argument("--fb",type=int,required=True)
    p.add_argument("--hops",type=int,default=100)
    p.add_argument("--grace",type=int,default=0)
    p.add_argument("--guard",type=int,default=0,help="application-selected settling guard in microseconds")
    p.add_argument("--tones",type=int,nargs=2)
    p.add_argument("--trace",action="store_true")
    p.add_argument("--gpio-reuse",action="store_true",help="experimental V4L hot-retune GPIO replay suppression")
    p.add_argument("--timeout",type=float,default=600)
    p.add_argument("--log",type=Path)
    a=p.parse_args()
    if not 1<=a.hops<=10000 or not 0<=a.grace<=800 or not 0<=a.guard<=1000000 or a.timeout<=0:
        p.error("invalid hops/grace/timeout")
    path=a.log or Path("retune-"+datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")+".log")
    args=f"RUN {a.rate} {a.bytes} {a.count} {a.fa} {a.fb} {a.hops}"
    if a.tones:
        args+=" "+" ".join(map(str,a.tones))
    with path.open("xb") as log, serial.Serial(port=None,baudrate=115200,timeout=.2) as port:
        # No deliberate reset or bootloader request. Operator must reserve the
        # serial device and reset it into BENCH READY before invocation.
        port.dtr=False
        port.rts=False
        port.port=a.port
        port.open()
        def send(line):
            print("> "+line)
            log.write(("# HOST "+line+"\n").encode())
            log.flush()
            port.write((line+"\n").encode())
            port.flush()
        send("TRACE ON" if a.trace else "TRACE OFF")
        send(f"GRACE {a.grace}")
        send(f"GUARD {a.guard}")
        if a.gpio_reuse: send("GPIO_REUSE ON")
        send(args)
        deadline=time.monotonic()+a.timeout
        pending=b""
        began=False
        while time.monotonic()<deadline:
            data=port.read(1024)
            if not data:
                continue
            log.write(data); log.flush()
            pending+=data
            while b"\n" in pending:
                line,pending=pending.split(b"\n",1)
                print(line.decode("utf-8",errors="replace"),flush=True)
                if b"BENCH BEGIN " in line:
                    began=True
                if began and b"BENCH END " in line:
                    return 0 if b"failures=0" in line else 1
            if len(pending)>65536:
                pending=pending[-65536:]
    print(f"Timed out or no complete run. Log: {path}")
    return 1

if __name__=="__main__":
    raise SystemExit(main())
