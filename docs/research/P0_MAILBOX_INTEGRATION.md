# P0 mailbox integration candidate — 2026-12-05

Branch feature/p0-mailbox-integration, based on 5e558ba62cfa8ccba0629263099815a71123f89d. Incorporated research commits 21e68cb, b9a204c and 80cab79685e03fdc8b7748a2797787f1660bf52d by cherry-pick into an isolated worktree. The original research and reliability branches are unchanged. No PR or merge into either branch, no device access. User requested another engineering improvement before further torture testing.

## Integration

All seven controls use the research mailbox. Preserve current atomic RF/rate scalars, synchronized metrics writes, and per-task callback registry for async retune/rate classification. Resolve overlapping CMake registrations and documentation, keep all prior tests. Correct the two extracted worker fixtures to use the current atomic RF/rate fields and metrics guard. No change to USB geometry, tuner register sequences, existing public ABI or dynamic allocation paths.

## Evidence

Full Windows host build/CTest 34/34 PASS, API documentation 126 symbols PASS, git diff --check PASS. Initial host build failed because the extracted retune and sideband fixtures lacked the newly integrated metrics guard and atomic fields; corrected fixtures, reran all suites. Fresh native ESP-IDF 5.5.4 ESP32-P4 p4_retune_benchmark build exit 0, 0x628d0 (403664 bytes), +3120 vs 5e558ba, 62% free. Existing Python interpreter/venv warning remains. No physical timing, CPU, stack, RF fidelity or hardware results for this candidate. No new dedicated torture campaign; existing regression suite includes the mailbox's seeded and threaded tests. Research sanitizer results refer to the research revision, not this combined candidate.

Logs saved in invocation directory F:/tmp/esp-rtl-sdr-p0-mailbox-integration: p0-integration-host-config.log, p0-integration-host-build-initial.log, p0-integration-host-build.log, p0-integration-host-tests.log, p0-integration-idf.log. Logs retained locally, not committed.

## Reproduce

Run from this isolated checkout using Visual Studio 2022:

```powershell
cmake -S tests/host -B build/host-vs -G "Visual Studio 17 2022" 2>&1 | Tee-Object p0-integration-host-config.log
cmake --build build/host-vs --config Debug --parallel 4 2>&1 | Tee-Object p0-integration-host-build.log
ctest --test-dir build/host-vs -C Debug --output-on-failure | Tee-Object p0-integration-host-tests.log
python tests/scripts/check_api_docs.py
git diff --check
```

Check each exit code before proceeding. In ESP-IDF 5.5.4 environment from repo root:

```powershell
idf.py -C examples/p4_retune_benchmark -B build/retune-554 -D IDF_TARGET=esp32p4 build 2>&1 | Tee-Object p0-integration-idf.log
```

Expected 34 passing tests and native binary. Do not flash until hardware owner explicitly integrates and authorizes.

## Remaining risks

Research implementation report records unresolved compound applied-state synchronization, mid-EP0 detach, stale completion/event ordering, fault/disconnect epoch invalidation, sideband starvation under continuous retunes, and limited whole-driver hardware path coverage. These have not been resolved by integration. Latest-value coalescing is intentional; successful queued acceptance is not proof of hardware application. Existing physical endurance evidence covers earlier revisions only. Retain P0 qualification gate and do not change production defaults. Independent review and focused fixes before hardware qualification; further endurance campaigns deferred per user direction.
