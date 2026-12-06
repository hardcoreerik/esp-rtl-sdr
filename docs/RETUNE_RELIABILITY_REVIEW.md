# Reliability review: USB ownership, recovery, and lifecycle

Date: 2026-12-05. Reviewed driver baseline ba20ba3 and reliability commits
published as e2a8504 and 7760112. Review scope: actual bulk completion,
retirement, drain/resume, error recovery, start/stop/reset/uninstall,
disconnect, acquisition metadata and host regression seams. This is a
source/host review, not a physical HCD reproduction or whole-repository
formal concurrency proof. No scanner firmware, SDK or hardware changed.

## Findings and disposition

| Severity | Finding | Disposition |
|---|---|---|
| High | Startup failure ignored stop/cleanup result and could overwrite FAULT with IDLE for non-USB errors. | Preserve FAULT when cleanup fails; return cleanup error unless detached; log original error. Actual startup failure regression. |
| High | Stop ignored interface release status and cleared the claim flag on failure. | Retain claim and fault on release failure; retry stop. Actual stop/reset regression. |
| High | Stop could release interface while a previous or cleanup EP0 transfer was still outstanding. | Check control ownership before and after cleanup; retain interface and report timeout. Actual stop/reset regression. |
| High | Reset only checked outstanding bulk URBs, allowing IDLE while interface or EP0 was still owned. | Refuse reset when interface claimed, control transfer outstanding, EP0 window busy, start in flight, or detach pending. Actual reset regression. |
| High | Uninstall could begin while startup was in flight, while startup temporarily drops API lock. | Reject uninstall while start-inflight is set under API admission lock. Actual uninstall regression. |
| Medium | Natural drain could report success on a detached device after transfers retired. | Reject detach at entry and after drain, exit wait early on detach. Actual drain regression. |
| Medium | Stop/reset header described only the bulk timeout case and obsolete shared cancellation order. | Clarified contract and retry requirement. |

## Previously implemented protections rechecked

- Natural retune drain avoids ordinary halt/flush/clear; no EP0 after a
  drain timeout; outstanding transfer ownership stays visible.
- Atomic URB count reservations precede submit; failed submits roll back;
  retirement occurs after final semaphore access; successful resubmit retains
  its ownership. Deterministic ownership harness checks early and partial
  completion errors but not every cross-core interleaving.
- Error callbacks do not resubmit failed transfers, including unexpected
  cancellation. Recovery flush/retirement/clear order and return checks are
  covered by mocked USB. No claim of successful RF reacquisition.
- Acquisition epochs identify configured center, not physically calibrated
  RF; settling guard remains an exclusion policy, not RF proof.

## Remaining risk register

1. Stock DWC HCD failure cause remains a hypothesis; stop/free fallback and
   unplug cleanup can still issue forced endpoint cancellation. The review
   does not prove teardown is immune to the controller defect. Test stop,
   failed start, disconnect and unplug separately from healthy retunes.
2. Actual transfer error recovery deliberately faults when flush/clear
   rejects the operation; a submit rejection need not mean the pipe is
   halted. Further work should classify those cases without introducing
   cancellation on a healthy pipe.
3. The existing close/deferred-close and unplug path deserves a separate
   audit: interface release and detach ownership are not comprehensively
   hardened here. Existing volatile state, pending controls, and public API
   concurrency are not converted into a fully synchronized state machine.
4. USB_ERROR invalidates the observed settling guard for the affected epoch.
   This is conservative; recovery without a new acquisition epoch does not
   restore guard-passed semantics. Characterize scanner handling before
   altering metadata; never silently relabel samples.
5. Silent no-IQ stalls with outstanding URBs are not yet reliably detected
   outside an explicit drain. A bounded, state-aware progress watchdog and
   structured fault events are candidates, but need idle/low-rate/retune
   baseline timing and careful ownership design.
6. Stop timeout does not currently bound all USB calls and EP0 cleanup;
   SDK calls may block. Public stop timeout contract is not a hard real-time
   guarantee. No new such guarantee is introduced.
