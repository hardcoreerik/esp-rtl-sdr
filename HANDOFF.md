# P0 synchronization candidate - engineering handoff

Branch: research/p0-control-synchronization. Base: d68e127dcb828ad46fd2723daba8e4505d7c7d2c.
Use the exact candidate commit reported by git rev-parse HEAD, not the reliability branch.
Independent checkout: F:/tmp/esp-rtl-sdr-p0-chatgpt-20261205.
Read docs/research/P0_CONTROL_SYNCHRONIZATION_IMPLEMENTATION.md, milestone 5.

## Reproduce from repository root
Windows PowerShell, use unique log names:
    cmake -S tests/host -B build-p0-host
    cmake --build build-p0-host --config Debug -j2
    ctest --test-dir build-p0-host -C Debug --output-on-failure
WSL/Linux:
    cmake -S tests/host -B build-p0-linux -G Ninja -DCMAKE_CXX_FLAGS="-Wall -Wextra -Werror"
    cmake --build build-p0-linux -j2
    ctest --test-dir build-p0-linux --output-on-failure
    python3 tests/scripts/test_nooelec_runtime_trace.py
    python3 tests/scripts/test_check_api_docs.py
    bash tests/scripts/check_truth_hygiene.sh
    git diff --check
Save stdout/stderr to a unique log in the invocation directory. For Windows
CRLF shell scripts, run an LF copy in the same script directory.
Native: activate existing ESP-IDF 5.5.4 toolchain, then cd examples/p4_retune_benchmark
and run idf.py -B build-p0-chatgpt -DIDF_TARGET=esp32p4 build. Repeat with
6.1 in a separate build directory when that environment is usable. Do not flash
as part of software qualification.

## Gemini hardware acceptance
Only Gemini or the explicitly authorized hardware owner may flash/test.
Record exact commit, SDK version, board/dongle, serial port and geometry.
First repeat the prior baseline at 240 kS/s, 4x16 KiB, 10002 retunes; compare
first-IQ and drain latency, USB failures, gaps and configuration labels.
Then mixed live RF/rate/PPM/gain/AGC/bias/bandwidth requests, competing
publishers, repeated equal values, direct-route transitions, stop from another
task during completion (retry BUSY), fault/recovery, detach/reconnect, and
stale callbacks. Check that uncertain samples are not labeled valid.
Record counters, memory/stack, throughput and timing, and a sustained soak.
Never treat previous hardware evidence as this candidate's evidence.
Do not merge or release until maintainer reviews the results.

## Limits
35/35 host CTest on Windows/Linux, 1M stress, trace and API/hygiene pass,
5.5.4 native build pass. 6.1 blocked by installed Python environment;
physical verification not run. No claim of total ordering across unrelated
callbacks, physical RF readback, or bounded latency during permanent faults.

## Gemini qualification assignment, December 5, 2026 (Pacific)

Firmware source commit **bac26faf9d725e258106c9e5671afd5b4da7bd41**, branch research/p0-control-synchronization. The acceptance image was built with ESP-IDF 5.5.4. In an activated ESP-IDF PowerShell, create a fresh detached worktree. This revision needs a USB Serial/JTAG primary console override so the Tab5 accepts `RUN` over USB.

    git worktree add --detach ../esp-rtl-sdr-bac26fa bac26faf9d725e258106c9e5671afd5b4da7bd41
    cd ../esp-rtl-sdr-bac26fa/examples/p4_retune_benchmark
    git rev-parse HEAD
    Set-Content -Encoding ascii sdkconfig.tab5-console.defaults 'CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y'
    idf.py -B build-final-bac26fa -DIDF_TARGET=esp32p4 '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.tab5-console.defaults' build
    Select-String '^CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y$' build-final-bac26fa/sdkconfig

Use the hardware acceptance matrix above. Keep physical bias disabled. Save the full timestamped serial transcript, startup firmware identity and SHA-256 of the image flashed, board, port, dongle, transfer geometry, seed or command sequence, duration and counters. Record which controls actually have serial coverage. Return the log paths and call out every skipped case. The baseline, mixed-control, lifecycle and soak gates are open until evidence for this firmware is reviewed.
