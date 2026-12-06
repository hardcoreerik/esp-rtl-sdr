"""Compile the actual retune worker with deterministic EP0/drain injections."""
from pathlib import Path
import sys
root = Path(__file__).resolve().parents[2]
source = (root / "src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
start = source.index("static constexpr uint32_t kRetuneControlMask")
end = source.index("static size_t pull_ring_used(", start)
worker = source[start:end]
for signature in ("esp_err_t esp_rtl_sdr_retune_hz(", "esp_err_t esp_rtl_sdr_set_freq_correction(",
                  "esp_err_t esp_rtl_sdr_get_freq_correction(", "esp_err_t esp_rtl_sdr_set_hf_direct_min_hz(",
                  "esp_err_t esp_rtl_sdr_get_hf_direct_min_hz("):
    a = source.index(signature)
    worker += "\n" + source[a:source.index("\n}\n", a)+3]
harness = (root / "tests/host/retune_worker_harness.cpp.in").read_text(encoding="utf-8")
Path(sys.argv[1]).write_text(harness.replace("// ACTUAL_RETUNE_WORKER", worker), encoding="utf-8")
