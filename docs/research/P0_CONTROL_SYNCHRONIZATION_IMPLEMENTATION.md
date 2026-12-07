# P0 control synchronization — implementation milestone 1

Base 8a7e8643f6a876afd581828ea8e8af48065bc1d5. This commit adds a reusable private mailbox primitive and host regression target only. Existing src/esp_rtl_sdr.cpp is intentionally unchanged; no race is claimed fixed in the production driver yet.

## Primitive
private/rtl_control_mailbox.hpp: bounded seven slots, one active batch, explicit cancellation mask, shared monotonic identity source. open -> publish -> begin -> finish; close invalidates admission and outstanding tickets. An old finish cannot clear a newer revision, even with the same value. Partial consumed masks permit retry or terminal completion. Counter exhaustion invalidates admission permanently for the instance instead of wrapping; 8-bit counter tested, default 64-bit. Internal lock serializes all metadata, with no lock across actual hardware work. The caller must not treat close as hardware quiescence. No heap allocation in the primitive. Host sizeof with std::mutex: 296 bytes; target size/latency/stack are not measured. No public API changes.

## Host evidence
Tested exact blobs d787fb4f1b58db5d91928d3c5a8dce4bfa715e22 and f54f65c0380a77c86775a38a1ad5daaa968f9797 with GCC C++17 -O2 -Wall -Wextra -Werror -pthread and separately -O1 -g -fsanitize=address,undefined. Both runs passed: 100000 seeded operations (0x504f2026), zero model invariant violations, 40000 threaded publications preserving both final values, deterministic same-value/supersession/retry/stale ticket/epoch/compound-mask/exhaustion cases. No physical retunes. Full host suite and native ESP-IDF build not executed: sandbox DNS blocks clone and IDF is absent; GitHub connector used for publishing exact tested blobs.

## Reproduce from repository root (Linux)
```sh
set -o pipefail
log="control-mailbox-$(date -u +%Y%m%dT%H%M%S%NZ).log"
bin=$(mktemp -d)
{ g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -Iprivate tests/host/test_control_mailbox.cpp -o "$bin/test" && "$bin/test"; } 2>&1 | tee "$log"
```
For sanitizer run, use separate timestamped log and replace -O2 with -O1 -g -fsanitize=address,undefined. Full host: cmake -S tests/host -B build-p0 -DCMAKE_BUILD_TYPE=Debug; cmake --build build-p0; ctest --test-dir build-p0 --output-on-failure. Capture each invocation in a unique log in invocation directory. Native compile: from examples/p4_serial_smoke in existing ESP-IDF 5.5.4 environment run idf.py set-target esp32p4 and idf.py build (separate build dir). Do not flash.

## Integration gate
Map every producer, lifecycle clear and consumer to mailbox admission and revision-specific acknowledgment; use a short SMP portMUX lock adapter. Preserve natural drain: snapshot retune/rate after drain to retain coalescing; on drain failure leave pending intact. Bind sideband retry to its exact revisions; do not resurrect canceled requests. Route/gain/bandwidth compatibility and accepted vs applied fields must be resolved before integration. Acquire existing EP0 owner before begin; release mailbox lock before hardware or user callbacks; never take API lock from inside mailbox lock. Close admission before stop/fault/disconnect/uninstall cleanup, reopen only after proven start/quiescence. Expand existing source-extracted regressions before production changes. Full host and ESP-IDF gates required prior to hardware qualification. Gemini owns all physical validation; no hardware access by this session.

## Milestone 2 — frequency and rate integration

Production candidate: src/esp_rtl_sdr.cpp replaces pending_retune_hz and pending_rate_sps with Mailbox<IdfLock>. The task-context ESP-IDF portMUX adapter never encloses USB, logging or callbacks. API mutex may enclose publication; EP0 owner may enclose snapshot/finish; mailbox lock never takes either external lock. Start opens admission after initialization, stop closes under EP0 ownership, reset and retired-attachment cleanup close it. Frequency/rate admission rejects device_gone, stop_inflight, destroying and uninstall_active. Initiating caller carries admission epoch; worker rechecks after taking EP0. Snapshot after natural drain preserves latest-value coalescing. Drain timeout consumes nothing; terminal failure consumes only captured batch (including frequency bundled with failed rate transaction, preserving existing terminal-batch semantics). Equal-valued newer requests survive. Callback payload uses captured values rather than rereading mutable applied fields after EP0 release. No USB geometry or tuner records changed; no new public API. Fault/detach during actual EP0, callback outcome ordering, applied-state synchronization and sideband cancellation remain open. Do not flash this intermediate candidate.

