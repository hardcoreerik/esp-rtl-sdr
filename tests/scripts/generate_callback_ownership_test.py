"""Compile actual callback dispatch and reentrancy guard with host task identities."""
from pathlib import Path
import sys
root=Path(__file__).resolve().parents[2]
src=(root/"src/esp_rtl_sdr.cpp").read_text(encoding="utf-8")
def fn(sig):
    a=src.index(sig)
    return src[a:src.index("\n}",a)+2]
h=(root/"tests/host/callback_ownership_harness.cpp.in").read_text()
Path(sys.argv[1]).write_text(h.replace("// ACTUAL_CALLBACK",fn("static esp_err_t check_not_reentrant(")+"\n"+fn("static void emit_after_unlock(")),encoding="utf-8")
