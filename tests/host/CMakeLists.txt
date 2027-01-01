# Standalone host unit tests (no ESP-IDF).
cmake_minimum_required(VERSION 3.16)
project(esp_rtl_sdr_host_tests LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(esp_rtl_sdr_host_tests
    test_policy.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/esp_rtl_sdr_policy.cpp
)

add_executable(esp_rtl_sdr_profile_tests
    test_profiles.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/esp_rtl_sdr_policy.cpp
)

add_executable(esp_rtl_sdr_multi_tests
    test_multi_device.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/esp_rtl_sdr_policy.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/esp_rtl_sdr_multi.cpp
)

add_executable(esp_rtl_sdr_band_tests
    test_r820t2_band.cpp
)

target_include_directories(esp_rtl_sdr_band_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../private
)

add_executable(esp_rtl_sdr_v4_band_tests
    test_v4_band.cpp
)

target_include_directories(esp_rtl_sdr_v4_band_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../private
)

add_executable(esp_rtl_sdr_usb_guard_tests
    test_usb_guard.cpp
)

target_include_directories(esp_rtl_sdr_usb_guard_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../private
)

target_include_directories(esp_rtl_sdr_host_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../private
    ${CMAKE_CURRENT_SOURCE_DIR}/../../examples/p4_serial_smoke/main
)

target_include_directories(esp_rtl_sdr_profile_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../private
)

target_include_directories(esp_rtl_sdr_multi_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../private
)

if(MSVC)
  target_compile_options(esp_rtl_sdr_host_tests PRIVATE /W4)
  target_compile_options(esp_rtl_sdr_profile_tests PRIVATE /W4)
  target_compile_options(esp_rtl_sdr_multi_tests PRIVATE /W4)
  target_compile_options(esp_rtl_sdr_usb_guard_tests PRIVATE /W4)
  target_compile_options(esp_rtl_sdr_v4_band_tests PRIVATE /W4)
  target_compile_options(esp_rtl_sdr_band_tests PRIVATE /W4)
else()
  target_compile_options(esp_rtl_sdr_host_tests PRIVATE -Wall -Wextra)
  target_compile_options(esp_rtl_sdr_profile_tests PRIVATE -Wall -Wextra)
  target_compile_options(esp_rtl_sdr_multi_tests PRIVATE -Wall -Wextra)
  target_compile_options(esp_rtl_sdr_usb_guard_tests PRIVATE -Wall -Wextra)
  target_compile_options(esp_rtl_sdr_v4_band_tests PRIVATE -Wall -Wextra)
  target_compile_options(esp_rtl_sdr_band_tests PRIVATE -Wall -Wextra)
endif()

enable_testing()
add_test(NAME policy COMMAND esp_rtl_sdr_host_tests)
add_test(NAME profiles COMMAND esp_rtl_sdr_profile_tests)
add_test(NAME multi_device COMMAND esp_rtl_sdr_multi_tests)
add_test(NAME usb_guard COMMAND esp_rtl_sdr_usb_guard_tests)
add_test(NAME v4_band COMMAND esp_rtl_sdr_v4_band_tests)
add_test(NAME r820t2_band COMMAND esp_rtl_sdr_band_tests)

add_executable(esp_rtl_sdr_usb_shutdown_tests test_usb_shutdown.cpp)
target_include_directories(esp_rtl_sdr_usb_shutdown_tests PRIVATE stubs ../../private)
add_test(NAME usb_shutdown COMMAND esp_rtl_sdr_usb_shutdown_tests)

add_executable(esp_rtl_sdr_pull_alloc_tests test_pull_alloc.cpp)
target_include_directories(esp_rtl_sdr_pull_alloc_tests PRIVATE ../../private)
add_test(NAME pull_alloc COMMAND esp_rtl_sdr_pull_alloc_tests)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ../../src/esp_rtl_sdr.cpp ../scripts/generate_lifecycle_test.py)
execute_process(
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_lifecycle_test.py
            ${CMAKE_CURRENT_BINARY_DIR}/test_actual_session.cpp
    RESULT_VARIABLE lifecycle_generator_result
)
if(NOT lifecycle_generator_result EQUAL 0)
    message(FATAL_ERROR "Could not generate lifecycle host tests")