### Evidence (sandbox GCC C++17)
- Header, target adapter (host portMUX mock), test inputs and extracted worker checked by exact Git blob hashes. Worker hash aa51cc53ea635698c7bf23ce043b0ad415501b44; full driver candidate blob 67b17a5f95e640350f4c866b6e952c83c69ec39c.
- Retune mailbox: post-drain coalescing, equal-valued successor, overlapping rate/frequency, timeout retry, stale epoch, 20,000 concurrent publications. Optimized warnings-as-errors and ASan/UBSan PASS.
- Actual extracted apply_pending_retune worker with mocked hardware: 8 drains, 5 tune calls, 3 rate calls, 6 resumes, 6 epochs, 2 injected failed epochs, 6 events. Optimized warnings-as-errors and ASan/UBSan PASS. Covers equal-value successor during tune, newer frequency surviving tune failure, drain timeout, newer rate surviving rate failure, old epoch rejection, EP0 contention and observed detach during drain. Simulated calls, not physical retunes. Measured bandwidth and direct-Q paths not exercised.
- Existing start/disconnect and stop/reset harnesses updated; full suite and native target build not run because checkout DNS/IDF unavailable. No claim of all lifecycle paths validated. Git whitespace and API checker on full checkout not run. Remaining call sites reviewed at source level only.

### Reproduce from repository root
```sh
set -o pipefail
log="retune-control-$(date -u +%Y%m%dT%H%M%S%NZ).log"
bin=$(mktemp -d)
{ python3 tests/scripts/generate_retune_worker_test.py "$bin/worker.cpp" &&
  g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -Iprivate "$bin/worker.cpp" -o "$bin/worker" && "$bin/worker" &&
  g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -Iprivate -Itests/host/control_stubs tests/host/test_retune_mailbox.cpp -o "$bin/mailbox" && "$bin/mailbox"; } 2>&1 | tee "$log"
```
Repeat with separate unique log and -O1 -g -fsanitize=address,undefined for sanitizer evidence. Full CMake/CTest and ESP-IDF gates from milestone 1 still apply. Validate sideband revision ownership before qualification. Preserve 8a7e864 attachment/probe fix. No hardware testing or merge.

## Milestone 3 — sideband and cross-control ownership

Production candidate blob 23b0335d939c7d9d410f88dddfcb3bb169918dea. All seven live controls use the fixed mailbox. No volatile pending flags remain. Sideband publication occurs under the API lock with streaming/lifecycle admission checks; the old claimed-but-not-streaming direct EP0 fallback is removed (public contract requires start). EP0 owner snapshots sideband with an atomic retune/rate priority check. Drain timeout retires no revisions and never resurrects canceled flags. Execution uses the immutable batch; terminal completion consumes only matching revisions. Gain/manual and AUTO supersede each other via publication cancellation masks. Last accepted gain/mode and RTL AGC can be read as software shadows within the stream; they do not overwrite worker-owned gain/AGC state on enqueue. Bias/width getters prefer pending requests, then the retained shadow; failed bias cleanup clears the old retained preference. Stop cancels pending ON rather than applying it to a later stream; queued OFF prevents retaining an already-applied ON. Detach observed during sideband drain or a failed bias operation prevents further sideband hardware steps.

Retune captures all pending slots after drain, but consumes only frequency/rate and captured bandwidth or incompatible direct-Q gain revisions. Other sideband revisions remain pending. A captured width older than the rate request resets; a compatible later width may be applied in the same window. Widths validated against pending RF/rate are revalidated at execution; incompatible widths fall back to automatic on retune with a log, or fail on sideband apply. Failed RF transaction retires captured width to avoid replay on old RF; newer width survives. No tuner register sequence, USB geometry, API signatures or scanning defaults changed. Asynchronous failure still uses last_error and acquisition certainty rather than per-request public outcomes. Getter fallback to retained fields, concurrent applied-state reads, fault/disconnect epoch invalidation, stale completion/event ordering, and mid-EP0 detach in the retune path require further work. A queued control can be superseded before execution; once captured the older request may run before its successor. Retune priority can defer sideband indefinitely under continuous retunes; quantify this in subsequent validation. Do not flash this intermediate candidate.

