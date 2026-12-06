# P0 control synchronization qualification

Firmware candidate `bac26faf9d725e258106c9e5671afd5b4da7bd41` on `research/p0-control-synchronization`. Integration is pending physical qualification by Gemini.

## Engineering findings

The revision check in Mailbox::finish preserves a newer request even when its numeric value matches the captured value. Epoch and ticket checks reject completions from a replaced stream. Counter exhaustion closes admission. USB retirement has a separate lifetime. The worker's retune completion fence extends through its event pair. Unrelated callback classes can overlap. Raw IQ reads cannot convey per-block configuration certainty. Use the acquisition metadata path where that distinction matters.

The original implementation history and red/green worker evidence are in P0_CONTROL_SYNCHRONIZATION_IMPLEMENTATION.md. The reliability branch at 5e558ba has two commits outside the common history, 765afc5 (callback admission) and 5e558ba (metrics). P0 reconciled both in d68e127. The callback registry and metrics guard headers match the reliability tip. Harness differences accommodate an unused mock and an atomic preferred rate. No branch merge was performed.

Independent UBSan reproduction at 7c096ce: the invalid delivery mode test passes the integer representation 99. Reading it as an enum in esp_rtl_sdr_config_validate triggered undefined behavior. The correction validates the underlying unsigned representation before reading either delivery mode or stream preset. It preserves the C ABI and the invalid-argument return. The existing failing regression passes with sanitizer recovery disabled.

## Software evidence on NEWCOREPC

| Gate | Result |
|---|---|
| Windows Debug CTest | 35/35 |
| WSL GCC 13.3, -Wall -Wextra -Werror | 35/35, 1.24 s |
| Combined ASan and UBSan | 35/35, 3.86 s |
| TSan | 35/35, 11.66 s with setarch x86_64 -R. Default randomized layout previously produced startup failures. |
| Randomized model | Seeds 0x504f2027, 0x504f2028, 0x504f2029 each ran 1,000,000 operations, with 47,061, 46,840 and 46,936 generation changes respectively. Zero invariant violations. |
| Concurrent publishers | 160,000 publications across eight kinds, all eight final values preserved |
| Nooelec runtime trace and API check | 37,930 checks passed and 126 public symbols checked |
| ESP-IDF 5.5.4 | ESP32-P4 linked with GCC 14.2.0. Image 407,248 bytes, 61% application partition free. SDK reports v5.5.4-dirty with tracked change components/esp_driver_sdio/src/sdio_slave.c. |
| Physical hardware | Awaiting final-candidate transcripts. No new RF, throughput, latency, power, or soak measurement. |

## Reproduction and hardware handoff

Evidence directory: `F:/tmp/esp-rtl-sdr-p0-independent-0644`. Windows verbose results are in p0-extended-win-*.log. The Linux baseline/red run is p0-linux-all-*.log and final results are in p0-final-linux-*.log. Final native 5.5.4 build is build-final-bac26fa. Image SHA-256 is E0A81E424FDCDA30F370A97096ED1655F857BE1D801F38C0511F1BA1D94AEEF9.

From an isolated checkout of the firmware commit:

    cmake -S tests/host -B win
    cmake --build win --config Debug
    ctest --test-dir win -C Debug -V

On Linux use a fresh build directory per flag set. Set both CMAKE_C_FLAGS and CMAKE_CXX_FLAGS to `-Wall -Wextra -Werror`. For sanitizers append `-fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie` or replace address,undefined with thread, and set CMAKE_EXE_LINKER_FLAGS=-no-pie. Build and run CTest with UBSAN_OPTIONS=halt_on_error=1 for ASan/UBSan or prefix CTest with `setarch x86_64 -R` for TSan. Run python3 tests/scripts/test_nooelec_runtime_trace.py and python3 tests/scripts/check_api_docs.py.

In an activated SDK shell run `idf.py -C examples/p4_retune_benchmark -B build-final-bac26fa -DIDF_TARGET=esp32p4 build`. See HANDOFF.md for Gemini's physical matrix. Benchmark RUN is synchronous and covers the two-frequency baseline. Its serial parser does not expose the full mixed-control matrix. Keep this gate open until an instrumented harness and hardware transcripts cover it. Preserve the previously measured baseline separately. After evidence review, seek maintainer approval for integration. Performance optimization remains a separate effort.

## Native 6.1 result

ESP-IDF v6.1 and GCC 15.2.0 compiled and linked the benchmark, exit 0. The image is 388,288 bytes with 63% app partition free. See p0-idf61-ready-*.log and build-final-idf61. The SDK printed a legacy I2C deprecation diagnostic during board dependency compilation. Both preinstalled 6.1-family venvs returned exit 103 because their base interpreters were under an inaccessible user profile. Recovery used the existing shared Python 3.11.2 to create a project-local venv:

    C:\Espressif\tools\idf-python\3.11.2\python.exe -m venv .qual-idf61
    .qual-idf61\Scripts\python.exe -m pip install -c C:\Espressif\espidf.constraints.v6.1.txt -r C:\Espressif\v6.1\esp-idf\tools\requirements\requirements.core.txt
    set IDF_TOOLS_PATH=C:\Espressif
    set IDF_PYTHON_ENV_PATH=%CD%\.qual-idf61
    set PATH=%IDF_PYTHON_ENV_PATH%\Scripts;%PATH%
    call C:\Espressif\v6.1\esp-idf\export.bat
    idf.py -C examples/p4_retune_benchmark -B build-final-idf61 -DIDF_TARGET=esp32p4 build

Truth hygiene passed at version 0.9.6. Gitleaks 8.30.1 passed the firmware revision. The 5.5.4 SDK base commit is 735507283d5b2f9fb363a1901172dbd9e847945d. The physical test owner should use the 5.5.4 image for the baseline comparison. Integration requires final device evidence and maintainer approval.