endif()
add_executable(esp_rtl_sdr_actual_session_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_session.cpp)
target_include_directories(esp_rtl_sdr_actual_session_tests PRIVATE stubs ../../private)
add_test(NAME actual_session COMMAND esp_rtl_sdr_actual_session_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ../../examples/p4_serial_smoke/main/main.cpp)
foreach(board TAB5 GENERIC UNKNOWN)
    add_executable(esp_rtl_sdr_smoke_${board}_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_smoke.cpp)
    target_compile_definitions(esp_rtl_sdr_smoke_${board}_tests PRIVATE CONFIG_ESP_RTL_SDR_SMOKE_BOARD_${board}=1)
    add_test(NAME smoke_${board} COMMAND esp_rtl_sdr_smoke_${board}_tests)
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS uninstall_harness.cpp.in)
add_executable(esp_rtl_sdr_actual_uninstall_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_uninstall.cpp)
target_include_directories(esp_rtl_sdr_actual_uninstall_tests PRIVATE stubs ../../private)
add_test(NAME actual_uninstall COMMAND esp_rtl_sdr_actual_uninstall_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS start_alloc_harness.cpp.in)
add_executable(esp_rtl_sdr_actual_start_alloc_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_start_alloc.cpp ../../src/esp_rtl_sdr_policy.cpp)
target_include_directories(esp_rtl_sdr_actual_start_alloc_tests PRIVATE stubs ../../include ../../private)
add_test(NAME actual_start_alloc COMMAND esp_rtl_sdr_actual_start_alloc_tests)

add_executable(esp_rtl_sdr_acquisition_tests test_acquisition.cpp)
target_include_directories(esp_rtl_sdr_acquisition_tests PRIVATE stubs ../../include ../../private)
add_test(NAME acquisition COMMAND esp_rtl_sdr_acquisition_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS bulk_pool_harness.cpp.in)
add_executable(esp_rtl_sdr_actual_bulk_pool_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_bulk_pool.cpp)
target_include_directories(esp_rtl_sdr_actual_bulk_pool_tests PRIVATE stubs)
add_test(NAME actual_bulk_pool COMMAND esp_rtl_sdr_actual_bulk_pool_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS read_timeout_harness.cpp.in)
add_executable(esp_rtl_sdr_actual_read_timeout_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_read_timeout.cpp)
target_include_directories(esp_rtl_sdr_actual_read_timeout_tests PRIVATE stubs)
add_test(NAME actual_read_timeout COMMAND esp_rtl_sdr_actual_read_timeout_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS acquisition_io_harness.cpp.in)
add_executable(esp_rtl_sdr_acquisition_io_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_acquisition_io.cpp ../../src/esp_rtl_sdr_policy.cpp)
target_include_directories(esp_rtl_sdr_acquisition_io_tests PRIVATE stubs ../../include ../../private)
add_test(NAME acquisition_io COMMAND esp_rtl_sdr_acquisition_io_tests)