### Focused sandbox evidence
Exact production blocks hashed against GitHub: retune e53bc3c36abace6829e0cacadbd477bad1b12cd0; sideband 36cc0a71d009d5febd363bf039b1ee0f2968df03; stop 2373f12f9a66b8086eef083e0cde41d7b34f2eef. Header a9b7f2206c712cf3b0b96c02198769d57172842b; harness 3ed5da77c2907d68abbf34269abe483ec8830968. C++17 GCC -O2 -Wall -Wextra -Werror -pthread and separate ASan/UBSan (-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie) PASS. Final mocked run: drains=17 tunes=1 rates=2 resumes=14 gains=3 autos=1 biases=3 agcs=3 widths=7 failed_epochs=3. Tests include AUTO/manual supersession during drain/timeout, failed bias and width with newer requests, independent AGC, retune priority, width after/before rate, direct-Q cross-control cancellation, detach during drain and failed bias, and three actual stop bias-retention cases. Hardware operations are mocks; public API setters and whole target translation unit were reviewed but not executed or compiled in this harness. No full host/API hygiene/native build or physical retunes in this milestone. Prior milestones' measurements are not new evidence.

### Reproduce from repository root
```sh
set -o pipefail
log="sideband-controls-$(date -u +%Y%m%dT%H%M%S%NZ).log"
bin=$(mktemp -d)
{ python3 tests/scripts/generate_sideband_worker_test.py "$bin/actual.cpp" &&
  g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -Iprivate "$bin/actual.cpp" -o "$bin/actual" &&
  "$bin/actual"; } 2>&1 | tee "$log"
```
Repeat in a separate log with sanitizer flags above. CMake registers sideband_worker. Full CTest, API validation, whitespace checks, ESP-IDF builds and Gemini hardware qualification remain outstanding. No PR, merge, or Local MCP access.

## Milestone 4 — lifecycle, metrics and callback reconciliation candidate

Reconciled source changes from 765afc5 and 5e558ba without merging or modifying either upstream branch. Copied upstream callback registry, metrics guard and regression sources; adapted overlapping source and fixtures. Added guarded open, coherent mailbox view, current-batch ownership, fault/detach/uninstall invalidation, guarded start transition, epoch checks across hardware phases and suppression of invalidated retune success events. Center frequency publication uses one API admission. Rate request carries original and quantized values. Metrics RF/rate pair is guarded; applied compound reads use a nonblocking EP0 query fence. Legacy callback IQ and capture metadata carry uncertainty flag and zero RF labels when uncertain. Existing APIs remain; BUSY on applied query contention and uncertainty flag are intentional behavior changes.

### New evidence (sandbox, GCC C++17)

- Exact mailbox blob 1e119dd0c176dbdd73533d447f75bc3ebed80b8c, stress test blob 0cb2c7f782c5ae218a5a6fb747f227c6388f39ee. Seed 0x504f2027: 1,000,000 operations, 499,572 publications, 65,516 batches, 47,064 lifecycle transitions; zero invariant violations. Five independent threaded producers, 100,000 publications, all five final values preserved. Optimized and ASan/UBSan passed.
- Exact extracted retune worker blob 113b6c81070f249d725686bf5ade3e6c71620df8 and fixture eee784493a3cb19770c9c0bcd2a2eb9ff2915f73. Optimized and ASan/UBSan passed: 9 drains, 6 tunes, 3 rates, 6 resumes, 7 epochs, 3 failed epochs, 6 events. Mock detach during tune invalidates epoch; no resume or success event. Original request 961000 retained with programmed 960000. These are mocks, not physical USB/HCD evidence.
- Updated other fixtures and CMake registration; not executed as an integrated suite in this milestone. No native build, API hygiene or whole-repository whitespace result. DNS and archive access blocked in sandbox; ESP-IDF unavailable.

### Reproduce (repository root)

