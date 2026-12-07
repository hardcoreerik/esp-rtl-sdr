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

## Hardware checkpoint: 10,000 hot retunes (2026-12-05)

**PASS at 12:50:24 Pacific**, one receive-only run on COM17 Tab5
(ESP32-P4, RTL-SDR Blog V4L, ESP-IDF 5.5.4, stock hcd_dwc.c; OrcSDR's
existing root-port recovery patch in hub.c/usb_host.c remains applied).
Driver e2a8504fd8d25a6b161ee8db2b87dff47bc1dcd2, not later revisions.
9-channel range 444.95–445.05 MHz, 240 kS/s, reuse off,
metadata=1 grace=2 guard=10000 bytes=16384 count=4 interval=280.
10,000 target, device tune counter 10002/0. Final checkpoint reports zero
gaps, losses, ring drops, USB errors, failed controls and known lost samples;
no fault, bulk-error or disconnect messages in captured run logs.
Final free internal memory 33,855 bytes. The scanner was stopped and splash
gate restored at completion.

**Host interruption:** 12:04:21 PC script stopped on garbled serial line
(KeyError: 'tune'); checkpoint labelled failure at 3562 is a host event.
At 12:04:57 device counter 3636/0, no reboot or fault logged. Script was
rejoined without rebooting device; two rejoin attempts encountered busy
COM17. The run was not continuously observed by host. The attach script's
elapsed time is only the attached portion, not total device run time.
Final checkpoint lacks phase rows, so use at-8000 (12:36:00, 256 retunes).
No proof of equal call reception, absolute absence of physical sample
loss, speed gain over old cancellation mode, or hardware qualification of
7760112/708754f or other geometries.

| Phase | min ms | median ms | p95 ms | p99 ms | max ms |
|---|---:|---:|---:|---:|---:|
| queue | 0.392 | 8.246 | 16.093 | 18.518 | 20.373 |
| drain | 103.961 | 118.969 | 132.964 | 133.968 | 136.190 |
| tuner | 24.329 | 24.412 | 26.481 | 26.565 | 26.734 |
| frontend | 6.913 | 6.929 | 6.958 | 7.010 | 7.134 |
| fifo | 3.255 | 3.275 | 3.301 | 3.327 | 3.389 |
| resume_to_iq | 33.733 | 33.994 | 34.178 | 34.212 | 34.227 |
| request_to_iq | 178.657 | 204.083 | 214.973 | 217.688 | 218.161 |
| request_to_guard | 212.938 | 238.507 | 249.304 | 252.050 | 252.646 |

Evidence: F:/Ai/OrcSDR-Temp/drv-rel-2026-12-05/:
r16k4.out, r16k4-attach.out, r16k4-checkpoints.jsonl, r16k4-serial.log,
DV_DRIVER_RELIABILITY_HANDOFF.md. Exact checkpoint excerpts and source
SHA256 values are archived in docs/validation/tab5-retune-2026-12-05.json
in the driver repository. Next: repeat baseline on 7760112, then smaller
transfer geometries and conducted reception A/B. No production default change.

## Follow-up hardware smoke: 7760112, 100-retune ladder

The archived OrcSDR image pinned to 77601129b8c28b397b074aa57605091598e13397
was flashed to COM17 and verified by esptool. App SHA-256:
261aae2b3bdab8e3a31d686f57566255c6ec2e9ca781cbbbb751b2f90487f9ac.
Same receive-only geometry/settings as e2a8504, reuse off, no Pluto TX.
MCP-compatible receive-only serial runner reused the original command helpers
without importing Pluto/iio; baseline counter 0. At 12:56:43, checkpoint
12/0; at 12:57:24, checkpoint 106/0. PASS at 12:57:26, script-relative
poll counter 105, final checkpoint device counter 106. Zero reported gaps,
loss, ring drops, wrong rate, failed controls, USB errors, known loss and
gate loss; no armed error log patterns. Internal free 33,855 bytes.
Normal scan stop and splash-gate restoration confirmed.

| Phase | median ms | p95 ms | max ms |
|---|---:|---:|---:|
| queue | 8.270 | 16.399 | 19.409 |
| drain | 118.971 | 132.961 | 133.969 |
| tuner | 24.401 | 26.451 | 40.832 |
| frontend | 6.928 | 6.955 | 7.142 |
| fifo | 3.274 | 3.293 | 3.370 |
| resume_to_iq | 34.031 | 34.173 | 34.259 |
| request_to_iq | 203.608 | 215.129 | 230.172 |
| request_to_guard | 238.084 | 249.514 | 264.603 |

