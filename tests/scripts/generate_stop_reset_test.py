from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
s=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def fn(signature):
    i=s.index(signature)
    return s[i:s.index("\n}",i)+2]
a=s.index("class StartInFlight {")
scope=s[a:s.index("\n};",a)+3]
actual=scope+"\n"+fn("static esp_err_t clear_retained_bias(")+"\n"+fn("static esp_err_t stop_stream_internal(esp_rtl_sdr_handle *h, uint32_t timeout_ms, bool keep_bias)\n")+ "\n"+fn("esp_err_t esp_rtl_sdr_stop(")+"\n"+fn("esp_err_t esp_rtl_sdr_reset(")
actual+="\n"+"\n".join(fn(x) for x in ("static esp_err_t close_for_device_replacement(",
                                          "esp_err_t esp_rtl_sdr_select_device(",
                                          "esp_err_t esp_rtl_sdr_select_device_serial("))
h=(root/"tests/host/stop_reset_harness.cpp.in").read_text()
Path(sys.argv[1]).write_text(h.replace("// ACTUAL_STOP_RESET",actual),encoding="utf-8")