7. Short natural transfer geometry and decoder reception quality still
   require hardware validation; 83 ms from the cancellation configuration is
   not a demonstrated latency for the reliability branch. EP0 GPIO reuse
   remains separate and off during reliability tests.

## Reproduction

From the driver checkout, MSVC Debug:
    cmake -S tests/host -B build/host-vs -G "Visual Studio 17 2022"
    cmake --build build/host-vs --config Debug --parallel 4
    ctest --test-dir build/host-vs -C Debug --output-on-failure

New actual stop/reset harness extracts the real functions. Mocked checks:
drain timeout retains live URBs; EP0 outstanding before or during cleanup;
interface release rejection keeps claim and FAULT; retry succeeds; reset
refuses active lifecycle ownership. Existing harnesses exercise startup
cleanup timeout, uninstall during startup, and detach during natural drain.
Initial host compile exposed a duplicate mock esp_err_to_name definition;
removed the duplicate and rebuilt. Final 25/25 CTest suites passed.
Native ESP-IDF 5.5.4 ESP32-P4 benchmark build passed (0x60cf0-byte app,
62% free in example partition). Logs: build/review-host-tests.log and
build/retune-554/log/. No new public functions or configuration fields.

Keep hardware validation pinned to the exact revision in use until the
current run ends; compare the new revision separately. Follow
RETUNE_USB_RELIABILITY.md for on-device test matrix and serial capture.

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

## P0.1 milestone B: EP0 retirement and deferred probe ownership

The control callback previously cleared ctrl_inflight before its final
semaphore access. A timed-out submitter could allow a new control transfer
or close while the previous callback was still using that semaphore.
The callback now gives the semaphore first and publishes retirement last;
a woken waiter verifies retirement before reading/reusing the transfer.
A timed-out outstanding transfer still cannot be resubmitted. Client-task
temporary control submissions try the mutex without waiting, so an app
waiting for client events cannot be blocked by the client waiting for it.

Temporary probe/hub opens and deferred closes now share the API lock;
the client takes it nonblocking after pumping events, emits READY/ENUMERATED
outside it, and does not probe during pending detach or destruction.
A failed temporary close parks the handle and (for a keep-open probe) its
logical claim. Further temporary opens are blocked until retry succeeds.
A deferred close is never treated as a successful probe. Once closed, a
rescan is requested if no active attachment exists. Hub power-cycle API
uses the same admission lock and can return BUSY if a close is pending.
The client must still be able to pump events while an application holds
the API lock and waits on EP0.

Host 26/26 suites, 15 actual control/deferred-close checks: give-before-
retire, normal submit, early wake, timeout/late callback, no reuse while
owned, failed close, retry and one logical claim release, lock contention.
Native ESP-IDF 5.5.4 app 0x608c0 bytes (62% free), -352 bytes vs milestone A.
One byte claim-address field added, no new dynamic allocations; physical
RAM and USB timing not measured. Python environment warning only in captured
incremental build. Logs build/p0-ctrl-config.log, build/p0-ctrl-host-build.log,
build/p0-ctrl-host-tests.log, build/p0-ctrl-idf.log.

Run the standard full host build/test and additionally:
```powershell
& build/host-vs/Debug/esp_rtl_sdr_control_close_tests.exe
```
Expected 15 checks PASS. No physical test in this session. Remaining risks:
device-gone during a temporary probe before active publication, multi-handle
probe/claim interleavings, lifecycle admission and state synchronization.
Gemini should verify fresh enumeration, multiple replug cycles, delayed
EP0 completion and close retry, with no orphaned handle or double claim.

## P0.2/P0.3 milestone: steady-state watchdog and structured progress

Track accepted USB submissions, completion callbacks, nonempty IQ, pull
publication and callback delivery return independently with atomic counters
and monotonic millisecond stamps. State and streaming flags are atomic.
Both workers attempt nonblocking watchdog admission. EP0/transition
ownership suppresses faults and rearms; steady-state no URBs/no completions/
no IQ latch FAULT, retaining submitted ownership. Backpressure is not
classified as a USB failure. New esp_rtl_sdr_get_progress API exposes
state, reason, counters, last timestamps, deadline and outstanding URBs.

