# Scanner acquisition contract (experimental branch)

This contract is application-neutral. No digital voice decoder or scanner
dependency is introduced. All acquisition consumers must rebuild against
the same header: the existing acquisition API checks the exact struct size
and its extended callback payload is not a binary-stable wire format.
Legacy read/callback APIs and default retune policy are unchanged.

## Identity and boundaries

Enable acquisition before the first start and consume EVT_IQ_BLOCK_EX or
esp_rtl_sdr_read_ex. The existing receiver_id distinguishes handles and epoch
identifies any acquisition discontinuity. tuning_generation increments at
start, successful retune, and uncertain control; a certain sideband-only
epoch retains the generation. An application should compare both epoch and
generation and the expected normalized center_frequency_hz, rather than
infer tuning from gaps in block arrival. Queued old-generation data retains
its original metadata; discard it if awaiting another generation. Failed
configuration reports center_frequency_hz=0, not the requested target.

The guard is opt-in. Set settling_guard_us to an application-selected value
from 1 to 1000000 microseconds. Zero (default) means unknown. The nominal
programmed rate converts the guard into a rounded-up count of *observed*
complete IQ pairs. The count is restarted at every acquisition epoch,
including sideband controls. Whole original USB blocks intersecting the
guard are SETTLING, even if a later portion crosses the boundary. Only
whole blocks starting at or beyond it are GUARD_PASSED. Partial reads inherit
the original block classification. FIRST_GUARD_PASSED is once per consumer
per epoch; if the first eligible block is lost, the next delivered eligible
block is marked. A USB error or disconnect invalidates the guard for the
rest of the epoch; malformed alignment is rejected by existing safeguards.
The guard does not physically prove PLL lock, RF frequency or clean IQ.
It is a conservative software exclusion policy, not a measured settling
time. Select the guard only after conducted RF characterization. A scanner
must reset its decoder on discontinuities and reject errors/uncertain data.
Do not assume a guard of 8.5 ms is valid for other frequencies or tuners.

## Timing

esp_rtl_sdr_retune_timing_t is attached to the retune epoch, not to unrelated
sideband epochs. Fields are absolute monotonic host timestamps in microseconds:
apply_started_us, transfers_drained_us, tuner_done_us, frontend_done_us,
fifo_done_us, resume_requested_us, first_observed_us. A zero field denotes
unavailable. Tuner/frontend completion denotes return from the operation,
not necessarily success; check CONTROL_FAILED and center_frequency_hz.
combined_bandwidth identifies the path in which the tuner timestamp includes
frontend and bandwidth programming. resume_requested_us precedes submission,
not completion of every resubmission. first_observed_us is the first
structurally observed IQ block in that epoch, not RF time or first settled
block. The first guard-passed delivery is separately identifiable.
No API acceptance timestamp/request ID yet: callers should time their own
request and correlate by generation and center. Concurrent same-frequency
requests may coalesce; no per-request completion guarantee is introduced.

## Minimal consumer

    esp_rtl_sdr_acquisition_config_t acq;
    esp_rtl_sdr_acquisition_config_default(&acq);
    acq.enabled = true;
    acq.settling_guard_us = 10000; // lab example ONLY, not a validated default
    esp_rtl_sdr_configure_acquisition(handle, &acq);

    // After starting and requesting the next center, inspect each extended
    // block. Reset decoder on new epoch or reported loss.
    if (meta.tuning_generation > previous_generation &&
        meta.center_frequency_hz == expected_normalized_hz &&
        (meta.flags & ESP_RTL_SDR_ACQ_GUARD_PASSED) &&
        !(meta.flags & (ESP_RTL_SDR_ACQ_CONTROL_FAILED |
                        ESP_RTL_SDR_ACQ_USB_ERROR |
                        ESP_RTL_SDR_ACQ_DISCONNECTED))) {
        // Eligible under configured guard; NOT a physical RF validity proof.
    }

## Benchmark

The serial benchmark supports GUARD 10000 before RUN and emits BENCH PHASE
rows with structured timestamps plus guard_passed_us and generation on
BENCH HOP. The capture script accepts --guard; the summary includes guard
latency. Use GUARD 0 for baseline. Compare with the independently scored
conducted pilot. COM39 is still blocked by its expired_unreleased MCP
reservation; no physical tests are claimed. PLL-realized RF reporting,
request correlation, hardware settling validation, sustained 2.56/3.2 MS/s
and tuning optimization remain follow-on work.

## Validation checkpoint

Windows MSVC Debug host regression: 23/23 passed, including tuning generation, whole-block guard, per-consumer first guard delivery, failure/USB invalidation, and timestamp preservation. API docs check: 120 public symbols covered. ESP-IDF 5.5.4 ESP32-P4 benchmark firmware compiled and linked successfully (393136-byte app binary). Physical RF validation not performed.

## USB endpoint recovery boundary (P0)

After endpoint flush, retirement and clear succeed, metadata-enabled
streams require successful capture-derived FIFO reset before resubmission.
The new ESP_RTL_SDR_ACQ_RECOVERY flag identifies the first delivered block
of that epoch for each consumer. The tuning generation stays unchanged:
this is a transport discontinuity, not another successful RF tune. The
epoch changes, sample index restarts, unknown_gap_count is one, and the
consumer receives UNKNOWN_LOSS and USB_ERROR on its first delivery.
A configured settling guard is rearmed from zero; guard zero remains
unknown. Retune timing fields are zero because recovery is not a retune.
Consumers should reset decoders on epoch change or loss, reject the first
error-marked block and wait for a whole guard-passed block when required.
Old queued blocks keep their original epoch. If reset fails, configuration
was already uncertain, or detach occurs, no new valid stream is asserted;
the driver faults instead of resubmitting. Legacy untagged recovery does
not gain an extra FIFO reset. This is a software boundary, not measured RF
settling or evidence of physical sample continuity.
