# P1 EP0 execution implementation and hardware handoff

Branch: `research/p1-ep0-execution-engine`; base: `abe6a83e2826cd74b34bf9a94ff71b9b62a234d9`. Record `git rev-parse HEAD` and the built image SHA-256 in any new measurement. This document and the branch tip are not substitutes for the exact revision in a hardware result.

## Ownership and state machine

```text
request -> P0 revision mailbox -> natural bulk drain + retune ownership
                                    |
                        unchanged serial control or eligible group
                                    |
                  ctrl_mutex held by requester: publish group + wait
                                    |
 USB client event loop: poll -> submit one -> callback records completion
                         ^                           |
                         +---- after event return ---+
                                    |
                      success or terminal/stale -> notify requester
                                    |
                    P0 apply/recovery -> generation and metadata
```

Only the requester takes the blocking EP0 admission mutex. The USB event loop advances the cursor without taking that mutex or waiting for itself; callbacks do not submit or log. Pending, logical result and physical retirement are separate. Cancellation/staleness/deadline stops further submission. A late callback can release transport ownership but cannot turn a failed sequence into a success. The pre-existing deferred close and transfer quarantine still apply. The executor does not change the bulk geometry, force a drain, or move generation publication to the callback.

The memory-resident group holds at most 24 ordered capture-derived records. Only existing bounded retry policy and read checks apply; dynamic reads, delays and operations without proven grouping stay in their established paths. The trace is bounded and optional; sequence/operation plus prepare, submit, submit return, callback and retirement/dispatch timestamps let a reviewer distinguish software gaps from driver-observed transfer latency. Timestamps are not bus or RF timestamps. Diagnostic serial output is for equivalence only, not quiet timing. Runtime counters expose submitted operations, waits, plans, plan hits and handle/plan storage. No new permanent task, per-operation heap allocation or separate EP0 DMA transfer pool. See [research](P1_EP0_EXECUTION_RESEARCH.md) for USB/IDF ownership contracts, bounds and rejected alternatives.

## Software evidence and reproduction

Windows Debug: 3/3 focused EP0 tests and 38/38 full host tests. Fresh WSL ASan/UBSan: 38/38 with UBSan halt-on-error. API audit: 126 symbols. Nooelec trace regression: 37,930 checks, zero failed. Tests include cursor bounds, failure/deadline/retirement handling, captured production control trace comparison and calculated versus prepared PLL writes. P0 retune/drain, callback, mailbox, reset, close, acquisition and recovery tests remain in the same suite. These fixtures do not reproduce real USB timing or every concurrent hardware event.

```sh
cmake -S tests/host -B <new-host-build> -DCMAKE_BUILD_TYPE=Debug
cmake --build <new-host-build> --config Debug --parallel 4
ctest --test-dir <new-host-build> -C Debug -R 'ep0_' --output-on-failure
ctest --test-dir <new-host-build> -C Debug --output-on-failure
python tests/scripts/check_api_docs.py
```

Keep logs in the invocation directory and give each run a new name. Native ESP-IDF 5.5.4 ESP32-P4 benchmark linked with P1 enabled (0x66800 = 419,840 bytes) and compiled out (0x637b0 = 407,472 bytes): 12,368 bytes image delta, not a RAM or performance measurement. Reproduce with an activated IDF 5.5.4 shell and separate fresh build directories and SDK configs:

```sh
idf.py -C examples/p4_retune_benchmark -B <new-p1-build> -DIDF_TARGET=esp32p4 -DSDKCONFIG=<new-p1-config> build
```

For the compiled-out control, use a separate config with `# CONFIG_ESP_RTL_SDR_P1 is not set` and a different build directory. For runtime A/B use the same P1 image in both modes. Compare `BENCH EP0` counters, free/min internal memory and image sizes separately. Target task stack high-water marks and CPU utilization still require device evidence.

## Physical qualification record

Integrated revision `8f7f376262a43ce0c4c76209c1eb8fca2c313cf4` was qualified on
the stated Tab5/V4L conducted fixture. The full evidence, exact build hashes
and controls are in the [P1 Tab5 qualification report](P1_TAB5_QUALIFICATION_2026-12-06.md).
The bounded result was a small headless improvement (`PROGRAM` versus `SYNC`:
`-0.948 ms` median `metadata_us`, `-0.873 ms` same-block `guarded_rf_us`), with
prepared plans neutral within boot jitter. Full OrcSDR identified catches were
equal at `11/40`; both modes had zero USB errors or ring drops. The report also
records that the secondary PROGRAM mix/real-capture/silent-false-lock sweep was
not run. These results are not a general RF or scanner-catch claim.

The following plan is retained as the qualification procedure and scope record;
it is not a statement that these steps remain unperformed.

Only after hardware-owner approval, use the same Tab5, receiver, gain, sample rate, buffer geometry, guard, IF/RF witness, image and environment for paired runs. Start with Blog V4L, 240 kS/s and four 4096-byte buffers. Reset only the dedicated board between runs. Record image hash, SDK, board/dongle, firmware/config identity and raw timestamped transcript. The [serial guide](../../examples/p4_retune_benchmark/README.md#p1-executor-comparison) includes all experimental commands.

1. With DIAG ON, compare short SYNC and PROGRAM traces: ordered request, index/value, direction, length, write payload, outcome and relevant readback, including a warm hop and an RF-route boundary. Ignore executor timestamps for byte equality; never ignore differing transport results. Check same metadata behavior and verify no early claim of valid samples.
2. Verify short quiet SYNC/PROGRAM pairs with DIAG OFF before adding prepared plans. Pair run order in both directions. Record median/P95/P99/max first IQ and independent RF witness, drain and dispatch times, transaction counts, errors, acquisition gaps, ring drops, worker utilization and internal watermarks.
3. With PROGRAM enabled, repeat a prepared A/B pair and require plan hits. Exercise teardown, a changed configuration and recovery before treating a slot as reusable. Neither host trace equivalence nor first structural IQ establishes PLL/RF settling.
4. Stop on mismatched writes/readback, misattributed IQ, unexplained recovery, failed close/uninstall, USB errors, unexpected memory pressure or failed RF witness. Preserve logs; do not start endurance or merge until the owner reviews them.

No serial port was opened and no device was flashed in this software closeout. Deferred experiments: GPIO/repeater write suppression, multi-register packing and calibration shortcuts lack evidence across lifecycle/recovery boundaries; larger plan pools and continuous acquisition are outside this milestone.
