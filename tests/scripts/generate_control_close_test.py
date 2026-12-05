"""Exercise actual EP0 callback, waiter and temporary device close logic."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
src=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def fn(signature):
    a=src.index(signature)
    return src[a:src.index("\n}",a)+2]
names=("static void ctrl_cb(","static bool wait_ctrl_idle(","static bool has_deferred_close(","static void release_probe_claim(","static bool close_device_safely(","static void retry_deferred_closes(","static esp_err_t ctrl_transfer_locked(")
template=(root/"tests/host/control_close_harness.cpp.in").read_text()
Path(sys.argv[1]).write_text(template.replace("// ACTUAL_CONTROL_CLOSE","\n\n".join(fn(s) for s in names)))