116 retained timing rows at the 100 checkpoint, not a 10,000-retune soak.
The median first-IQ result (203.608 ms) is consistent with the e2a8504
baseline; no performance gain or reception equivalence claimed.
Evidence: r776-16k4-mcp100.out, r776-16k4-mcp100-checkpoints.jsonl,
r776-16k4-mcp100-serial.log and flash-7760112-mcp.log in the same evidence
folder; compact checkpoint archive docs/validation/tab5-retune-7760112-100-2026-12-05.json
in the driver repository. Next: extended 2,000 and 10,000 targets before
smaller-geometry tests. Latest lifecycle review commit 708754f remains
hardware untested.

## P0.1 milestone A: retain active attachment through unplug/close (2026-12-05)

High severity source findings: disconnect could close after EP0 acquisition
failed or bulk ownership remained; interface release status was discarded;
active attachment close failure discarded its pointer and logical claim;
uninstall and select-device did not check close success.

The client now retries on ordinary event passes, with nonblocking API and
EP0 admission, no halt/flush/clear on disconnect, zero live bulk/control
ownership required, and nonblocking control mutex acquisition. Failed
interface release retains the interface claim. Failed device close retains
the attachment pointer/address/logical claim. No IDLE, rescan or disconnected
event until actual close succeeds. Uninstall retains handle on close failure;
select-device returns BUSY rather than rebinding. Client stops new probing
after destruction begins. Destroying flag is atomic.

If the HCD never returns ownership, teardown stays pending and FAULT rather
than guessing it is safe. This intentionally trades availability for safety.
The probe-only deferred close array, concurrent probe/hub operations,
public stop admission and control callback semaphore retirement remain
separate audit items; no claim of fully race-free teardown or physical
hotplug recovery. No new API, no tuner change, no physical device accessed.

Validation: 25/25 host suites, 44 actual start/disconnect checks and 25
actual uninstall checks. Real close function and unplug admission extracted
into the harness; platform USB calls mocked. Initial test compile used an
undefined ESP_FAIL stub; corrected to driver USB error before final pass.
Native ESP-IDF 5.5.4 benchmark builds, app 0x60a20 bytes (62% free);
previous 0x60cf0, delta -720 bytes. No new dynamic allocations; RAM impact
not measured on hardware. Environment warning about Python interpreter,
no compiler warnings observed in captured incremental build. Logs:
build/p0-lifecycle-config.log, build/p0-lifecycle-host-build.log,
build/p0-lifecycle-host-tests.log, build/p0-lifecycle-idf.log.

Run from checkout:
```powershell
cmake -S tests/host -B build/host-vs -G "Visual Studio 17 2022"
cmake --build build/host-vs --config Debug --parallel 4
ctest --test-dir build/host-vs -C Debug --output-on-failure | Tee-Object build/p0-lifecycle-host-tests.log
& build/host-vs/Debug/esp_rtl_sdr_start_disconnect_tests.exe
& build/host-vs/Debug/esp_rtl_sdr_actual_uninstall_tests.exe
```
Expect 25/25 and the check counts above. Native build follows the existing
p4_retune_benchmark ESP-IDF instructions; build only, no flash in this session.
Gemini: pin the exact later revision after the active soak ends. Test unplug
while streaming, while retuning, during start/stop and repeated replug.
Require no premature IDLE, no stale callback, no old device claim after
successful retirement, successful rebind or explicit retained FAULT.

## 7760112 extended receive-only ladder (2026-12-05)

Gemini's completed logs were read independently; no serial or hardware access
by the documenting session. Same metadata/grace/guard configuration, 240 kS/s,
four transfers, interval 280. Source: F:/Ai/OrcSDR-Temp/drv-rel-2026-12-05/.
Exact final checkpoints and hashes in docs/validation/tab5-retune-7760112-ladder-2026-12-05.json.
No newer driver revision qualified by these runs.

| Bytes/URB | Target | Device successes/failures | PASS time Pacific | Median first IQ ms | P95 ms | Max ms | Median drain ms | Internal free B | Worker busy per mille |
|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|
| 16384 | 10000 | 10002/0 | 14:21:20 | 204.319 | 209.808 | 218.060 | 123.964 | 33855 | 311 |
| 8192 | 2000 | 2003/0 | 14:35:11 | 124.408 | 139.539 | 141.698 | 66.963 | 33831 | 364 |
| 4096 | 2000 | 2021/0 | 14:47:35 | 84.380 | 93.373 | 102.333 | 25.977 | 33875 | 420 |

All three report zero failed retunes, gaps, losses, ring drops, wrong rate,
failed controls, USB errors, known loss, and acquisition gate losses at
the final checkpoint; runner error-pattern map empty. These are reported
counters and captured runner patterns, not proof of loss-free RF.
The timing windows are the last 256 retunes, not full-run latency distributions.
The original e2a8504 host interruption remains disclosed above; no similar
interruption is indicated by these three final records. 4 KiB first-IQ
median is 58.7% lower than 16 KiB on 7760112, with increased worker busy
(311 to 420 per mille). No reception-equivalence claim, no production default
change, and no smaller-geometry 10,000-retune qualification yet.
