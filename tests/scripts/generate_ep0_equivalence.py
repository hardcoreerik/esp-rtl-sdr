"""Build the host fixture from the actual baseline transfer and tuning functions."""
import sys
from pathlib import Path
from test_nooelec_runtime_trace import extract

root = Path(__file__).resolve().parents[2]
src = (root/"src/esp_rtl_sdr.cpp").read_text()
names = """apply_freq_correction_hz encode_r820_pll profile_has_hf_direct_route hf_direct_route
ctrl_cb wait_ctrl_idle ctrl_transfer_locked ctrl_submit tuner_i2c_value_for_handle
map_tuner_record_for_profile run_record run_tune run_records frontend_band_name run_acquisition_fifo_reset ep0_config_revision ep0_plan_current rate_uses_measured_bandwidth""".split()
template = (root/"tests/host/ep0_equivalence.cpp.in").read_text()
fields = src.split("    rtl_ep0::Trace<96>", 1)[1].split("#endif", 1)[0]
fields = "    rtl_ep0::Trace<96>" + fields
# Both production frontend overloads sit together before the bandwidth program.
frontend = src[src.index("static esp_err_t run_band_frontend("):src.index("/* Filter, PLL")]
bench = (root/"private/rtl_ep0_benchmark.inc").read_text()
template = template.replace("// PRODUCTION_BENCHMARK",bench)
Path(sys.argv[1]).write_text(template.replace("// PRODUCTION_ENGINE_FIELDS", fields)
                            .replace("// PRODUCTION_FUNCTIONS", "\n".join(extract(src,n)[1] for n in names) + "\n" + frontend))
