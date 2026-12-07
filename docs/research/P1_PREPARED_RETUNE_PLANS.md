# P1 prepared retune plans

Prepared plans are two handle-owned benchmark slots, not production scan-list objects. Each stores normalized RF, the derived tuner and IF frequencies and five encoded R82xx PLL bytes. The device attachment, mailbox epoch, non-frequency control revision, profile, sample rate, HF routing threshold and recovery count bind the slot to the configuration that prepared it. No USB transfer or caller-owned pointer is stored.

Only Blog V4/V4L with PROGRAM enabled and outside the measured-bandwidth sample-rate path can prepare. Preparation rejects a pending control, unstable route, active retune, recovery or uncertain configuration. Execution rechecks at admission and when consuming the tagged mailbox request. Stop/start, detach, reset, recovery, a changed non-frequency revision or changed route/rate invalidate use. Partially failed control makes configuration uncertain; it cannot be treated as a cache hit. Normal frequency publishes may supersede a tagged request under ordinary mailbox semantics. Success of a deferred publish is not hardware completion.

Only the stable calculation is reused. Ordering, tuner-shadow merging, lock read, frontend selection, FIFO reset, natural bulk drain and the metadata fence still follow live state. No prepared plan is a hardware script. Separate handles cannot share plans. A stale slot should be replaced explicitly, not retried blindly. `plan_hits` records reuse rather than inferred timing savings.

Host equivalence tests use the real tuning/adapter logic and compare prepared versus calculated writes; physical rebinding/route/recovery behavior is part of the separate qualification gate. The full option list and first A/B run are in the [implementation and handoff](P1_EP0_EXECUTION_IMPLEMENTATION.md).

The integrated Tab5 prepared run recorded `plan_hits=50/50`. Preparing the PLL bytes produced no measurable additional gain over PROGRAM alone in that pilot. See the [qualification report](P1_TAB5_QUALIFICATION_2026-12-06.md).
