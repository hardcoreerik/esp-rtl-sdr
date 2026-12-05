"""Compile actual probe_candidate and event callback with deterministic USB mocks."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
s=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def fn(sig):
    a=s.index(sig)
    return s[a:s.index("\n}",a)+2]
h=(root/"tests/host/probe_attachment_harness.cpp.in").read_text()
Path(sys.argv[1]).write_text(h.replace("// ACTUAL_PROBE",fn("static bool probe_candidate(")+"\n"+fn("static void client_event_cb(")),encoding="utf-8")
