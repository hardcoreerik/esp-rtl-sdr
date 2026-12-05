# EP0 optimization checkpoint (single receiver, experimental)

Base: ba20ba3 (feature/low-latency-acquisition-orcsdr), which includes
9c08f8a, the scanner's live-rate/bias merge, and the metadata allocation
fix. This branch does not modify or flash the scanner's ongoing test.

## Hypothesis and scope

The previous source records approximately 6.85 ms per tuner control record
on an earlier configuration. The scanner reports 83 ms median request to
first IQ after changing drain grace, transfer geometry and acquisition
metadata policy. The present distribution of EP0 latency has not been
independently measured. Do not extrapolate these historical timings into
a promised speedup. The goal is fewer unnecessary transfers, followed by
an actual decomposition of the remaining wall time.

V4L normal/native-band hot tuning replays GPD (0x3004), GPOE (0x3003) and GPO
(0x3001), each one byte, in the captured order. Consecutive native-band
retunes can request identical values. This experiment suppresses exactly
that complete triplet only when the same handle/device has successfully
written the same tuple. A first eligible hop writes all three; a repeated
tuple saves three completed control requests. No new RF values are
introduced. No tuner register, PLL lock/read, repeater or FIFO reset
operation is removed.

This is a *shadow*, not readback or evidence that repeated writes have no
hardware side effect. It is disabled by default. Enable only for controlled
A/B testing; do not adopt as a production default before RF validation.

## Public configuration

Initialize with esp_rtl_sdr_config_default and optionally set:

    config.ep0_experiment_flags = ESP_RTL_SDR_EP0_EXPERIMENT_V4L_GPIO_REUSE;

No new exported function is required. Unknown flag bits are rejected.
The field is appended as uint64_t to preserve zero default for older
size-versioned config prefixes. Rebuild consumers against the new header.

The cache is protected by ctrl_mutex. Only consecutive simple V4L
native-band hot retunes (both centers above 28.8 MHz, no live-rate change
or combined bandwidth transaction) enter the experimental helper.
All other routes use the original replay. Changed GPIO tuples cause all
three writes to be replayed in order. Every non-whitelisted EP0 request,
including explicit GPIO/sideband writes and demod configuration, invalidates
the cache. Only the V4L tuner I2C address, the exact repeater enable/read
pair and the acquisition FIFO reset pair may retain it. A failed submission,
timeout, invalid request, USB error or STALL invalidates the shadow.
A device mismatch, disconnect, non-streaming state or in-flight control
prevents reuse. Cold start is not optimized. GPIO triplet programming in
the opt-in helper holds ctrl_mutex for the three transfers; the normal
path is unchanged. Failed writes do not arm a tuple.

## Trace analysis

With TRACE ON the driver brackets each hot-retune control window with
"ep0 retune begin" and "retune phases us:". "ep0 timing us:" records
submission duration, submit-to-client-callback time and callback-to-waiting
task wake time for completed attempts. These are host observations,
not physical USB wire timestamps. "ep0 v4l gpio:" records whether the
triplet was reused and the number skipped. The offline analyzer groups
by tuner I2C, GPIO, repeater, FIFO, other and reports completed attempts,
retry/failure callbacks, nearest-rank percentiles and total callback/wake
wall time per retune. It ignores boot traffic and flags incomplete windows.
An attempt without a completion callback is not counted in its completed
attempt totals. The analyzer assumes a single receiver and trace lines
belonging to the retune; interleaved unrelated traffic is not attributable.
Do not compare timing from verbose traces directly with quiet production
timing. Trace emission itself can be costly.

## Reproduce

Use native ESP-IDF 5.5.4 and the standalone p4_retune_benchmark example.
Reserve a test device and verify its flash layout/recovery image before
flashing. Reset between RUNs. Keep the scanner's live test untouched.
With the same V4L, gain, conducted RF setup and frequencies:

    GRACE 2
    GUARD 10000
    GPIO_REUSE OFF
    TRACE ON
    RUN 240000 16384 4 453000000 453012500 100

Reset and repeat with GPIO_REUSE ON. Then repeat both with TRACE OFF for
the actual end-to-end latency distribution. Use the optional independent
pilot witness with suitable frequency offsets and attenuation; guard-passed
does not prove physical settling. Keep other variables fixed. The capture
script accepts --gpio-reuse, --trace, --grace 2, --guard 10000,
--log filename.log. Logs default to the invocation directory.

    python tests/scripts/summarize_ep0.py baseline-trace.log
    python tests/scripts/summarize_ep0.py gpio-reuse-trace.log
    python tests/scripts/summarize_retune.py baseline-quiet.log
    python tests/scripts/summarize_retune.py gpio-reuse-quiet.log

Test changed routes, bias toggles, live sample-rate changes, cold/restart,
disconnect and recovery; confirm complete GPIO replay whenever needed.
Check IQ fidelity and conducted call capture before enabling production.
Test other receiver profiles with experiment enabled to verify no change.
This branch is intentionally single-receiver optimization; existing
multi-receiver regressions are kept.

## Next EP0 research

1. Compare callback/wake latency with tuner I2C vs demod GPIO/FIFO records
   to distinguish USB scheduling cost from device-side tuner I2C overhead.
2. If callback latency dominates, compare existing USB-task priority and
   affinity configurations and the ESP-IDF host client/lib event paths.
   Do not patch SDK timing constants without evidence.
3. If the I2C transaction count dominates, investigate safe adjacent
   register burst writes using captured semantics and a trace-equivalence
   harness. Keep PLL strobes, status reads and register pointer order.
4. Investigate repeater enable suppression only after proving its state
   across reset, sample-rate and route changes. Preserve existing pair now.
5. Add PLL-realized frequency reporting and independent RF validation.

No hardware speedup is claimed for this experiment.

## Verification (2026-12-05)

MSVC Debug: 25/25 host tests passed, including the actual extracted EP0 control/helper with mocked submit failure, timeout/late completion, STALL, tuple changes and disconnect, plus synthetic trace analyzer regression. ESP-IDF 5.5.4 ESP32-P4 benchmark app built successfully (395088 bytes, 62% free in the example app partition). API docs: 121 symbols covered. No physical device accessed. Logs: build/ep0-host-tests.log and build/retune-554/log/.
