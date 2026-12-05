"""Compile the actual driver drain functions against deterministic USB mocks."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
src=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
start=src.index("static bool wait_bulk_idle(")
end=src.index("/** Resume only after",start)
watchdog=src.index("/* Poll from both workers:",start)
after=src.index("/** Normal retunes/sideband controls",watchdog)
harness=(root/"tests/host/retune_drain_harness.cpp.in").read_text(encoding="utf-8")
Path(sys.argv[1]).write_text(harness.replace("// ACTUAL_DRAIN",src[start:watchdog]+src[after:end]),encoding="utf-8")