27/27 host suites and 29 actual watchdog checks pass; native ESP-IDF 5.5.4
benchmark 0x61240 bytes (397888, 62% partition free), +2432 bytes versus
03efc0f. No dynamic allocation introduced; per-handle atomic tracker adds
storage and per-completion accounting; physical CPU/RAM cost unmeasured.
Existing drain harness extraction initially included the new watchdog and
failed to compile; corrected extraction before full pass.
Logs build/p0-progress-host-build.log, build/p0-progress-host-tests.log,
build/p0-progress-idf.log. Run standard host build/ctest and
build/host-vs/Debug/esp_rtl_sdr_progress_tests.exe for 29 checks.

No physical hardware accessed. Repeated deliberate transitions can defer
detection; counters track transport, not valid RF or application reads.
Polling can be deferred by contention. Further diagnostic fault context,
lifecycle admission, recovery metadata and hardware false-positive tests
remain open. Gemini should measure unchanged soak workload and deliberate
stall/consumer backpressure separately on the exact pinned revision.

## P0.4 milestone A: public stop admission and detach-aware drain

Public stop now reserves stop_inflight under API lock before releasing it
to enter the EP0 window. Start/reset/select/uninstall and client detach
cleanup reject/defer while stop owns the attachment. The fence remains
until internal stop returns, including its callback. Cleanup-only handles
must use uninstall retry, not public stop. This prevents the observed
admission gap; it does not make raw handle lifetime safe against arbitrary
calls concurrently with a successful uninstall. Owner serialization remains
required. Stop/free drain skips forced halt/flush/clear after observed
detach, and skips cleanup EP0 writes if detached. A detach can still occur
between a check and an IDF call; IDF errors remain checked.

Host 27/27, expanded actual stop/reset, start/disconnect, uninstall and
drain regression tests. Native P4 ESP-IDF 5.5.4 app 0x612e0 (398048 bytes,
62% free), +160 versus 4de3510. Logs build/p0-stop-host-build.log,
build/p0-stop-host-tests.log, build/p0-stop-idf.log. No physical tests.
Remaining audit: pending control fields, device publication, metrics races,
callback reentrancy and complete lifetime contract.

## P0.5 milestone: recovery acquisition fencing

Endpoint recovery no longer resumes an acquisition-enabled stream with its
guard permanently invalidated. Require retired ownership, known prior
configuration, successful FIFO reset and a new recovery epoch before
resume. Failure or detach faults without resubmission. Recheck lifecycle
and detach admission after taking EP0. Legacy untagged behavior preserved.
New recovery flag is consumer-first-delivery only, with unknown loss and
USB error; generation unchanged. Guard is software exclusion, not RF proof.

Host 27/27. Extracted actual recovery and boundary helper test uses the
real Timeline/Cursor and injected FIFO-reset outcomes: success, reset
timeout, detach, epoch failure, uncertain configuration and stop fence.
First build failed because a bulk-ownership fixture included the new
helper; extraction boundary fixed, full suite passed. Existing FIFO
fixture tests the actual reset pair and ordering. Native IDF 5.5.4 app
0x614a0 (398496 bytes, 62% free), +448 bytes versus f6a002d.
Logs build/p0-recovery-host-build.log, build/p0-recovery-host-tests.log,
build/p0-recovery-idf.log. No hardware recovery, physical RF boundary or
reception verification performed; those remain qualification gates.

## P0.3 milestone B: structured transport outcomes

Add successful-completion timestamp, completion error/cancel/timeout,
failed submit, callback retirement, attempted recovery, accepted recovery
resume and failed recovery counters. Make existing recovery attempt/last
data counters atomic. Add stable enum and associated esp_err_t for every
bulk_stream_fault call site. These are per-stream diagnostic snapshots,
not a transactional accounting invariant at arbitrary concurrent reads.
Other state/control/lifecycle errors still use existing error APIs.
The new unreleased progress struct grew; rebuild against exact header.

