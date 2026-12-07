"""Exercise the actual watchdog poll, with a deterministic clock and mocked USB state."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
src=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
a=src.index("static void watchdog_poll(")
fn=src[a:src.index("\n}",a)+2]
template=(root/"tests/host/progress_harness.cpp.in").read_text()
Path(sys.argv[1]).write_text(template.replace("// ACTUAL_WATCHDOG",fn))