find_package(Threads REQUIRED)
target_link_libraries(esp_rtl_sdr_acquisition_io_tests PRIVATE Threads::Threads)
add_executable(esp_rtl_sdr_acquisition_c_tests test_acquisition_c.c ../../src/esp_rtl_sdr_policy.cpp)
target_include_directories(esp_rtl_sdr_acquisition_c_tests PRIVATE stubs ../../include ../../private)
add_test(NAME acquisition_c COMMAND esp_rtl_sdr_acquisition_c_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS recovery_harness.cpp.in)
add_executable(esp_rtl_sdr_recovery_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_recovery.cpp)
target_include_directories(esp_rtl_sdr_recovery_tests PRIVATE stubs ../../include ../../private)
add_test(NAME recovery COMMAND esp_rtl_sdr_recovery_tests)
add_executable(esp_rtl_sdr_acquisition_benchmark benchmark_acquisition.cpp)
target_include_directories(esp_rtl_sdr_acquisition_benchmark PRIVATE stubs ../../include ../../private)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS fifo_harness.cpp.in)
add_executable(esp_rtl_sdr_fifo_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_fifo.cpp)
target_include_directories(esp_rtl_sdr_fifo_tests PRIVATE stubs ../../include ../../private)
add_test(NAME acquisition_fifo COMMAND esp_rtl_sdr_fifo_tests)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS start_disconnect_harness.cpp.in ../scripts/generate_start_disconnect_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_start_disconnect_test.py
    ${CMAKE_CURRENT_BINARY_DIR}/test_actual_start_disconnect.cpp
    RESULT_VARIABLE start_disconnect_generator_result)
if(NOT start_disconnect_generator_result EQUAL 0)
    message(FATAL_ERROR "Could not generate start/disconnect regression")
endif()
add_executable(esp_rtl_sdr_start_disconnect_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_start_disconnect.cpp)
target_include_directories(esp_rtl_sdr_start_disconnect_tests PRIVATE stubs ../../include ../../private)
target_link_libraries(esp_rtl_sdr_start_disconnect_tests PRIVATE Threads::Threads)
add_test(NAME start_disconnect COMMAND esp_rtl_sdr_start_disconnect_tests)

add_executable(esp_rtl_sdr_retune_tone_tests test_retune_tone.c)
if(NOT MSVC)
  target_link_libraries(esp_rtl_sdr_retune_tone_tests PRIVATE m)
endif()
add_test(NAME retune_tone COMMAND esp_rtl_sdr_retune_tone_tests)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS retune_drain_harness.cpp.in ../scripts/generate_retune_drain_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_retune_drain_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_retune_drain.cpp RESULT_VARIABLE retune_drain_generator_result)
if(NOT retune_drain_generator_result EQUAL 0)
  message(FATAL_ERROR "Could not generate retune drain regression")
endif()
add_executable(esp_rtl_sdr_retune_drain_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_retune_drain.cpp)
add_test(NAME retune_drain COMMAND esp_rtl_sdr_retune_drain_tests)
add_test(NAME retune_summary COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_summarize_retune.py)
target_include_directories(esp_rtl_sdr_retune_drain_tests PRIVATE stubs ../../include ../../private)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS bulk_ownership_harness.cpp.in ../scripts/generate_bulk_ownership_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_bulk_ownership_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_bulk_ownership.cpp RESULT_VARIABLE bulk_ownership_result)
if(NOT bulk_ownership_result EQUAL 0)
  message(FATAL_ERROR "Could not generate bulk ownership regression")
endif()
add_executable(esp_rtl_sdr_bulk_ownership_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_bulk_ownership.cpp)
target_include_directories(esp_rtl_sdr_bulk_ownership_tests PRIVATE stubs ../../include ../../private)
add_test(NAME bulk_ownership COMMAND esp_rtl_sdr_bulk_ownership_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS stop_reset_harness.cpp.in ../scripts/generate_stop_reset_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_stop_reset_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_stop_reset.cpp RESULT_VARIABLE stop_reset_result)
if(NOT stop_reset_result EQUAL 0)
  message(FATAL_ERROR "Could not generate stop/reset regression")
endif()
add_executable(esp_rtl_sdr_stop_reset_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_stop_reset.cpp)
target_include_directories(esp_rtl_sdr_stop_reset_tests PRIVATE stubs ../../include ../../private)
target_link_libraries(esp_rtl_sdr_stop_reset_tests PRIVATE Threads::Threads)
add_test(NAME stop_reset COMMAND esp_rtl_sdr_stop_reset_tests)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS control_close_harness.cpp.in ../scripts/generate_control_close_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_control_close_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_control_close.cpp RESULT_VARIABLE control_close_result)
if(NOT control_close_result EQUAL 0)
  message(FATAL_ERROR "Could not generate control close regression")
