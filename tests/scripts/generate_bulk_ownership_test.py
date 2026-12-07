from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
s=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def extract(a,b):
    i=s.index(a);return s[i:s.index(b,i)]
actual=extract("static bool wait_ctrl_idle(","/* Temporary probe/hub handles only.")
actual+=extract("static void retire_bulk_urb(","static void bulk_cb(")
actual+=extract("static esp_err_t bulk_resume(","// Caller owns the EP0 window and has retired all submitted bulk transfers.")
h=(root/"tests/host/bulk_ownership_harness.cpp.in").read_text()
Path(sys.argv[1]).write_text(h.replace("// ACTUAL_OWNERSHIP",actual),encoding="utf-8")
