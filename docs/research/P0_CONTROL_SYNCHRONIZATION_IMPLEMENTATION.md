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
