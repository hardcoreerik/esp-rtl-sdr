# P1 EP0 optimization (experimental)

The production default is unchanged: synchronous USB control, no P1 tracing, natural bulk drain. The retune benchmark builds P1 in by default, but starts in SYNC mode. The opt-in PROGRAM mode dispatches eligible capture-derived groups on the USB client task, after the client event handler returns. This changes the scheduling handoff, not the intended wire sequence or acquisition contract.

- [Research and source references](research/P1_EP0_EXECUTION_RESEARCH.md)
- [Implementation, evidence and hardware handoff](research/P1_EP0_EXECUTION_IMPLEMENTATION.md)
- [Prepared plan scope and invalidation](research/P1_PREPARED_RETUNE_PLANS.md)
- [Benchmark commands](../examples/p4_retune_benchmark/README.md#p1-executor-comparison)

The old GPIO reuse experiment was not ported. No speculative endpoint cancellation, contiguous register packing, calibration bypass or write-elision experiment is enabled. This branch has no measured RF or device latency improvement.
