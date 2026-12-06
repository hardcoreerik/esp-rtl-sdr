"""Compile the actual retune worker with deterministic EP0/drain injections."""
from pathlib import Path
import sys
root = Path(__file__).resolve().parents[2]
source = (root / "src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
start = source.index("static constexpr uint32_t kRetuneControlMask")
end = source.index("static size_t pull_ring_used(", start)
worker = source[start:end]
harness = (root / "tests/host/retune_worker_harness.cpp.in").read_text(encoding="utf-8")
Path(sys.argv[1]).write_text(harness.replace("// ACTUAL_RETUNE_WORKER", worker), encoding="utf-8")
