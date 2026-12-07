# Retune benchmark (experimental; no automatic RF transmission)

This independent ESP-IDF project consumes the existing acquisition API. It
does not change driver defaults. Default profile is Tab5 pre-v3 silicon and uses the existing smoke-test power helper. Other boards must select their silicon revision, disable RETUNE_BENCH_TAB5 and provide USB host VBUS. Use a
dedicated test board; do not flash an active OrcSDR device. Build:

    idf.py -C examples/p4_retune_benchmark -B build/retune -D IDF_TARGET=esp32p4 build

After confirming power, target, recovery image and an idle serial port, flash
and monitor with the corresponding build directory and explicit port.
The Tab5 defaults use the native USB Serial/JTAG port for command input and logs.
For boards wired to a USB-to-UART bridge, run `idf.py -C examples/p4_retune_benchmark -B build/retune menuconfig`,
select the board's UART under **Component config → ESP System Settings → Channel for console output**,
then rebuild and connect the monitor to the bridge port.
At the serial console send one RUN per boot (reset between runs):

    RUN 240000 32768 3 453000000 453012500 100
    RUN 240000 4096 4 453000000 453012500 100
    RUN 960000 4096 4 453000000 454000000 100

Each run installs, starts, alternates two normalized frequencies, verifies a
new epoch and correct metadata, and attempts uninstall. Existing Tab5 host re-entry is not reliable, so reset before each new configuration. Stops on the first failure.
Repeat with 512, 1024, 2048, 8192, 16384 and 32768 bytes and counts 2, 4, 6, 8.
Start with short runs before 10,000-hop endurance. Frequencies are receive-only.
Use TRACE ON/OFF for exploratory driver phase logs (logging perturbs timing).

Optional conducted RF witness: use a single stable pilot from a separately
controlled, attenuated RF generator. Calibrate the IQ sign and offsets first.
Example: a 453.050 MHz pilot, 453.000 and 453.0125 MHz centers:

    RUN 240000 4096 4 453000000 453012500 100 50000 37500

The optional offsets are signed baseband Hz for centers A and B. The scorer
requires adequate separation, non-DC offsets and a dominant expected tone.
No automatic generator control. Use an independent RF capture/negative
control to establish the witness's false-positive rate. A tone witness
does not prove every sample is valid or a PLL status bit is locked.

Metrics: control_us = request to return; metadata_us = first delivered span
with a new epoch and requested center; rf_us = first matching tone score
completion, -1 if absent/not requested. These are host-observed latencies,
not hardware sample timestamps. Stale spans are counted and discarded.
The benchmark includes consumer/score cost and does not claim exact RF
settling time. Per-hop serial output can perturb subsequent measurements;
record output, compare trace-off runs and inspect errors before interpreting.

No hardware acceptance or performance claims are made by this example.

### Experimental drain grace and phase tracing

Before RUN, send GRACE 0 (800 ms) or GRACE 5 (diagnostic threshold; exceeding it does not cancel transfers). On the reliability branch, normal retunes and sideband controls use a bounded natural drain with no halt/flush/clear. An unresolved 800 ms drain timeout faults and preserves outstanding ownership. Stop/teardown have separate policies. See ../../docs/RETUNE_USB_RELIABILITY.md. Rebuild applications against the updated header. TRACE ON emits EP0 submit-to-callback and callback-to-task-wake timing (host-observed, not USB wire time), plus separate retune drain, tune, frontend, FIFO and resume timings. The combined bandwidth path is reported as combined_bw=1. Trace output perturbs timing, so use it for diagnosis and TRACE OFF for performance comparisons.

### Capturing results

Reserve an idle board and reset into BENCH READY. From the repo root with pyserial installed:

    python tests/scripts/capture_retune.py --port COM39 --fa 453000000 --fb 453012500 --bytes 4096 --count 4 --hops 100 --log retune-baseline.log
    python tests/scripts/summarize_retune.py retune-baseline.log

Reset before the next configuration. Repeat with smaller USB transfer sizes and a different log name only after the natural-drain baseline passes. Changing --grace alone no longer accelerates cancellation. Start with 10 hops and inspect USB errors and cleanup before long tests. Log files default to the working directory and never overwrite existing logs. The script does not flash, reset intentionally, transmit or acquire the cooperative hardware lock for you.

### Scanner metadata and settling guard

Send GUARD 10000 before RUN to exercise an example 10 ms observed-sample exclusion guard. This value is a lab input, not a validated default. GUARD 0 disables it (settling unknown). The benchmark checks generation advancement and ordered phase timestamps, emits BENCH PHASE and reports guard_passed_us separately from the conducted RF witness. The capture utility supports --guard 10000. See ../../docs/SCANNER_ACQUISITION_CONTRACT.md.

Single-receiver higher-rate retune tests: use RUN 2560000 16384 6 453000000 453012500 10 and RUN 3200000 16384 6 453000000 453012500 10 after baseline passes. These are retune tests, not sustained throughput or loss-free certification.

### P1 executor comparison

The benchmark defaults to `EP0 SYNC` even with P1 compiled in. Select settings
before the one run per boot. Use `DIAG ON` for trace-byte comparison, then
`DIAG OFF` for quiet timing. Keep the same image, guard, tuner and geometry.

```text
EP0 SYNC
DIAG ON
GUARD 10000
RUN 240000 4096 4 453000000 453012500 10
COUNTERS
```

After reset, repeat with `EP0 PROGRAM`. To test prepared pairs under PROGRAM:

```text
EP0 PROGRAM
DIAG OFF
PREPARE 453000000 453012500
EXECUTE 240000 4096 4 10
COUNTERS
CLEAR
```

`PREPARE OFF` disables the prepared pair before RUN. `PREPARE` queues the pair;
actual plan creation occurs after the receiver starts. A matching `RUN` uses
the prepared slots (and can include tone offsets for the RF witness); use
`EXECUTE` for the prepared pair without tone offsets. `COUNTERS` shows the
last retained result, and `CLEAR` clears that saved snapshot, not a live stream.
See the [P1 qualification handoff](../../docs/research/P1_EP0_EXECUTION_IMPLEMENTATION.md).

The headless serial controls are accepted before `RUN` (or `EXECUTE`) in this
order: select `EP0 SYNC` or `EP0 PROGRAM`, select `DIAG ON` or `DIAG OFF`, then
optionally queue `PREPARE freqA freqB` (PROGRAM only). `PREPARE OFF` disables
the pair. `EXECUTE rate bytes count hops` runs the prepared pair and is valid
only after `PREPARE`; `COUNTERS` prints the retained `BENCH EP0` telemetry and
`CLEAR` clears that saved snapshot. With no prepared pair, `RUN` performs the
normal alternating run. `DIAG ON` additionally exposes bounded `rtl_ep0_trace_t`
records; use `DIAG OFF` for timing comparisons because logging perturbs timing.
The counter line is:
`attempts kept programs submissions waits plan_hits plans_bytes handle_bytes
seq completed result waiter_us`. With diagnostics enabled, each retained
`BENCH OP` line also reports setup fields, payload, stage timestamps, USB status
and result.

These commands configure the standalone benchmark only. OrcSDR's full-UI lab
selector, `RTL_DV ACQ EP0 SYNC|PROGRAM`, is a separate application control; it
is not a driver API or a replacement for the benchmark command ordering. The
qualification report records its reboot/status behavior separately.

For the qualified conducted fixture, the calibrated offsets were `49835` and
`37310` Hz for centers `453000000` and `453012500` Hz respectively. These are
lab calibration values, not portable defaults; recalibrate for another receiver,
fixture or sample-rate configuration.
