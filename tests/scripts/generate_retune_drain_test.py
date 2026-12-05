"""Compile the actual driver drain functions against deterministic USB mocks."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
src=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
start=src.index("static bool drain_live_urbs(")
end=src.index("/** Resume multi-URB bulk IN",start)
harness=(root/"tests/host/retune_drain_harness.cpp.in").read_text(encoding="utf-8")
Path(sys.argv[1]).write_text(harness.replace("// ACTUAL_DRAIN",src[start:end]),encoding="utf-8")
