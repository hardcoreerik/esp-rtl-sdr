"""Compile the actual retune, sideband and stop workers against deterministic USB mocks."""
from pathlib import Path
import sys

root = Path(__file__).resolve().parents[2]
source = (root / "src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
retune_start = source.index("static constexpr uint32_t kRetuneControlMask")
retune_end = source.index("static size_t pull_ring_used(", retune_start)
side_start = source.index("static esp_err_t apply_pending_sideband_ep0(esp_rtl_sdr_handle *h)\n{")
side_end = source.index("// Caller holds API lock. No USB", side_start)
stop_start = source.index("static esp_err_t stop_stream_internal(esp_rtl_sdr_handle *h, uint32_t timeout_ms, bool keep_bias)\n{")
stop_end = source.index("\n}\n", stop_start) + 3
bias_start = source.index("static esp_err_t clear_retained_bias(")
bias_end = source.index("\n}",bias_start)+2
workers = source[bias_start:bias_end] + "\n" + source[retune_start:retune_end] + source[side_start:side_end] + source[stop_start:stop_end]
template = (root / "tests/host/sideband_worker_harness.cpp.in").read_text(encoding="utf-8")
Path(sys.argv[1]).write_text(template.replace("// ACTUAL_CONTROL_WORKERS", workers), encoding="utf-8")
