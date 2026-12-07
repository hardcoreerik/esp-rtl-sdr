"""Compile actual metrics query against a controlled producer/read interleaving."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
s=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def fn(source,sig):
    a=source.index(sig)
    return source[a:source.index("\n}",a)+2]
multi=(root/"src/esp_rtl_sdr_multi.cpp").read_text(encoding="utf-8")
actual=fn(multi,"void esp_rtl_sdr_stream_stats_default(")+"\n"+"\n".join(fn(s,n) for n in (
    "esp_err_t esp_rtl_sdr_get_metrics(", "esp_err_t esp_rtl_sdr_get_stream_stats(",
    "static void fill_health_info(const esp_rtl_sdr_handle *h, esp_rtl_sdr_health_info_t *out)\n{",
    "static void set_error_unlocked(", "esp_err_t esp_rtl_sdr_get_last_error("))
h=(root/"tests/host/metrics_snapshot_harness.cpp.in").read_text()
Path(sys.argv[1]).write_text(h.replace("// ACTUAL_METRICS",actual),encoding="utf-8")