```sh
set -o pipefail
log="p0-validation-$(date -u +%Y%m%dT%H%M%S%NZ).log"
{ cmake -S tests/host -B build-p0-host && cmake --build build-p0-host -j2 && ctest --test-dir build-p0-host --output-on-failure; } 2>&1 | tee "$log"
``

For focused stress, compile tests/host/test_control_lifecycle_stress.cpp with g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -Iprivate; repeat using -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer. Generate the retune harness with tests/scripts/generate_retune_worker_test.py and compile using the same flags. Capture distinct log files. Run API/docs checks, git diff --check and native ESP-IDF 5.5.4/6.1 compile-only builds in separate directories before hardware handoff.

### Remaining closure gates

Continuous-retune sideband fairness; frequency correction and HF routing threshold changes during a transaction; callback total ordering and shutdown owner contract; audit remaining legacy applied fields, raw read limitations, whole translation-unit compilation, all host regressions and full native builds. Hardware qualification including mixed controls and detach/recovery is assigned to Gemini. No claim of P0 completion or physical qualification. No local MCP access, hardware, PR, merge or upstream modification.

## Milestone 5 - integrated candidate, local MCP authorized

Base d68e127dcb828ad46fd2723daba8e4505d7c7d2c. The independent clone at
F:/tmp/esp-rtl-sdr-p0-chatgpt-20261205 was used only after maintainer authorization.
No device access, flashing, SDK modification, upstream merge or other agent worktree changes.

### Changes
- Service captured compatible sideband controls within the successful RF retune's existing drained EP0 window, before FIFO reset/resume. Frequency and rate retain priority; incompatible captured gain controls are canceled by revision. Newer publications remain pending. This prevents starvation under continuing successful retunes, not during perpetual RF failures.
- Preserve retune owner until RATE_CHANGED/RETUNED callbacks finish, but release EP0 before invoking callbacks. Later retune/sideband work cannot overtake that pair. Stop returns BUSY while a retune callback owns completion; reset/uninstall/detach retirement also honor the fence. This is not a total order across unrelated callback types.
- PPM uses an eighth independent mailbox slot; it does not overwrite pending frequency. HF route threshold is a requested preference captured at start/retune, not changed midway through programming. Getter reports requested threshold; route preview may still reflect the active route. Preferred frequency/rate and captured PPM/threshold use atomics; apply_need requires idle admission.
- A failed rate write leaves rate certainty false. A later RF-only success cannot certify that rate; a successful rate reprogram is required. Live-rate no-op requires certainty and matching original/exact rate.
- No USB transfer geometry or tuner register tables changed. Fix host mock logging and trace fixture for new ownership types; extract actual query guard in trace test.

### Evidence (2026-12-05 local PST / 2026-12-06 UTC)
- Red then green actual source-extracted worker tests: p0-fairness-red-test.log / p0-fairness-green-test.log; p0-event-order-red-test.log / p0-event-order-green-test2.log; p0-ppm-red-test.log / p0-final-ctest.log.
- MSVC full CTest: 35/35, 0 failed (p0-final-ctest.log). WSL GCC 13.3, -Wall -Wextra -Werror: 35/35, 0 failed (p0-linux-validation-retry3.log). Later trace-only fixture changes do not change CTest sources.
- p0-final-stress.log: seed 0x504f2027, 1,000,000 operations, 499842 publications, 67240 batches, 47061 lifecycle transitions, zero invariant violations; 100000 concurrent publications, five final values preserved. Host mailbox size 368 bytes (not target size).
- p0-final-retune-worker.log: drains 16, tunes 12, rates 6, resumes 13, epochs 14, injected failed epochs 5, events 9; PASS. These are mocks, not USB/RF measurements.
- p0-hygiene-final.log: API_DOCS_OK ver=0.9.6 symbols=126, TRUTH_HYGIENE_OK, 7 API checker unit tests, Nooelec runtime trace 37930 checks / 0 failed. Truth script needed an LF-only temporary copy on Windows checkout.
- Native ESP-IDF v5.5.4-dirty installed SDK, actual benchmark production translation unit: compile/link PASS, binary 0x63670 (407152 bytes), 61% app partition free (p0-idf-5.5.4-final-candidate.log). SDK was not modified. Later edits affect tests/docs only. ESP-IDF 6.1 environment Python exits 103 under MCP account; not built. Previous milestone ASan/UBSan results are not final-candidate sanitizer evidence.
- Physical qualification remains outstanding: Gemini owns radio access. No new throughput, retune latency, RF validity, target stack usage or long soak claim. Earlier baseline is not candidate evidence.

See HANDOFF.md for reproduction and remaining acceptance gates.


The [independent qualification record](P0_FINAL_QUALIFICATION.md) supersedes the milestone 5 sanitizer and stress coverage counts for firmware bac26fa.