27/27 host suites: actual bulk ownership fixture verifies submit,
completion, failure, cancellation and retirement accounting; actual
recovery fixture verifies recovery success and failure classification.
Native 5.5.4 app 0x616a0 (399008 bytes, 62% free), +512 versus a5bb127.
No new heap allocation path; additional atomic storage and callback
accounting; physical free-memory and CPU effects not measured.
Logs build/p0-diagnostics-host-build.log, build/p0-diagnostics-host-tests.log,
build/p0-diagnostics-idf.log.

## P0.1/P0.4 milestone C: temporary identification ownership (2026-12-05)

Source review of ESP-IDF 5.5.4 usb_host.c (usb_host_device_open,
USBH_EVENT_DEV_GONE and usb_host_device_close) confirms that client
DEV_GONE identifies an SDK handle, and the open call publishes its output
after recording the opened address. A temporary identification open
previously was not tracked by the driver event callback, which only
compared the event to the active device pointer. An unplug during an
invasive probe could therefore be ignored before attachment publication.
Unclaimed descriptor/tuner probes also had a check/open race with other
receiver handles, because only keep-open probes reserved the claim.

Reserve a shared address claim for every identification open, including
discovery-only probes. Claim-table reads during candidate rebuild now
take the shared session lock; the reservation itself is authoritative.
Release on open failure or confirmed close; a failed close retains the
claim and handle in existing deferred-close ownership. Claim capacity can
temporarily limit discovery, deliberately fail closed. Do not perform
invasive probes against another receiver's claimed address.

Track opening, temporary and active identity under a short attachment
critical section. DEV_GONE during open-before-pointer publication
conservatively invalidates that probe on an unmatched event. DEV_GONE
during identification or before promotion invalidates the temporary
attachment, not an unrelated active receiver. Promotion and detach
classification are serialized. Outstanding control ownership prevents
promotion. Active close clears the identity only after the SDK closes
successfully. Active detach still marks acquisition discontinuity.
No blocking USB call or session mutex acquisition inside the identity
critical section; active detach takes the acquisition metadata mux
inside it, with no reverse order in the reviewed paths.

Host 28/28 suites, 18 checks exercising actual probe_candidate and
client_event_cb with the production identity helper and real claim table:
normal discovery and bind, detach before open returns, detach during
identification, topology and close, unrelated early detach, active detach,
open failure, failed close/retained claim, competitor rejection, unknown
profile, outstanding EP0. Existing control-close harness covers actual
deferred close retry. Deterministic injected interleavings, not physical
USB or proof of all SDK event orderings. Native ESP-IDF 5.5.4 app 0x61910
(399632 bytes, 62% free), +624 bytes versus abde44d. No new heap allocation
path or public API; physical memory and timing impact unmeasured. Existing
Python venv warning persists. Logs build/p0-probe-host-build.log,
build/p0-probe-host-tests.log and build/p0-probe-idf.log.

Run from the isolated checkout:
```powershell
cmake -S tests/host -B build/host-vs -G "Visual Studio 17 2022"
cmake --build build/host-vs --config Debug --parallel 4
ctest --test-dir build/host-vs -C Debug --output-on-failure | Tee-Object build/p0-probe-host-tests.log
& build/host-vs/Debug/esp_rtl_sdr_probe_attachment_tests.exe
```
Expect 28/28, actual probe attachment checks=18 PASS. Build the native
p4_retune_benchmark with ESP-IDF 5.5.4; no flash in the engineering session.

Residual limitations: this fences observed driver events, not an SDK
event lost before its opened-address registration, nor a guarantee
against SDK handle reuse with queued stale events. An event can arrive
after successful discovery or before application delivery of READY; apps
must handle asynchronous detach. Temporary hub-control handles are not
covered by the SDR identification identity helper. Multi-handle physical
enumeration and unplug/replug remain open. Control mailbox, callback
ownership and legacy metrics synchronization remain separate P0 work.
Gemini: after current tests finish and explicit integration, validate
descriptor-only and invasive tuner-probe paths, unplug during bind,
replug and rebind, two receivers contending for an address, and failed
close/retry; no false ready for a known detached temporary attachment,
no lost claim, no double release or HCD assertion.

