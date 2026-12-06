# P0 control synchronization research — milestone 1 (2026-12-05)

Status: mailbox primitive validated on host; NOT integrated into the USB driver. No physical testing. Base: 8a7e8643f6a876afd581828ea8e8af48065bc1d5 (fix/retune-usb-reliability). Compared with 02da825: 8a7e864 adds probe/attachment ownership, not pending-control synchronization.

## Source findings
- src/esp_rtl_sdr.cpp 424–444: pending controls and retune_busy use volatile, not an SMP synchronization contract.
- 2874–2876, 2889–2891 and 2825: value comparison then clear can erase a newly published request; equal-valued requests have no identity. EP0 exclusion does not serialize producers.
- 6597–6618: separate sideband flags and payload snapshots, followed by unconditional clears and timeout requeue. A producer between snapshot and clear can be lost. Gain/mode cancellation is also split across setters.
- 2821, 2862–2872 and 2887: bandwidth/gain cancellation by a retune needs revision ownership, not unconditional writes.
- 816–822: clear_profile_runtime_state clears multiple pending controls but not pending_rate_sps; stale-rate execution across lifecycle is a risk to verify with actual lifecycle regressions.
- 6806–6814 and 6873–6883: gain setters update apparent applied state after async acceptance; verify getter contracts and separate desired and actual hardware state before changing public semantics.

The first three are source-level defects with possible interleavings, not hardware observations. The remaining are integration investigation items.

## Candidate design and primary references
1. ESP-IDF 5.5 FreeRTOS SMP critical sections: https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32p4/api-reference/system/freertos_idf.html — portMUX_TYPE protects against both cores; keep lock scope limited to metadata, never USB or callbacks.
2. Linux USB host API: https://www.kernel.org/doc/html/latest/driver-api/usb/usb.html — URB ownership persists until completion; cancellation can race callback. Preserve existing natural drain and live-URB retirement invariants.
3. libusb async implementation, master (revision not pinned): https://github.com/libusb/libusb/blob/master/libusb/io.c — asynchronous cancel does not transfer ownership back immediately.

Individual atomics cannot make flag/payload or compare/clear one transaction. A single CAS on value does not solve repeated equal values. A queue for ordered commands is useful but unbounded backlog is inappropriate for latest-value scanner configuration; a length-one overwrite queue alone cannot coherently represent seven related fields. Task notifications are wakeups, not authoritative request storage. Reusing the API mutex risks holding it over callbacks or EP0; a dedicated short metadata lock is preferred, pending target lock-order review. Retain existing EP0 exclusion and USB event-pump constraints.

## Recommended contract
Fixed seven-slot latest-value mailbox with unique revision for each accepted publication and per-stream admission epoch. Begin captures coherent mask and immutable snapshot; finish retires only matching consumed revisions. Newer revisions remain pending. Terminal failure can consume the attempted revision; retry leaves it pending unless superseded. Explicit producer cancellation mask is needed for gain vs AUTO; rate/bandwidth/route interactions require a separate policy review. Never call USB under mailbox lock. Close invalidates admission, pending and tickets; lifecycle owner must separately stop/quiesce active USB before reopen. A stale completion must not publish applied state against a different epoch. Keep applied state and acquisition certainty distinct from accepted requests. No new public API at this milestone.

## Remaining work
Review remaining listed third-party drivers and repository documentation, actual callback and lifecycle paths, attach/stop/fault admission, target portMUX adapter, synchronous return semantics, applied metadata, and source-extracted harnesses. Do not mistake mailbox tests for production-driver regressions. No third-party code copied.

## Integrated design conclusion (milestone 5)
The earlier seven-slot prototype is superseded by an eight-slot mailbox
including PPM. R1-R9 design conclusions: generation-scoped admission;
monotonic revision ownership even for equal values; coherent snapshots;
single EP0 owner; revision-specific retirement/cancellation; explicit
desired versus applied/uncertain metadata; stop/fault/detach invalidation;
callback completion fence without lock-held callback; bounded compatible
sideband service on successful retunes. HF routing is captured separately
as a preference, not an asynchronous hardware command. See implementation
milestones for actual worker tests and unresolved hardware gates.
Additional primary references (moving source branches are not pinned):
ESP-IDF 5.5.4 USB Host API
https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32p4/api-reference/peripherals/usb_host.html
requires short nonblocking event callbacks and supports task-owned USB work.
librtlsdr source https://github.com/osmocom/rtl-sdr/blob/master/src/librtlsdr.c
offers synchronous configuration and asynchronous sample delivery; its API
alone is not evidence of cross-thread configuration atomicity.
Zephyr workqueue documentation https://docs.zephyrproject.org/latest/kernel/services/threads/workqueue.html
distinguishes queued, running and canceling work, supporting explicit ownership
rather than a single pending boolean. No third-party code copied; comparison
is scoped to documented ownership and API patterns, not a comprehensive
benchmark of every SDR stack. Host mocks do not prove target timing.


The [independent qualification record](P0_FINAL_QUALIFICATION.md) records the invalid-enum reproduction and final host concurrency evidence.