endif()
add_executable(esp_rtl_sdr_control_close_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_control_close.cpp)
target_include_directories(esp_rtl_sdr_control_close_tests PRIVATE stubs ../../include)
add_test(NAME control_close COMMAND esp_rtl_sdr_control_close_tests)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS progress_harness.cpp.in ../scripts/generate_progress_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_progress_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_progress.cpp RESULT_VARIABLE progress_result)
if(NOT progress_result EQUAL 0)
  message(FATAL_ERROR "Could not generate watchdog regression")
endif()
add_executable(esp_rtl_sdr_progress_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_progress.cpp ../../src/esp_rtl_sdr_policy.cpp)
target_include_directories(esp_rtl_sdr_progress_tests PRIVATE stubs ../../include ../../private)
add_test(NAME progress COMMAND esp_rtl_sdr_progress_tests)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS probe_attachment_harness.cpp.in ../scripts/generate_probe_attachment_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_probe_attachment_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_probe_attachment.cpp RESULT_VARIABLE probe_attachment_result)
if(NOT probe_attachment_result EQUAL 0)
  message(FATAL_ERROR "Could not generate probe attachment regression")
endif()
add_executable(esp_rtl_sdr_probe_attachment_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_probe_attachment.cpp)
target_include_directories(esp_rtl_sdr_probe_attachment_tests PRIVATE stubs ../../include ../../private)
add_test(NAME probe_attachment COMMAND esp_rtl_sdr_probe_attachment_tests)

add_executable(esp_rtl_sdr_control_mailbox_tests test_control_mailbox.cpp)
target_include_directories(esp_rtl_sdr_control_mailbox_tests PRIVATE ../../private)
target_link_libraries(esp_rtl_sdr_control_mailbox_tests PRIVATE Threads::Threads)
add_test(NAME control_mailbox COMMAND esp_rtl_sdr_control_mailbox_tests)

add_executable(esp_rtl_sdr_retune_mailbox_tests test_retune_mailbox.cpp)
target_include_directories(esp_rtl_sdr_retune_mailbox_tests PRIVATE control_stubs ../../private)
target_link_libraries(esp_rtl_sdr_retune_mailbox_tests PRIVATE Threads::Threads)
add_test(NAME retune_mailbox COMMAND esp_rtl_sdr_retune_mailbox_tests)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS retune_worker_harness.cpp.in ../scripts/generate_retune_worker_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_retune_worker_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_retune_worker.cpp RESULT_VARIABLE retune_worker_result)
if(NOT retune_worker_result EQUAL 0)
  message(FATAL_ERROR "Could not generate retune worker regression")
endif()
add_executable(esp_rtl_sdr_retune_worker_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_retune_worker.cpp)
target_include_directories(esp_rtl_sdr_retune_worker_tests PRIVATE ../../private)
target_link_libraries(esp_rtl_sdr_retune_worker_tests PRIVATE Threads::Threads)
add_test(NAME retune_worker COMMAND esp_rtl_sdr_retune_worker_tests)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS sideband_worker_harness.cpp.in ../scripts/generate_sideband_worker_test.py ../../private/rtl_control_mailbox.hpp)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_sideband_worker_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_sideband_worker.cpp RESULT_VARIABLE sideband_worker_result)
if(NOT sideband_worker_result EQUAL 0)
  message(FATAL_ERROR "Could not generate sideband/stop worker regression")
