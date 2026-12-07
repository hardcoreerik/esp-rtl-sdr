# P1 EP0 optimization (experimental; qualified integrated revision)

The production default is unchanged: synchronous USB control, no P1 tracing, natural bulk drain. The retune benchmark builds P1 in by default, but starts in SYNC mode. The opt-in PROGRAM mode dispatches eligible capture-derived groups on the USB client task, after the client event handler returns. This changes the scheduling handoff, not the intended wire sequence or acquisition contract.

- [Research and source references](research/P1_EP0_EXECUTION_RESEARCH.md)
- [Implementation, evidence and hardware handoff](research/P1_EP0_EXECUTION_IMPLEMENTATION.md)
- [Prepared plan scope and invalidation](research/P1_PREPARED_RETUNE_PLANS.md)
- [Benchmark commands](../examples/p4_retune_benchmark/README.md#p1-executor-comparison)

The old GPIO reuse experiment was not ported. No speculative endpoint cancellation, contiguous register packing, calibration bypass or write-elision experiment is enabled.

Integrated revision `8f7f376262a43ce0c4c76209c1eb8fca2c313cf4` was qualified on a Tab5 with an RTL-SDR Blog V4L and conducted RF witness. In paired headless `4x4096` runs, `PROGRAM` reduced median `metadata_us` by `0.948 ms` and same-block `guarded_rf_us` by `0.873 ms` versus `SYNC`; prepared plans were neutral within boot jitter. In a full OrcSDR 40-call scan, identified catches were equal (`11/40` each), with zero USB errors or ring drops. The secondary PROGRAM mix/real-capture/silent-false-lock sweep was not run. These results are bounded to the tested setup and do not establish general RF or scanner-catch improvements.

See the [P1 Tab5 qualification report](research/P1_TAB5_QUALIFICATION_2026-12-06.md) for exact revisions, hashes, controls, measurements and limits, and the [scanner call review](research/P1_SCANNER_CALL_REVIEW.md) for the full-firmware catch interpretation.
