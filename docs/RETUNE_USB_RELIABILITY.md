# Retune USB reliability candidate (2026-12-05)

Base: ba20ba3 (feature/low-latency-acquisition-orcsdr). No OrcSDR or
ESP-IDF source patch is required for this candidate. EP0 optimization
remains separate, on feature/ep0-latency-optimization.

## Reported device evidence

Tab5 ESP32-P4, stock IDF 5.5.4, RTL-SDR Blog V4L, 240 kS/s scanner.
Short grace 2 ms, 4 x 16384-byte URBs, guard 10000 us: five reported
HCD assertions in _buffer_parse_bulk, after 6–11 min. A reported
coredump showed a normal completion interrupt but active descriptor.
Late channel-disable after cancellation is a hypothesis, not proved.
The SDK source confirms the descriptor-success assertion. Do not
remove or weaken the assertion as a driver workaround.

The serial log soak_104512_serial.log was inspected: 10:53:28 and
10:53:52 bulk status=1, then four invalid-state resubmissions; the
latter burst ends in a device-disconnected event. The disconnect's
root cause is unknown. The experimental OrcSDR HCD restart is not
part of this candidate. The report's 9/38 vs 15/38 caught calls is
insufficient to establish equivalence or non-inferiority.

## Candidate changes

Normal hot retunes, live rate changes and sideband operations now pause
resubmission and wait for natural completion, without halt/flush/clear.
retune_drain_grace_ms is now a diagnostic threshold, not cancellation
authorization. A nonzero value under 800 logs a debug overrun and waits
the remainder of the 800 ms budget. Zero selects the full 800 ms.
On timeout the driver logs an explicit fault, reports an error, stops
resubmission and retains outstanding URBs. It never tunes on top of live
URBs or assumes a timeout means retirement.

Failed transfers are not resubmitted by bulk callbacks. A pending
recovery flag also gates subsequent successful callbacks; recovery
runs under the shared EP0 admission flag. The error recovery path
flushes the already-halted endpoint, waits for outstanding callbacks,
then clears and resumes. A rejected flush/clear or retirement timeout
faults rather than blindly resubmitting. It does not request another
endpoint halt. This is a fail-closed policy, not a guarantee of recovery
from every host error or an actual unplug. Ordinary tuning is deferred
when recovery is pending. Stop/teardown still have a separate bounded
forced cancellation fallback; clear is after retirement in that helper.
Unplug cleanup remains unchanged and still needs hardware regression.

Bulk ownership uses atomic counts; start/resume reserve a count before
submission and roll back a failed submit. Callbacks retire at their final
semaphore/pool access, and successful resubmit retains ownership.
Resume refuses outstanding URBs, detects submission failure, logs the
reason and propagates the error. This avoids claiming a completely
successful resume after a rejected submission. Existing lifecycle
restrictions remain in place. No IQ, PLL or RF programming changes.

## Hardware acceptance plan

Use stock ESP-IDF 5.5.4, no experimental HCD restart. Keep EP0 GPIO
reuse off. Preserve the exact existing scanner firmware and evidence.
On an assigned idle Tab5, use the same V4L and conducted attenuated
test setup. Begin with the existing 4 x 16 KiB geometry and grace 2.
Check logs and counters, then compare 4 x 8 KiB, 4 x 4 KiB, 4 x 2 KiB
and 2 x 4 KiB where supported. At 240 kS/s CU8, queued capacities are
136.5, 68.3, 34.1, 17.1 and 17.1 ms respectively (not measured drain
times). Smaller buffers may cost more CPU and USB scheduling overhead.

Start at 10 hops then 100, 2000, and at least 10000 retunes per
promising setting, exceeding reported failure windows; repeat cold
boots and extended 75-minute call-capture runs. Log panics, disconnects,
URB errors, known/unknown loss, faults, retune latency percentiles,
guard latency, RF witness and caught/missed calls. Do not infer RF
integrity from guard metadata. Capture each configuration in a distinct
file in the invocation directory. Test sideband, live rate changes,
stop/start, unplug, failed recovery and reconnect separately.
No acceptance from a build or mocked USB tests alone.

Example standalone serial (one RUN per boot):
    GRACE 2
    GUARD 10000
    TRACE OFF
    RUN 240000 4096 4 453000000 453012500 100

With benchmark firmware already on assigned board:
    python tests/scripts/capture_retune.py --port COM39 --rate 240000 --bytes 4096 --count 4 --fa 453000000 --fb 453012500 --hops 100 --grace 2 --guard 10000 --log natural-4k.log
    python tests/scripts/summarize_retune.py natural-4k.log

Use the actual assigned port, never bypass an active or stale lock.
The benchmark does not certify sustained 2.56/3.2 MS/s operation.
Resume performance research only after stability and reception evidence.

## Software verification

MSVC Debug: 23/23 CTest suites passed, including actual natural drain, stop cancellation ordering, and error recovery with mocked USB. Native ESP-IDF 5.5.4 ESP32-P4 standalone retune benchmark built successfully (0x60910 bytes, 62% free in example app partition). API docs check: 121 symbols. Logs: build/reliability-host-tests.log and build/retune-554/log/. No hardware accessed. Actual USB controller behavior, sustained stability and call reception remain unverified. A separate direct callback/ownership mock harness was attempted but not added because the local write tool timed out; the hardware build covers compilation of those paths, not their runtime behavior.

## Follow-up: callback ownership and startup fences

The previously missing ownership harness is now implemented. It extracts the actual completion-error classifier, resubmit/retire helpers and bulk resume function and tests them with deterministic callback and submit mocks. Cases include expected and unexpected cancellation, failed callbacks, partial pool submission, early failure during first or final submission, and healthy resubmission. Recovery/queued EP0 work is gated during startup; the lifecycle harness rejects an early bulk failure without emitting STREAM_STARTED. Resume detects an early final-submit callback failure before reporting success. MSVC Debug: 24/24 CTest suites passed. Native ESP-IDF 5.5.4 ESP32-P4 build passed (395808-byte app). Logs: build/ownership-host-tests.log and build/retune-554/log/. This is software evidence only; no hardware access or changes to the scanner test. No new public API.

## Lifecycle review

See [RETUNE_RELIABILITY_REVIEW.md](RETUNE_RELIABILITY_REVIEW.md) for the follow-up review, lifecycle corrections, 25-suite regression results and remaining hardware-dependent risks.