### P0 control synchronization research milestone 2

Frequency/rate candidate: revision-specific acknowledgment, stream-generation admission, post-drain snapshot; focused host regressions pass against exact extracted retune worker with mocked hardware. Full host/native builds outstanding; sideband and applied-state races remain. See [implementation evidence](research/P0_CONTROL_SYNCHRONIZATION_IMPLEMENTATION.md). Not hardware-qualified.

### P0 control synchronization research milestone 3

All seven live controls migrated to the mailbox; exact extracted retune, sideband and stop workers passed deterministic host tests with USB mocks and ASan/UBSan. Captured bandwidth/gain supersession is revision-scoped; pending bias OFF blocks public-stop bias retention. Requested shadows are not physical readbacks. Complete lifecycle/callback/applied-state synchronization and full qualification remain open. See [implementation evidence](research/P0_CONTROL_SYNCHRONIZATION_IMPLEMENTATION.md).


## Imported upstream reliability evidence (5e558ba; not new candidate validation)

## P0.4 milestone B: overlapping callback ownership (2026-12-05)

The prior global callback task and depth did not identify concurrent
emitters. A real host two-thread interleaving of extracted production
emit_after_unlock/check_not_reentrant reproduced the failure before the
fix (build/p0-callback-red.log): the first callback was incorrectly
treated as an ordinary caller while a second callback was active.

Replace the single owner with an intrusive stack-frame registry under a
short per-handle SMP critical section. Each invocation registers its own
frame and removes only that frame, including nested invocations and
non-LIFO returns across tasks. Retune/live-rate async classification
uses the same per-task guard. No lock across user code, no heap or
fixed slot limit. All registry operations are under callback_mux.
Uninstall atomically checks membership/emptiness and closes admission
under that mux while holding the API lock. Reentrant uninstall returns
REENTRANT, other active callbacks return BUSY without entering destruction;
new events are suppressed after destruction begins, including internal
stop events. Worker join remains required. Lock order API -> callback mux;
never acquire API while holding callback mux. Callback must return
normally; do not delete its task, longjmp or throw across the C API.

This protects admitted callbacks, not arbitrary raw-handle lifetime:
external owner must quiesce other API calls before uninstall, including
calls between API unlock and dispatch. Application callbacks may overlap;
their own state must be thread-safe. No serialization of user callback
execution, no new public API. Prefer stopping and quiescing consumers
before uninstall to avoid BUSY retries.

Host 29/29 suites, 10 actual callback checks with two host threads,
nested emission, unrelated task allowed, and destruction suppression;
27 actual uninstall checks including foreign active callback rejection.
Initial green build required adding the private include path to the
existing uninstall fixture; full suite then passed. Native ESP-IDF 5.5.4
benchmark app 0x61930 (399664 bytes, 62% free), +32 bytes vs 8a7e864.
Physical stack/critical-section overhead unmeasured. No physical access.
Logs build/p0-callback-red.log, build/p0-callback-host-build.log,
build/p0-callback-host-tests.log, build/p0-callback-idf.log.

Reproduce from checkout:
```powershell
cmake -S tests/host -B build/host-vs -G "Visual Studio 17 2022"
cmake --build build/host-vs --config Debug --parallel 4
ctest --test-dir build/host-vs -C Debug --output-on-failure | Tee-Object build/p0-callback-host-tests.log
& build/host-vs/Debug/esp_rtl_sdr_callback_ownership_tests.exe
& build/host-vs/Debug/esp_rtl_sdr_actual_uninstall_tests.exe
```
Gemini: after explicit integration, exercise IQ/health callback overlap
with retune/rate event callbacks, reentrant lifecycle rejection, ordinary
app query/control, stop and uninstall retry, no deadlock or post-shutdown
callback. Physical scheduling and latency must be measured separately.

## P0.4 milestone C: synchronized legacy metrics (2026-12-05)

The API mutex did not synchronize legacy metrics writes from USB
completion, delivery and pull-read paths. The extracted actual get_metrics
regression returned a partial producer update (new 64-bit byte count with
old block count) before the fix. Red log build/p0-metrics-red.log.
This demonstrates a logical torn snapshot on host, not a measured
hardware 64-bit torn load.