endif()
add_executable(esp_rtl_sdr_sideband_worker_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_sideband_worker.cpp)
target_include_directories(esp_rtl_sdr_sideband_worker_tests PRIVATE ../../private)
target_link_libraries(esp_rtl_sdr_sideband_worker_tests PRIVATE Threads::Threads)
add_test(NAME sideband_worker COMMAND esp_rtl_sdr_sideband_worker_tests)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS callback_ownership_harness.cpp.in ../scripts/generate_callback_ownership_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_callback_ownership_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_callback_ownership.cpp RESULT_VARIABLE callback_ownership_result)
if(NOT callback_ownership_result EQUAL 0)
  message(FATAL_ERROR "Could not generate callback ownership regression")
endif()
find_package(Threads REQUIRED)
add_executable(esp_rtl_sdr_callback_ownership_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_callback_ownership.cpp)
target_include_directories(esp_rtl_sdr_callback_ownership_tests PRIVATE stubs ../../include ../../private)
target_link_libraries(esp_rtl_sdr_callback_ownership_tests PRIVATE Threads::Threads)
add_test(NAME callback_ownership COMMAND esp_rtl_sdr_callback_ownership_tests)
set_tests_properties(callback_ownership PROPERTIES TIMEOUT 15)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS metrics_snapshot_harness.cpp.in ../scripts/generate_metrics_snapshot_test.py)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_metrics_snapshot_test.py ${CMAKE_CURRENT_BINARY_DIR}/test_actual_metrics_snapshot.cpp RESULT_VARIABLE metrics_snapshot_result)
if(NOT metrics_snapshot_result EQUAL 0)
  message(FATAL_ERROR "Could not generate metrics snapshot regression")
endif()
add_executable(esp_rtl_sdr_metrics_snapshot_tests ${CMAKE_CURRENT_BINARY_DIR}/test_actual_metrics_snapshot.cpp)
target_include_directories(esp_rtl_sdr_metrics_snapshot_tests PRIVATE stubs ../../include ../../private)
target_link_libraries(esp_rtl_sdr_metrics_snapshot_tests PRIVATE Threads::Threads)
add_test(NAME metrics_snapshot COMMAND esp_rtl_sdr_metrics_snapshot_tests)
set_tests_properties(metrics_snapshot PROPERTIES TIMEOUT 15)

add_executable(esp_rtl_sdr_control_lifecycle_stress_tests test_control_lifecycle_stress.cpp)
target_include_directories(esp_rtl_sdr_control_lifecycle_stress_tests PRIVATE ../../private)
target_link_libraries(esp_rtl_sdr_control_lifecycle_stress_tests PRIVATE Threads::Threads)
add_test(NAME control_lifecycle_stress COMMAND esp_rtl_sdr_control_lifecycle_stress_tests)
set_tests_properties(control_lifecycle_stress PROPERTIES TIMEOUT 60)
target_link_libraries(esp_rtl_sdr_actual_uninstall_tests PRIVATE Threads::Threads)
target_link_libraries(esp_rtl_sdr_probe_attachment_tests PRIVATE Threads::Threads)
target_link_libraries(esp_rtl_sdr_retune_drain_tests PRIVATE Threads::Threads)

add_executable(ep0_trace_test test_ep0_trace.cpp)
add_test(NAME ep0_trace COMMAND ep0_trace_test)
add_executable(ep0_program_test test_ep0_program.cpp)
add_test(NAME ep0_program COMMAND ep0_program_test)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ep0_equivalence.cpp.in ../scripts/generate_ep0_equivalence.py ../../src/esp_rtl_sdr.cpp)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_ep0_equivalence.py
    ${CMAKE_CURRENT_BINARY_DIR}/ep0_equivalence.cpp COMMAND_ERROR_IS_FATAL ANY)
add_executable(ep0_equivalence_test ${CMAKE_CURRENT_BINARY_DIR}/ep0_equivalence.cpp ../../src/esp_rtl_sdr_policy.cpp)
target_include_directories(ep0_equivalence_test PRIVATE stubs ../../include ../../private)
add_test(NAME ep0_equivalence COMMAND ep0_equivalence_test)
