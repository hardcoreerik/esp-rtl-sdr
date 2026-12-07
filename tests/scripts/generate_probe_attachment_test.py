"""Compile actual probe, retry admission and bandwidth getter with deterministic mocks."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
s=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def fn(sig):
    a=s.index(sig)
    return s[a:s.index("\n}",a)+2]
h=(root/"tests/host/probe_attachment_harness.cpp.in").read_text()
actual = ("static bool probe_candidate(", "static bool candidate_claimed_by_other(",
          "static bool take_released_probe_rescan(", "static void client_event_cb(",
          "esp_err_t esp_rtl_sdr_get_tuner_bandwidths(")
Path(sys.argv[1]).write_text(h.replace("// ACTUAL_PROBE", "\n".join(fn(sig) for sig in actual)), encoding="utf-8")