Protect legacy metric updates and copies with one short per-handle SMP
critical section. Includes byte/block/short-transfer counts, overruns,
drops, pull consumed bytes, high-water marks, transfer counts/errors/
timeouts, sequence, 64-bit transfer timestamp, stream start time and
last-error pair. Snapshot counters together for metrics/stream stats/
health; effective rate uses the snapshot, not another live counter read.
Capture metadata copies its legacy counters under the same lock. Use
atomic individual current frequency/rate scalars; this is not an atomic
multi-field hardware configuration transaction. Preserve existing API
struct layout, mixed legacy consumer-drop units and health semantics.
No new heap path. No lock across IQ memcpy, sampling loop, queue,
USB operation, waiting, callbacks or formatting. API/pull mutex can
precede metrics mux; no reverse acquisition while holding metrics mux.

During review also moved legacy sample extrema calculation before
filled-queue publication, while the callback still owns the slot;
removed an ineffective flag write after returning a rejected slot to
free_q. This avoids reading recycled IQ storage after publication.
Queue visibility can precede the associated metrics update; snapshots
are coherent for each protected update, not globally transactional
with all ring indices, progress counters or acquisition state.

Host 30/30 suites, four actual query scenarios (metrics, stream stats,
health, error), existing concurrent acquisition producer/reader fixture
and lifecycle regressions pass. Target compile initially caught an
incorrect .load() added to a non-atomic input stream config field;
corrected, then final ESP-IDF 5.5.4 native build passed, app 0x61ca0
(400544 bytes, 62% free), +880 bytes vs 765afc5. Physical critical-section
duration, CPU cost, stack and internal memory impact are not measured.
Logs build/p0-metrics-red.log, build/p0-metrics-host-build.log,
build/p0-metrics-host-tests.log, build/p0-metrics-idf.log. Existing
Python venv warning remains. No hardware access.

Run from the isolated checkout:
```powershell
cmake -S tests/host -B build/host-vs -G "Visual Studio 17 2022"
cmake --build build/host-vs --config Debug --parallel 4
ctest --test-dir build/host-vs -C Debug --output-on-failure | Tee-Object build/p0-metrics-host-tests.log
& build/host-vs/Debug/esp_rtl_sdr_metrics_snapshot_tests.exe
```
Expect 30/30 and "actual legacy metrics, stream stats, health and error
snapshots: 4 scenarios PASS". Build native examples/p4_retune_benchmark
with ESP-IDF 5.5.4; no flash in this engineering session.

Remaining risks: no host extraction of the complete bulk callback;
sample-extrema ownership correction is source-reviewed/native-built,
not independently fault-injected. Related applied/requested gain,
bandwidth, preferred values and compound control ownership belong to
the independent control synchronization integration. Reconcile atomic
RF/rate scalar changes when integrating that branch. Legacy stats remain
diagnostic, not proof of RF validity, and lifecycle owner must quiesce
external API users before destroy. Physical tests should exercise
concurrent queries at 240 kS/s and full supported sample rates in READ,
CALLBACK and mixed modes, checking monotonic counters within a stream,
no impossible 64-bit jumps, correct reset behavior, no throughput or
reception regression, and worker busy/heap/latency against exact baseline.


### P0 control synchronization milestone 4

Reconciled callback ownership and metrics changes from 5e558ba with mailbox lifecycle fences. Focused stress and extracted retune tests passed; integrated build, fairness and full applied-state/callback qualification remain open. See implementation evidence.

## P0 integrated candidate
See docs/research/P0_CONTROL_SYNCHRONIZATION_IMPLEMENTATION.md milestone 5 and HANDOFF.md. Both full host suites and 5.5.4 native build pass; 6.1 and physical qualification remain open. No new measured retune latency.


The [P0 qualification record](research/P0_FINAL_QUALIFICATION.md) reconciles callback and metrics changes at reliability tip 5e558ba and distinguishes host tests from physical retune measurements.
