# Low-latency acquisition — experimental benchmark checkpoint

Baseline: master bf99e99; branch feature/low-latency-acquisition.

> Historical checkpoint. The 2026-12-05 Tab5 HCD assertion reports supersede the accelerated-cancellation experiment; see [retune USB reliability](RETUNE_USB_RELIABILITY.md). This branch no longer cancels healthy bulk transfers during normal retunes.

## Evidence (2026-12-04 Pacific)

- Windows MSVC 19.44 Debug CMake/CTest: 23/23 passed, including existing lifecycle,
  recovery, FIFO, acquisition, policy and profile regressions, synthetic tone
  witness, actual drain routines with deterministic mock USB, and log summary.
- ESP-IDF 5.5.4, RISC-V toolchain esp-14.2.0_20260121, esp32p4: benchmark compiled
  and linked. App image 391040 bytes (0x5f780), fits the default 1 MiB app
  partition. Build success is not a claim about an actual Tab5's flash layout.
- COM39 assigned by operator but cooperative resource state expired_unreleased;
  acquisition refused. No device access, flash, measured RF performance or
  accelerated-drain hardware acceptance. No claim that latency has improved.

## Changes

- Corrected phase timestamps (previous frontend phase was sampled after tuning
  and frontend together); separated FIFO reset and distinguished combined
  bandwidth path.
- EP0 trace includes submit call time, elapsed submit-to-client callback and
  callback-to-waiter wake. These are software observations, not USB wire time.
- Opt-in retune_drain_grace_ms 1..800; zero retains the legacy 800 ms.
  Shortened grace only advances the existing halt/flush/clear fallback.
  Does not skip live-URB ownership gate; sideband and teardown unchanged.
  No production recommendation before device testing.
- Serial benchmark supports transfer sizes 512..32768, counts 2..8, validated
  sample rates, two alternating normalized RF centers, optional pilot witness,
  per-hop metadata and latency, log capture and percentile summary.
- No changed default RF programming or PLL-lock assertion.

## Next experiments

Use a reserved board, verify actual flash layout and recovery image before
flashing. Follow examples/p4_retune_benchmark/README.md. Begin with 10 hops
trace-off at 240 kS/s, 3 x 32 KiB (legacy), then 4 x 4 KiB, 4 x 2 KiB and
4 x 512 bytes. Compare 960 kS/s and 2.4 MS/s at sustainable configurations.
Run 100 hops before extended soak. With the same configuration, compare
grace 0 vs 5 after a successful baseline. Use trace-on short runs to localize
EP0 and drain time. Record USB errors, loss, settling witness, gain response
and memory usage; restore the baseline if any accelerated-drain failure.
For conducted RF tests use a separately controlled attenuated pilot and verify
the expected IQ sign and false-positive rate. A new metadata epoch is not
proof of RF settling.

Remaining: actual physical measurements, PLL lock status interpretation,
front-end state-aware tuning and differential operation equivalence,
named profiles, prepared acquisition sequences, multi-dongle stress, and
continuous transport experimental path. Do not change default behavior or
claim fast tuning until the corresponding hardware evidence exists.
