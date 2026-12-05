"""Build the actual EP0 transfer and GPIO helper with deterministic USB/RTOS mocks."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
src=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def extract(start,end):
    i=src.index(start)
    return src[i:src.index(end,i)]
actual=extract("static void ctrl_cb(","static void clear_profile_runtime_state(")
actual+=extract("static esp_err_t ctrl_transfer_locked(","static esp_err_t ctrl_submit_device(")
actual+=extract("static esp_err_t run_v4l_gpio_experiment(","static esp_err_t run_band_frontend(esp_rtl_sdr_handle *h, uint32_t rf_hz, bool hot_gpio_reuse")
harness=(root/"tests/host/ep0_gpio_harness.cpp.in").read_text(encoding="utf-8")
Path(sys.argv[1]).write_text(harness.replace("// ACTUAL_EP0",actual),encoding="utf-8")
