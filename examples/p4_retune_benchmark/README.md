# Retune benchmark (experimental; no automatic RF transmission)

This independent ESP-IDF project consumes the existing acquisition API. It
does not change driver defaults. Default profile is Tab5 pre-v3 silicon and uses the existing smoke-test power helper. Other boards must select their silicon revision, disable RETUNE_BENCH_TAB5 and provide USB host VBUS. Use a
dedicated test board; do not flash an active OrcSDR device. Build:

    idf.py -C examples/p4_retune_benchmark -B build/retune -D IDF_TARGET=esp32p4 build

After confirming power, target, recovery image and an idle serial port, flash
and monitor with the corresponding build directory and explicit port.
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

Before RUN, send GRACE 0 (legacy 800 ms) or GRACE 5 (short natural drain before existing halt/flush/clear). The driver still requires all callbacks to retire; a timeout never licenses freeing or resubmitting live URBs. Shortened grace has not been hardware accepted. Sideband controls and stop keep their original policy. Rebuild applications against the updated header. TRACE ON emits EP0 submit-to-callback and callback-to-task-wake timing (host-observed, not USB wire time), plus separate retune drain, tune, frontend, FIFO and resume timings. The combined bandwidth path is reported as combined_bw=1. Trace output perturbs timing, so use it for diagnosis and TRACE OFF for performance comparisons.

### Capturing results

Reserve an idle board and reset into BENCH READY. From the repo root with pyserial installed:

    python tests/scripts/capture_retune.py --port COM39 --fa 453000000 --fb 453012500 --bytes 4096 --count 4 --hops 100 --log retune-baseline.log
    python tests/scripts/summarize_retune.py retune-baseline.log

Reset before the next configuration. Repeat with --grace 5 and a different log name only after the natural-drain baseline passes. Start with 10 hops and inspect USB errors and cleanup before long tests. Log files default to the working directory and never overwrite existing logs. The script does not flash, reset intentionally, transmit or acquire the cooperative hardware lock for you.

### Scanner metadata and settling guard

Send GUARD 10000 before RUN to exercise an example 10 ms observed-sample exclusion guard. This value is a lab input, not a validated default. GUARD 0 disables it (settling unknown). The benchmark checks generation advancement and ordered phase timestamps, emits BENCH PHASE and reports guard_passed_us separately from the conducted RF witness. The capture utility supports --guard 10000. See ../../docs/SCANNER_ACQUISITION_CONTRACT.md.

Single-receiver higher-rate retune tests: use RUN 2560000 16384 6 453000000 453012500 10 and RUN 3200000 16384 6 453000000 453012500 10 after baseline passes. These are retune tests, not sustained throughput or loss-free certification.

### Experimental V4L GPIO replay suppression

Before RUN, select GPIO_REUSE ON or GPIO_REUSE OFF (default). The capture script accepts --gpio-reuse. TRACE ON includes EP0 retune boundaries and skipped GPIO count; summarize with tests/scripts/summarize_ep0.py. Use paired trace-off measurements for latency. See ../../docs/EP0_OPTIMIZATION.md. This is experimental, not RF verified.
