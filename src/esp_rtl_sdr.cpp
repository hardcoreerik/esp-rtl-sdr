/*
 * esp_rtl_sdr — streaming implementation (v0.7)
 *
 * Clean-room USB Host client: multi-URB bulk IQ, dual-core delivery ring,
 * measured EP0 tables, continuous rates, need/health/passport. Not a librtlsdr port.
 *
 * Core 0: USB host lib + client/owner (events, EP0, URB submit/resubmit)
 * Core 1: IQ delivery task posts EVT_IQ_BLOCK (keep callback light!)
 * App should run demod/play at high prio on core 1 and graphics at low prio.
 */

#include "esp_rtl_sdr.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <iterator>
#include <new>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_host.h"

#if CONFIG_ESP_RTL_SDR_P1
#include "rtl_ep0_trace.hpp"
#include "rtl_ep0_program.hpp"
#include "esp_rtl_sdr_p1.h"
#endif
#include "rtl_profile.hpp"
#include "rtl_progress.hpp"
#include "rtl_metrics_guard.hpp"
#include "rtl_control_mailbox.hpp"
#include "rtl_control_idf_lock.hpp"
#include "rtl_probe_attachment.hpp"
#include "rtl_tuner.hpp"
#include "e4000.hpp"
#include "transfers_blog_v3.hpp"
#include "transfers_blog_v4.hpp"
#include "measured_gain_bias_v4.hpp"
#include "measured_v4l_frontend.hpp"
#include "measured_tuner_bandwidth.hpp"
#include "gain_r820t2.hpp"
#include "r820t2_band.hpp"
#include "rtl_usb_guard.hpp"
#include "rtl_usb_shutdown.hpp"
#include "rtl_pull_alloc.hpp"
#include "rtl_acquisition.hpp"
#include "reentrancy.hpp"
#include "resampler_ratio.hpp"
#include "rtl_multi.hpp"

static const char *TAG = "esp_rtl_sdr";

#define RTL_LOGI(h, fmt, ...)                                                                      \
    ESP_LOGI(TAG, "[%s] " fmt, (h) != nullptr ? (h)->log_id : "RTL?", ##__VA_ARGS__)
#define RTL_LOGW(h, fmt, ...)                                                                      \
    ESP_LOGW(TAG, "[%s] " fmt, (h) != nullptr ? (h)->log_id : "RTL?", ##__VA_ARGS__)
#define RTL_LOGE(h, fmt, ...)                                                                      \
    ESP_LOGE(TAG, "[%s] " fmt, (h) != nullptr ? (h)->log_id : "RTL?", ##__VA_ARGS__)
#define RTL_LOGD(h, fmt, ...)                                      \
    ESP_LOGD(TAG, "[%s] " fmt, (h) != nullptr ? (h)->log_id : "RTL?", ##__VA_ARGS__)

static constexpr uint32_t kHandleMagic = 0x52345634u;
static constexpr TickType_t kQueryLockTicks = pdMS_TO_TICKS(50);
static constexpr TickType_t kApiLockTicks = portMAX_DELAY;
static constexpr TickType_t kUninstallLockTicks = pdMS_TO_TICKS(2000);
static constexpr size_t kCtrlXferBytes = 64 + sizeof(usb_setup_packet_t);
/* Named runtime constants — see docs/RUNTIME_CONSTANTS.md (not Kconfig yet). */
static constexpr size_t kRingDepth = 6;       /* IQ free/filled queue depth */
static constexpr int kUsbCore = 0;            /* default USB owner core (P4) */
static constexpr int kDeliveryCore = portNUM_PROCESSORS > 1 ? 1 : 0;       /* IQ event delivery core */
static constexpr UBaseType_t kUsbPrio = 20;
static constexpr UBaseType_t kClientPrio = 19;
/* Delivery only posts IQ; app audio task should be >= this and graphics much lower. */
static constexpr UBaseType_t kDeliveryPrio = 18;
static constexpr size_t kProbeQueueDepth = 8;

static constexpr uint16_t kVid = ESP_RTL_SDR_USB_VID;
static constexpr uint16_t kPid = ESP_RTL_SDR_USB_PID;

/* -------------------------------------------------------------------------- */
/* USB enumeration fault guard                                                */
/* -------------------------------------------------------------------------- */
/*
 * Some 0bda:2838 sticks — observed on an RTL-SDR Blog "V3c" unit that reports
 * the bare factory "RTL2838UHIDIR" descriptor instead of Blog-branded
 * strings — can STALL EP0 during ESP-IDF's OWN enumeration (enum.c), before
 * this component's client_event_cb ever receives NEW_DEV. That STALL has
 * been observed to trip stock ESP-IDF 5.5.4 usb_host's internal
 * "assert(dev_obj->dynamic.num_ctrl_xfers_inflight == 0)" in usbh_dev_close,
 * which aborts the whole chip. This driver cannot catch or repair that abort
 * (it happens entirely inside ESP-IDF, before our code runs) — the only
 * available mitigation is to stop retrying usb_host_install after a handful
 * of consecutive enumeration-time panics, so an incompatible stick degrades
 * to "USB disabled this session" instead of an infinite reboot loop.
 *
 * RTC_NOINIT_ATTR survives any reset (including the panic/abort above) but
 * is re-initialized (undefined contents) after a real power-on, so kMagic
 * doubles as a "was this ever initialized since power-on" guard.
 */
static constexpr uint32_t kUsbFaultGuardMagic = 0x46475542u; /* "FGUB" */
static constexpr uint32_t kUsbFaultGuardPanicThreshold = 3;

struct UsbFaultGuardState {
    uint32_t magic;
    uint32_t panic_count;
    /* Set just before usb_host_install(); cleared once we know enumeration
     * of at least one device succeeded (NEW_DEV delivered) or the
     * post-install settle window elapsed with nothing attached. Read at the
     * next boot — see usb_fault_guard_boot_check(). */
    bool pending_risk;
};

/* Only magic/panic_count/pending_risk may live in RTC_NOINIT. esp_timer
 * handles and this-boot flags are process-lifetime state: retaining a timer
 * handle across reboot made fault_guard_reset() call esp_timer_stop/delete
 * on a stale pointer (MTVAL ~0xe127....), which is the recurring first-boot
 * Load access fault after clearing the fault guard once. */
RTC_NOINIT_ATTR static UsbFaultGuardState s_usb_fault_guard;
static_assert(sizeof(UsbFaultGuardState) == 12,
              "fault guard RTC payload is magic+panic_count+pending_risk");

static bool s_usb_fault_guard_safe_mode_this_boot = false;
static esp_timer_handle_t s_usb_fault_guard_timer = nullptr;

static void usb_fault_guard_disarm(void)
{
    __atomic_store_n(&s_usb_fault_guard.pending_risk, false, __ATOMIC_RELEASE);
    esp_timer_handle_t timer =
        __atomic_exchange_n(&s_usb_fault_guard_timer, nullptr, __ATOMIC_ACQ_REL);
    if (timer != nullptr) {
        esp_timer_stop(timer);
        esp_timer_delete(timer);
    }
}

static void usb_fault_guard_timer_cb(void *)
{
    /* Settle window elapsed without a crash (device attached slowly, or
     * nothing is attached at all) — this boot is no longer "at risk". */
    usb_fault_guard_disarm();
}

/** Arm the guard just before the risky usb_host_install()/enumeration window. */
static void usb_fault_guard_arm(void)
{
    __atomic_store_n(&s_usb_fault_guard.pending_risk, true, __ATOMIC_RELEASE);
    const esp_timer_create_args_t args = {
        .callback = usb_fault_guard_timer_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "rtl_usb_fguard",
        .skip_unhandled_events = false,
    };
    esp_timer_handle_t timer = nullptr;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        __atomic_store_n(&s_usb_fault_guard_timer, timer, __ATOMIC_RELEASE);
        /* Observed panics land ~3.3-3.4 s after usb_host_install(); 8 s is a
         * generous margin for a slow-enumerating device before we stop
         * treating "no crash yet" as still-at-risk. */
        esp_timer_start_once(timer, 8000000);
    }
}

/**
 * Call once near the top of esp_rtl_sdr_install(). Returns true if the guard
 * is latched and install() should skip usb_host_install for this boot.
 */
static bool usb_fault_guard_boot_check(void)
{
    /* Timer handles live in BSS and are already null after reboot; never
     * esp_timer_delete a value recovered from RTC. */
    s_usb_fault_guard_timer = nullptr;
    s_usb_fault_guard_safe_mode_this_boot = false;

    if (s_usb_fault_guard.magic != kUsbFaultGuardMagic) {
        /* First install() since power-on (RTC memory contents undefined). */
        s_usb_fault_guard.magic = kUsbFaultGuardMagic;
        s_usb_fault_guard.panic_count = 0;
        s_usb_fault_guard.pending_risk = false;
    } else if (s_usb_fault_guard.pending_risk) {
        /* Last boot crashed (or is otherwise gone) while we were still in
         * the risky enumeration window. Only count it if the crash was a
         * genuine panic/abort — a normal power-cycle mid-stream doesn't. */
        if (esp_reset_reason() == ESP_RST_PANIC) {
            s_usb_fault_guard.panic_count++;
        } else {
            s_usb_fault_guard.panic_count = 0;
        }
    } else if (s_usb_fault_guard.panic_count < kUsbFaultGuardPanicThreshold) {
        /* Previous boot's risky window closed cleanly (or none happened). */
        s_usb_fault_guard.panic_count = 0;
    }
    s_usb_fault_guard.pending_risk = false;
    return s_usb_fault_guard.panic_count >= kUsbFaultGuardPanicThreshold;
}

bool esp_rtl_sdr_usb_safe_mode_active(void)
{
    return s_usb_fault_guard_safe_mode_this_boot;
}

esp_err_t esp_rtl_sdr_usb_fault_guard_reset(void)
{
    s_usb_fault_guard.magic = kUsbFaultGuardMagic;
    s_usb_fault_guard.panic_count = 0;
    s_usb_fault_guard.pending_risk = false;
    s_usb_fault_guard_safe_mode_this_boot = false;
    usb_fault_guard_disarm();
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Shared USB host session (refcount + exclusive address claims)              */
/* -------------------------------------------------------------------------- */

struct UsbSession {
    std::atomic<SemaphoreHandle_t> lock{nullptr};
    uint64_t next_receiver_id = 0;
    int refcount = 0;
    bool host_installed = false;
    bool teardown_pending = false;
    bool free_requested = false;
    bool external_host = false; /* app called usb_host_install */
    volatile bool bringing_up = false;
    std::atomic<bool> host_task_run{false};
    std::atomic<bool> host_task_exited{true};
    std::atomic<bool> all_devices_free{false};
    TaskHandle_t host_task = nullptr;
    RtlClaimTable claims{};
    bool slot_used[ESP_RTL_SDR_MAX_DEVICES]{};
    uint32_t new_dev_events = 0;
    uint32_t gone_events = 0;
    uint32_t claim_conflicts = 0;
    rtl_usb::EnumRetry enum_retry{};   /* failed-enumeration recovery, session-wide */
    TickType_t enum_last_scan = 0;     /* when the bus was last examined for a missing device */
};

static UsbSession s_usb_session;

static bool session_lock(void)
{
    auto lock = s_usb_session.lock.load(std::memory_order_acquire);
    if (lock == nullptr) {
        auto candidate = xSemaphoreCreateMutex();
        if (candidate == nullptr) return false;
        if (s_usb_session.lock.compare_exchange_strong(lock, candidate, std::memory_order_acq_rel)) {
            lock = candidate;
        } else {
            vSemaphoreDelete(candidate);
        }
    }
    return xSemaphoreTake(lock, portMAX_DELAY) == pdTRUE;
}

static void session_unlock(void)
{
    xSemaphoreGive(s_usb_session.lock.load(std::memory_order_acquire));
}

static void session_fill_hub_stats(esp_rtl_sdr_hub_stats_t *out)
{
    esp_rtl_sdr_hub_stats_default(out);
    if (!session_lock()) {
        return;
    }
    out->session_refcount = static_cast<uint32_t>(s_usb_session.refcount);
    out->claimed_rtl_count = static_cast<uint32_t>(rtl_claim_count(&s_usb_session.claims));
    out->new_dev_events = s_usb_session.new_dev_events;
    out->gone_events = s_usb_session.gone_events;
    out->claim_conflicts = s_usb_session.claim_conflicts;
    out->host_installed = s_usb_session.host_installed || s_usb_session.external_host;
    session_unlock();
}

static int session_alloc_slot(void)
{
    return rtl_logical_alloc(s_usb_session.slot_used);
}

static void session_free_slot(int slot)
{
    rtl_logical_free(s_usb_session.slot_used, slot);
    rtl_claim_release_owner(&s_usb_session.claims, static_cast<uint8_t>(slot));
}

/** Extra high-band steps when passport recommended_only == false. */
static const uint32_t kPassportExtraRates[] = {
    1200000u, 1536000u, 2000000u, 2800000u,
};

struct DeviceCandidate {
    uint8_t addr = 0;
    uint8_t parent_addr = 0;
    uint8_t hub_port = 0;
    esp_rtl_sdr_device_info_t info{};
    RtlProfileId profile = RtlProfileId::Unknown;
    bool valid = false;
};

struct IqSlot {
    uint8_t *data = nullptr;
    size_t capacity = 0;
    size_t bytes = 0;
    uint32_t sequence = 0;
    uint32_t frequency_hz = 0;
    uint32_t sample_rate_sps = 0;
    uint32_t pull_generation = 0;
    int64_t host_timestamp_us = 0;
    uint8_t device_id = 0;
    int gain_tenth_db = 0;
    uint32_t bandwidth_hz = 0;
    uint32_t flags = 0;
};

struct AcquisitionRuntime {
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    rtl_acq::Timeline timeline;
    rtl_acq::Cursor callback_cursor, read_cursor;
    rtl_acq::Sidecar<64> sidecar;
    esp_rtl_sdr_sample_meta_t slots[kRingDepth]{};
    uint64_t receiver_id = 0;
    bool configuration_certain = true;
    uint32_t pull_pending_causes = 0;
    uint64_t metadata_drop_bytes = 0;
};

struct RtlMetricsMux {
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    void lock() { portENTER_CRITICAL(&mux); }
    void unlock() { portEXIT_CRITICAL(&mux); }
};

struct esp_rtl_sdr_handle {
    uint32_t magic = 0;
    SemaphoreHandle_t lock = nullptr;
    esp_rtl_sdr_config_t cfg{};
    esp_rtl_sdr_acquisition_config_t acquisition_config{};
    AcquisitionRuntime *acquisition = nullptr;
    bool acquisition_configuration_locked = false;
    esp_rtl_sdr_device_info_t info{};
    RtlProfileId profile = RtlProfileId::Unknown;
    uint32_t device_caps = 0;
    mutable RtlMetricsMux metrics_mux;
    esp_rtl_sdr_metrics_t metrics{};
    std::atomic<esp_rtl_sdr_state_t> state{ESP_RTL_SDR_STATE_UNINSTALLED};
    esp_err_t last_error = ESP_OK;
    std::atomic<uint32_t> frequency_hz{0}, sample_rate_sps{0};
    uint32_t stream_start_ms = 0;
    mutable portMUX_TYPE callback_mux = portMUX_INITIALIZER_UNLOCKED;
    RtlCallbackRegistry callbacks;
    std::atomic<bool> destroying{false};

    bool owns_host = false;
    bool host_installed = false;
    bool client_registered = false;
    usb_host_client_handle_t client = nullptr;
    usb_device_handle_t dev = nullptr;
    portMUX_TYPE attachment_mux = portMUX_INITIALIZER_UNLOCKED;
    rtl_probe::Attachment<usb_device_handle_t> attachment;
    bool iface_claimed = false;
    QueueHandle_t probe_q = nullptr;
    std::atomic<bool> device_gone{false}; /* cleared only after the device is closed */
    std::atomic<bool> start_inflight{false}, stop_inflight{false};
    TaskHandle_t host_task = nullptr;
    TaskHandle_t client_task = nullptr;
    TaskHandle_t delivery_task = nullptr;
    uint8_t worker_task_count = 0;
    std::atomic<unsigned> workers_exited{0};
    bool uninstall_active = false;
    std::atomic<bool> tasks_run{false};

    SemaphoreHandle_t ctrl_sem = nullptr;
    SemaphoreHandle_t ctrl_mutex = nullptr;
    usb_transfer_t *ctrl_xfer = nullptr;
    esp_err_t ctrl_status = ESP_OK;
    bool ctrl_stall = false;
    uint16_t ctrl_data_len = 0; /* bytes the device returned in the data stage of the last control transfer */
    int64_t ctrl_callback_us = 0; /* published with ctrl_sem; not hardware completion time */
#if CONFIG_ESP_RTL_SDR_P1
    rtl_ep0::Trace<96> ep0_trace;
    std::atomic<bool> ep0_trace_enabled{false};
    bool ep0_engine_enabled = false; // configured before stream start
    struct Prepared {
        uint64_t epoch{}, config_revision{};
        usb_device_handle_t device{};
        RtlProfileId profile{};
        uint32_t rf{}, tuner_hz{}, if_hz{}, rate{}, route{}, recoveries{};
        uint8_t pll[5]{};
    } ep0_plans[2];
    const Prepared *ep0_selected_plan{};
    std::atomic<bool> ep0_plan_invalid[2]{};
    uint32_t ep0_plan_hits{};
    rtl_ep0::Program ep0_program;
    rtl_ep0::Cursor ep0_cursor;
    rtl_ep0_trace_t ep0_attempt{};
    StaticSemaphore_t ep0_gate_storage{};
    SemaphoreHandle_t ep0_gate = xSemaphoreCreateMutexStatic(&ep0_gate_storage);
    std::atomic<bool> ep0_running{false};
    usb_device_handle_t ep0_device{};
    uint64_t ep0_epoch{};
    uint32_t ep0_programs{}, ep0_submissions{}, ep0_waits{};
    int64_t ep0_wait_return{};

    int64_t ep0_cb_entry = 0, ep0_cb_retire = 0;
    uint32_t ep0_sequence = 0;
    uint16_t ep0_operation = 0;
#endif
    uint32_t last_pll_if_hz = 0; /* PLL IF used by the last run_tune */
    bool e4000_offset_requested = false;
    uint32_t e4000_rate_sps = ESP_RTL_SDR_RATE_960K;
    uint32_t e4000_offset_applied_hz = 0;
    uint32_t last_lo_hz = 0;     /* LO the last run_tune programmed (ppm-corrected tuner frequency + IF); band rows key on it */
    /** ctrl_xfer submitted and its callback not yet run. usb_host_device_close()
     *  asserts (usbh num_ctrl_xfers_inflight == 0) while this is true. */
    std::atomic<bool> ctrl_inflight{false};
    /** Device handles whose close was skipped because a control transfer never
     *  finished. ESP-IDF keeps a gone device alive while it is still open, so
     *  dropping the handle would leak the device and can block later hotplug;
     *  the client task retries these once the control path is idle. API lock
     *  serializes probe opens, deferred closes and hub controls; uninstall
     *  may access them after the client worker has stopped. */
    static constexpr size_t kMaxDeferredClose = 4;
    usb_device_handle_t deferred_close[kMaxDeferredClose]{};
    uint8_t deferred_claim_addr = 0;
    uint8_t probe_release_rescans_left = 0;  /* API lock: reset by queued discovery */

    usb_transfer_t **bulk = nullptr;
    uint32_t bulk_num = 0;
    uint32_t bulk_len = 0;
    std::atomic<bool> streaming{false};
    rtl_progress::Tracker progress;
    /** Live bulk URBs currently submitted (not yet completed without resubmit).
     * Free-pool gate: free_bulk_pool / stop / reset refuse while >0.
     * Atomic: submitters reserve ownership before handing the URB to USB;
     * callbacks retire only after their final access to the pool/semaphore. */
    std::atomic<uint32_t> live_urbs{0};
    /** When true, bulk_cb must not resubmit (stop or retune drain). */
    std::atomic<bool> pause_resubmit{false};
    /** Set by bulk_cb when a resubmit fails, meaning the bulk IN endpoint has
     * been halted by a transfer error. Cleared by the delivery task once the
     * endpoint is cleared and the URBs are back in flight. */
    std::atomic<bool> ep_stall_recover{false};
    std::atomic<uint32_t> ep_recoveries{0};
    /** ep_recoveries value when data last arrived; used to give up if
     * recovery keeps failing rather than looping forever. */
    std::atomic<uint32_t> ep_recoveries_at_data{0};
    SemaphoreHandle_t bulk_done_sem = nullptr;

    IqSlot ring[kRingDepth]{};
    QueueHandle_t free_q = nullptr;
    QueueHandle_t filled_q = nullptr;
    uint32_t iq_sequence = 0;

    /** Revision-owned frequency/rate requests. Admission is per stream. */
    rtl_control::Mailbox<rtl_control::IdfLock> control_mailbox;
    /** Bias may still be ON after a retained stop or failed GPIO write. Only an owner's ON request is restored. */
    bool bias_kept_across_stop = false;
    /** True while apply_pending_retune() runs (delivery or app task). */
    std::atomic<bool> retune_busy{false};
    std::atomic<bool> ep0_sideband_busy{false}; /* shared retune/sideband EP0 window */
    std::atomic<bool> control_configuration_certain{false}; // includes legacy delivery
    bool rate_configuration_certain = false; // EP0/start owner only

    /** Preferred LO/rate for desktop-shaped set_* APIs and start_hz(). */
    std::atomic<uint32_t> preferred_frequency_hz{ESP_RTL_SDR_PRESET_KZEL_HZ};
    std::atomic<uint32_t> requested_sample_rate_sps{ESP_RTL_SDR_RATE_960K};
    std::atomic<uint32_t> preferred_sample_rate_sps{ESP_RTL_SDR_RATE_960K};

    /** Software LO correction (ppm). Applied at tune time only. */
    std::atomic<int32_t> freq_correction_ppm{0};

    /** Multi-device: candidates from last refresh; selection preferences. */
    DeviceCandidate candidates[ESP_RTL_SDR_MAX_DEVICES]{};
    size_t candidate_count = 0;
    size_t preferred_device_index = ESP_RTL_SDR_BIND_ANY;
    char preferred_serial[32]{};
    uint8_t open_addr = 0;
    uint8_t logical_index = 0xFF;
    uint8_t usb_parent_addr = 0;
    uint8_t usb_hub_port = 0;
    uint8_t enum_index = 0;
    char log_id[12]{"RTL?"};

    uint32_t usb_xfer_count = 0;
    uint32_t usb_xfer_errors = 0;
    uint32_t usb_timeouts = 0;
    uint32_t queue_high_water = 0;
    int64_t last_xfer_timestamp_us = 0;

    /** Last rate passport from probe_rates (for NEED_MAX_STABLE). */
    esp_rtl_sdr_rate_passport_t passport{};
    bool passport_valid = false;

    /** Health emission throttle (delivery task). */
    uint32_t health_emit_blocks = 0;
    esp_rtl_sdr_health_t last_emitted_health = ESP_RTL_SDR_HEALTH_UNKNOWN;

    /** Phase 3 preferences (not applied until CAP_GAIN / CAP_BIAS_TEE). */
    esp_rtl_sdr_gain_mode_t gain_mode = ESP_RTL_SDR_GAIN_MODE_AUTO;
    int gain_tenth_db = 0;
    bool bias_tee_want = false;
    bool rtl_agc_want = false;
    bool tuner_auto_applied = false; /* true after AUTO trio actually written */
    uint32_t bandwidth_requested_hz = 0;
    /** V4L: RF in [hf_direct_min_hz, 28.8 MHz) skips the upconverter. 0 = off. */
    std::atomic<uint32_t> hf_direct_min_hz{0}; // captured tuning route
    std::atomic<uint32_t> hf_direct_requested_min_hz{0};
    MeasuredTunerBandwidthPlan bandwidth_applied{};
    uint32_t bandwidth_applied_rf_hz = 0;
    bool bandwidth_applied_valid = false;
    uint8_t tuner_reg05_low_bits = 0x03;
    uint8_t tuner_reg07 = 0x75;
    MeasuredV4FrontendPlan frontend_applied{};
    bool frontend_applied_valid = false;

    /** Sync-read pull ring (CU8 bytes). Filled by delivery task. */
    uint8_t *pull_buf = nullptr;
    /* Last value written to each tuner register, and whether it is known.
     *
     * A hot retune rewrites the whole 22-record tune template, and each
     * record costs ~6.85 ms: ~3 ms of USB control overhead plus ~3.85 ms
     * of RTL2832U I2C repeater transaction. Most of those writes are
     * constant setup that is identical on every hop.
     *
     * Skipping a write whose value is already in the register is safe and
     * order-preserving: a register written 0x2a then 0x22 then 0x2a still
     * gets all three writes, because each differs from the one before.
     * Only exact repeats are dropped. */
    uint8_t tuner_reg_val[32] = {0};
    uint32_t tuner_reg_known = 0;   /* bitmask over tuner_reg_val */
    size_t pull_cap = 0;
    /* SPSC between lifecycle resets. Direct USB publication stays lock-free;
     * a reset may run only after the URBs retire. pull_mux serializes legacy
     * copies and task-side slot publication with that reset. One byte stays
     * empty so full and empty are distinguishable without a shared count. */
    std::atomic<size_t> pull_r{0};
    std::atomic<size_t> pull_w{0};
    std::atomic<uint32_t> pull_generation{0};
    SemaphoreHandle_t pull_mux = nullptr;
    SemaphoreHandle_t pull_sem = nullptr;
};

static void destroy_install_sync_objects(esp_rtl_sdr_handle *h)
{
    if (h->ctrl_sem != nullptr) {
        vSemaphoreDelete(h->ctrl_sem);
        h->ctrl_sem = nullptr;
    }
    if (h->ctrl_mutex != nullptr) {
        vSemaphoreDelete(h->ctrl_mutex);
        h->ctrl_mutex = nullptr;
    }
    if (h->bulk_done_sem != nullptr) {
        vSemaphoreDelete(h->bulk_done_sem);
        h->bulk_done_sem = nullptr;
    }
    if (h->lock != nullptr) {
        vSemaphoreDelete(h->lock);
        h->lock = nullptr;
    }
}

/* -------------------------------------------------------------------------- */
/* RAII lock                                                                  */
/* -------------------------------------------------------------------------- */

class HandleLock {
public:
    explicit HandleLock(esp_rtl_sdr_handle *h, TickType_t ticks = kApiLockTicks) : h_(h)
    {
        if (h_ == nullptr || h_->magic != kHandleMagic || h_->lock == nullptr) {
            h_ = nullptr;
            return;
        }
        if (xSemaphoreTake(h_->lock, ticks) != pdTRUE) {
            h_ = nullptr;
            timed_out_ = true;
            return;
        }
        owned_ = true;
    }
    ~HandleLock() { release(); }
    HandleLock(const HandleLock &) = delete;
    HandleLock &operator=(const HandleLock &) = delete;
    bool ok() const { return owned_ && h_ != nullptr; }
    bool timed_out() const { return timed_out_; }
    void release()
    {
        if (owned_ && h_ != nullptr && h_->lock != nullptr) {
            xSemaphoreGive(h_->lock);
        }
        owned_ = false;
        h_ = nullptr;
    }

private:
    esp_rtl_sdr_handle *h_ = nullptr;
    bool owned_ = false;
    bool timed_out_ = false;
};

// Admission is serialized by HandleLock; client teardown waits for this scope.
class StartInFlight {
public:
    explicit StartInFlight(esp_rtl_sdr_handle *h) : StartInFlight(h->start_inflight) {}
    explicit StartInFlight(std::atomic<bool> &flag) : flag_(flag) {
        flag_.store(true, std::memory_order_release);
    }
    ~StartInFlight() { flag_.store(false, std::memory_order_release); }
    StartInFlight(const StartInFlight &) = delete;
    StartInFlight &operator=(const StartInFlight &) = delete;
private:
    std::atomic<bool> &flag_;
};

// Applied-state reads must not race a hardware transaction. Called with the
// API lock held; never waits for EP0 and never performs USB or callbacks.
class ControlQueryGuard {
public:
    explicit ControlQueryGuard(esp_rtl_sdr_handle *h) : h_(h) {
        if (h->destroying || h->stop_inflight ||
            (h->start_inflight && h->state != ESP_RTL_SDR_STATE_STREAMING)) return;
        owned_ = !h->ep0_sideband_busy.exchange(true);
    }
    ~ControlQueryGuard() { if (owned_) h_->ep0_sideband_busy = false; }
    bool ok() const { return owned_; }
    ControlQueryGuard(const ControlQueryGuard&) = delete;
    ControlQueryGuard& operator=(const ControlQueryGuard&) = delete;
private:
    esp_rtl_sdr_handle *h_;
    bool owned_ = false;
};

static bool handle_live(const esp_rtl_sdr_handle *h)
{
    return h != nullptr && h->magic == kHandleMagic && h->lock != nullptr;
}

static bool handle_ok(const esp_rtl_sdr_handle *h)
{
    return handle_live(h) && !h->destroying;
}

static void set_error_unlocked(esp_rtl_sdr_handle *h, esp_err_t err)
{
    if (h != nullptr) {
        RtlMetricsGuard guard(h->metrics_mux);
        h->last_error = err;
        h->metrics.last_error = static_cast<uint32_t>(err);
    }
}

static esp_err_t check_not_reentrant(const esp_rtl_sdr_handle *h)
{
    if (!h) return ESP_OK;
    const auto self = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&h->callback_mux);
    const bool inside = h->callbacks.contains(self);
    portEXIT_CRITICAL(&h->callback_mux);
    return inside ? ESP_RTL_SDR_ERR_REENTRANT : ESP_OK;
}

static uint32_t now_ms(void)
{
    return static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
}


/** Invoke app callback outside all driver locks. The caller must own
 * handle lifetime until dispatch returns (worker join or external API owner).
 * Shutdown and callback admission use the same short critical section. */
static void emit_after_unlock(esp_rtl_sdr_handle *h,
                              esp_rtl_sdr_event_t ev,
                              const void *payload,
                              esp_rtl_sdr_event_cb_t cb,
                              void *ctx)
{
    if (!cb || !h) return;
    RtlCallbackRegistry::Frame frame{xTaskGetCurrentTaskHandle()};
    portENTER_CRITICAL(&h->callback_mux);
    const bool admitted = !h->destroying;
    if (admitted) h->callbacks.enter(frame);
    portEXIT_CRITICAL(&h->callback_mux);
    if (!admitted) return;
    cb(ev, payload, ctx);
    portENTER_CRITICAL(&h->callback_mux);
    h->callbacks.leave(frame);
    portEXIT_CRITICAL(&h->callback_mux);
}

static void worker_task_exit(esp_rtl_sdr_handle *h)
{
    // Last access to handle memory; the owner polls an acquire load before freeing.
    if (h != nullptr) h->workers_exited.fetch_add(1, std::memory_order_release);
    vTaskDelete(nullptr);
}

/* Pure policy (version, rates, config validate) lives in esp_rtl_sdr_policy.cpp */

static esp_err_t resolve_stream_frequency(const esp_rtl_sdr_stream_config_t *stream,
                                          uint32_t *out_hz)
{
    switch (stream->preset) {
    case ESP_RTL_SDR_PRESET_KZEL_96_1:
        *out_hz = ESP_RTL_SDR_PRESET_KZEL_HZ;
        return ESP_OK;
    case ESP_RTL_SDR_PRESET_NOAA_162_4:
        *out_hz = ESP_RTL_SDR_PRESET_NOAA_HZ;
        return ESP_OK;
    case ESP_RTL_SDR_PRESET_CUSTOM_HZ:
        if (!esp_rtl_sdr_normalize_frequency(stream->frequency_hz, out_hz)) {
            return ESP_RTL_SDR_ERR_BAD_FREQ;
        }
        return ESP_OK;
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

/* -------------------------------------------------------------------------- */
/* Clean-room PLL pack (measured Tab5 path)                                   */
/* -------------------------------------------------------------------------- */

/**
 * Apply software ppm on the *tuner* LO (after HF upconverter map).
 * Clamps to programmable R828D range (above HF LO floor when offset applied).
 */
static uint32_t apply_freq_correction_hz(uint32_t tuner_hz, int32_t ppm)
{
    if (ppm == 0) {
        return tuner_hz;
    }
    const int64_t adj = (static_cast<int64_t>(tuner_hz) * ppm) / 1000000LL;
    int64_t out = static_cast<int64_t>(tuner_hz) + adj;
    /* Tuner never programs below ~24 MHz native; HF path already added 28.8 MHz. */
    constexpr int64_t kTunerMin = 24000000;
    if (out < kTunerMin) {
        out = kTunerMin;
    }
    if (out > static_cast<int64_t>(ESP_RTL_SDR_FREQ_MAX_HZ)) {
        out = ESP_RTL_SDR_FREQ_MAX_HZ;
    }
    return static_cast<uint32_t>(out);
}

/**
 * xtal_hz / if_offset_hz: PLL reference crystal and IF offset. Both are
 * profile-scoped -- see rtl_profile_pll_xtal_hz()/rtl_profile_pll_if_offset_hz()
 * in rtl_profile.hpp for the clean-room evidence behind the V3c-specific
 * IF offset (3.57 MHz, not V4's board-specific 1,814,972 Hz). Verified
 * against 11 real V3c captures spanning 88.1-107.9 MHz plus 5 repeated
 * tunes to the same frequency (ruling out a non-deterministic calibration
 * search): predicted bytes match real hardware to within 1 LSB (~27 Hz)
 * on every point. See docs/captures/NOTES.md.
 */
static bool encode_r820_pll(uint32_t frequency_hz, double xtal_hz, double if_offset_hz,
                            uint8_t *r16_setup, uint8_t *r16_active, uint8_t *r20, uint8_t *r21,
                            uint8_t *r22)
{
    const double lo_hz = static_cast<double>(frequency_hz) + if_offset_hz;
    static constexpr uint16_t kMixCandidates[] = {2, 4, 8, 16, 32, 64, 128, 256, 512, 1024};
    uint16_t chosen = 0;
    for (const uint16_t candidate : kMixCandidates) {
        const double vco = lo_hz * candidate;
        if (vco >= 1.77e9 && vco <= 3.90e9) {
            chosen = candidate;
            break;
        }
    }
    if (chosen == 0) {
        return false;
    }
    const double n = (lo_hz * chosen) / (2.0 * xtal_hz);
    int nint = static_cast<int>(std::floor(n));
    int nfra = static_cast<int>(std::lround((n - nint) * 65536.0));
    if (nfra >= 65536) {
        ++nint;
        nfra = 0;
    }
    if (nfra < 0 || nint < 13) {
        return false;
    }
    const int packed = nint - 13;
    const int ni2c = packed >> 2;
    const int si2c = packed & 3;
    if (ni2c < 0 || ni2c > 63) {
        return false;
    }
    int mix_log = 0;
    for (uint16_t value = chosen; value > 1; value >>= 1) {
        ++mix_log;
    }
    const uint8_t active = static_cast<uint8_t>((((mix_log - 1) & 0x07) << 5) | 0x04);
    *r16_active = active;
    *r16_setup = static_cast<uint8_t>(active + 0x20);
    *r20 = static_cast<uint8_t>((si2c << 6) | ni2c);
    *r21 = static_cast<uint8_t>(nfra & 0xff);
    *r22 = static_cast<uint8_t>((nfra >> 8) & 0xff);
    return true;
}

/* -------------------------------------------------------------------------- */
/* USB control                                                                */
/* -------------------------------------------------------------------------- */

static void ctrl_cb(usb_transfer_t *xfer)
{
    auto *h = static_cast<esp_rtl_sdr_handle *>(xfer->context);
    if (h == nullptr) {
        return;
    }
#if CONFIG_ESP_RTL_SDR_P1
    if (h->ep0_trace_enabled) h->ep0_cb_entry = esp_timer_get_time();
#endif
    h->ctrl_status = (xfer->status == USB_TRANSFER_STATUS_COMPLETED) ? ESP_OK : ESP_FAIL;
    h->ctrl_stall = (xfer->status == USB_TRANSFER_STATUS_STALL);
    h->ctrl_data_len = rtl_usb::ctrl_data_bytes(xfer->actual_num_bytes);
    h->ctrl_callback_us = esp_timer_get_time();
    // Wake first; retirement is the callback's final access to the handle.
    xSemaphoreGive(h->ctrl_sem);
#if CONFIG_ESP_RTL_SDR_P1
    if (h->ep0_trace_enabled) h->ep0_cb_retire = esp_timer_get_time();
#endif
    h->ctrl_inflight.store(false, std::memory_order_release);
}

static void clear_profile_runtime_state(esp_rtl_sdr_handle *h)
{
    if (h == nullptr) {
        return;
    }
    /* Any of these can leave the tuner in a state this cache no longer
     * describes, so forget it and let the next tune rewrite in full. */
    h->tuner_reg_known = 0;
    h->profile = RtlProfileId::Unknown;
    h->device_caps = 0;
    h->frontend_applied_valid = false;
    h->frontend_applied = MeasuredV4FrontendPlan{};
    h->tuner_reg05_low_bits = 0x03;
    h->tuner_reg07 = 0x75;
    h->tuner_auto_applied = false;
    rtl_profile_clear_bias_request(h->bias_tee_want);
    h->bias_kept_across_stop = false;
    h->rtl_agc_want = false;
    h->gain_mode = ESP_RTL_SDR_GAIN_MODE_AUTO;
    h->gain_tenth_db = 0;
    h->control_mailbox.close();
    h->bandwidth_requested_hz = 0;
    h->hf_direct_min_hz = 0;
    h->hf_direct_requested_min_hz = 0;
    h->rate_configuration_certain = false;
    h->e4000_offset_requested = false;
    h->e4000_offset_applied_hz = 0;
    h->e4000_rate_sps = ESP_RTL_SDR_RATE_960K;
    h->bandwidth_applied = {};
    h->bandwidth_applied_rf_hz = 0;
    h->bandwidth_applied_valid = false;
    h->passport = {};
    h->passport_valid = false;
}

static void apply_profile_to_handle(esp_rtl_sdr_handle *h, RtlProfileId profile,
                                    const esp_rtl_sdr_device_info_t &info)
{
    h->profile = profile;
    h->device_caps = rtl_profile_device_capabilities(profile);
    h->gain_mode = rtl_profile_default_gain_mode(profile);
    h->info = info;
    h->info.present = (profile != RtlProfileId::Unknown);
}

/* Pump client events until ctrl_xfer's callback has run. After a disconnect
 * the USB stack completes an in-flight control transfer (NO_DEVICE) on the
 * next client event pass; only the client task may pump, others just wait. */
static bool wait_ctrl_idle(esp_rtl_sdr_handle *h, uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    const TickType_t poll = pdMS_TO_TICKS(5) ? pdMS_TO_TICKS(5) : 1;
    while (h->ctrl_inflight.load(std::memory_order_acquire)) {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= budget) return false;
        const TickType_t remaining = budget - elapsed;
        const TickType_t step = poll < remaining ? poll : remaining;
        if (h->client != nullptr && xTaskGetCurrentTaskHandle() == h->client_task) {
            (void)usb_host_client_handle_events(h->client, step);
        } else {
            vTaskDelay(step);
        }
    }
    return true;
}

/* Temporary probe/hub handles only. All opens, closes and retries are
 * serialized by the API lock (uninstall may retry after worker join).
 * No new temporary open while a deferred handle exists. */
static bool has_deferred_close(const esp_rtl_sdr_handle *h)
{
    for (auto dev : h->deferred_close) if (dev) return true;
    return false;
}

static void release_probe_claim(esp_rtl_sdr_handle *h, uint8_t addr)
{
    if (addr && session_lock()) {
        rtl_claim_release(&s_usb_session.claims, addr, h->logical_index);
        session_unlock();
    }
}

static bool close_device_safely(esp_rtl_sdr_handle *h, usb_device_handle_t dev,
                                uint8_t claim_addr = 0)
{
    if (!h || !h->client || !dev) return false;
    if (h->ctrl_mutex && xSemaphoreTake(h->ctrl_mutex, 0) == pdTRUE) {
        const bool closed = !h->ctrl_inflight &&
                            usb_host_device_close(h->client, dev) == ESP_OK;
        xSemaphoreGive(h->ctrl_mutex);
        if (closed) {
            release_probe_claim(h, claim_addr);
            return true;
        }
    }
    // Admission forbids another open while this slot is occupied.
    h->deferred_close[0] = dev;
    h->deferred_claim_addr = claim_addr;
    ESP_LOGW(TAG, "temporary device close deferred; new probe opens blocked");
    return false;
}

static void retry_deferred_closes(esp_rtl_sdr_handle *h)
{
    if (!h->client || !h->ctrl_mutex || !has_deferred_close(h) ||
        h->ctrl_inflight || xSemaphoreTake(h->ctrl_mutex, 0) != pdTRUE) return;
    for (usb_device_handle_t &slot : h->deferred_close) {
        if (slot && !h->ctrl_inflight && usb_host_device_close(h->client, slot) == ESP_OK) {
            slot = nullptr;
            release_probe_claim(h, h->deferred_claim_addr);
            h->deferred_claim_addr = 0;
            ESP_LOGI(TAG, "deferred device close completed");
        }
    }
    xSemaphoreGive(h->ctrl_mutex);
    if (!has_deferred_close(h) && !h->destroying && !h->dev && h->probe_q) {
        const uint8_t rescan = 0;
        (void)xQueueSend(h->probe_q, &rescan, 0);
    }
}

/* Active attachments retain their claim until close succeeds. Caller
 * excludes streaming operations; never block the client event pump. */
static bool close_opened_device(esp_rtl_sdr_handle *h)
{
    if (!h) return false;
    if (!h->dev) return !h->iface_claimed && h->live_urbs == 0;
    if (!h->client || !h->ctrl_mutex || h->live_urbs != 0 ||
        h->ctrl_inflight || xSemaphoreTake(h->ctrl_mutex, 0) != pdTRUE) return false;
    bool closed = false;
    if (!h->ctrl_inflight && h->live_urbs == 0) {
        if (h->iface_claimed &&
            usb_host_interface_release(h->client, h->dev, 0) == ESP_OK)
            h->iface_claimed = false;
        if (!h->iface_claimed && usb_host_device_close(h->client, h->dev) == ESP_OK) {
            portENTER_CRITICAL(&h->attachment_mux);
            h->attachment.closed_active();
            h->dev = nullptr;
            portEXIT_CRITICAL(&h->attachment_mux);
            closed = true;
        }
    }
    xSemaphoreGive(h->ctrl_mutex);
    if (!closed) return false;
    const uint8_t addr = h->open_addr;
    h->open_addr = 0;
    h->usb_parent_addr = 0;
    h->usb_hub_port = 0;
    if (addr != 0 && session_lock()) {
        rtl_claim_release(&s_usb_session.claims, addr, h->logical_index);
        session_unlock();
    }
    return true;
}

/* Caller holds ctrl_mutex. */
static esp_err_t ctrl_transfer_locked(esp_rtl_sdr_handle *h, usb_device_handle_t dev, uint8_t bm,
                                      uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                                      const uint8_t *data, uint16_t wLength, bool expect_stall,
                                      uint8_t *response, uint16_t response_length)
{
    if (h->ctrl_inflight.load(std::memory_order_acquire)) {
        /* A timed-out transfer has not completed yet; ctrl_xfer cannot be reused. */
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    if (!rtl_usb::ctrl_request_allowed(bm, wIndex, wLength, kCtrlXferBytes)) {
        RTL_LOGE(h, "control request rejected before submit: type=%02x index=%04x len=%u, buffer holds %u",
                 static_cast<unsigned>(bm), static_cast<unsigned>(wIndex), static_cast<unsigned>(wLength),
                 static_cast<unsigned>(kCtrlXferBytes - sizeof(usb_setup_packet_t)));
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t final_err = ESP_FAIL;
    for (int attempt = 0; attempt < 3; ++attempt) {
#if CONFIG_ESP_RTL_SDR_P1
        rtl_ep0_trace_t trace{};
        if (h->ep0_trace_enabled) {
            trace.prepare = esp_timer_get_time();
            trace.sequence = h->ep0_sequence;
            trace.operation = h->ep0_operation++;
            trace.type = bm; trace.request = bRequest; trace.length = wLength;
            trace.value = wValue; trace.index = wIndex; trace.attempt = attempt + 1;
            trace.usb_status = -1;
            if (!rtl_usb::is_in(bm) && data) std::memcpy(trace.payload, data, std::min<size_t>(8, wLength));
        }
#endif
        usb_transfer_t *x = h->ctrl_xfer;
        auto *setup = reinterpret_cast<usb_setup_packet_t *>(x->data_buffer);
        setup->bmRequestType = bm;
        setup->bRequest = bRequest;
        setup->wValue = wValue;
        setup->wIndex = wIndex;
        setup->wLength = wLength;
        if ((bm & USB_BM_REQUEST_TYPE_DIR_IN) == 0 && wLength > 0 && data != nullptr) {
            std::memcpy(x->data_buffer + sizeof(usb_setup_packet_t), data, wLength);
        }
        x->num_bytes = sizeof(usb_setup_packet_t) + wLength;
        x->device_handle = dev;
        x->bEndpointAddress = 0;
        x->callback = ctrl_cb;
        x->context = h;
        x->timeout_ms = h->cfg.control_timeout_ms;

        h->ctrl_status = ESP_FAIL;
        h->ctrl_stall = false;
        h->ctrl_data_len = 0;
        xSemaphoreTake(h->ctrl_sem, 0);

        h->ctrl_inflight.store(true, std::memory_order_release);
        const int64_t t_submit = esp_timer_get_time();
        esp_err_t ret = usb_host_transfer_submit_control(h->client, x);
        const int64_t t_submitted = esp_timer_get_time();
#if CONFIG_ESP_RTL_SDR_P1
        if (h->ep0_trace_enabled) { trace.submit = t_submit; trace.submitted = t_submitted; }
#endif
        if (ret != ESP_OK) {
#if CONFIG_ESP_RTL_SDR_P1
            if (h->ep0_trace_enabled) { trace.result = ret; h->ep0_trace.append(trace); }
#endif
            h->ctrl_inflight.store(false, std::memory_order_release);
            final_err = ESP_RTL_SDR_ERR_USB;
            break;
        }
        bool completed = false;
        const TickType_t wait_ticks = pdMS_TO_TICKS(h->cfg.control_timeout_ms + 200);
        if (xTaskGetCurrentTaskHandle() == h->client_task) {
            const TickType_t started = xTaskGetTickCount();
            do {
                if (xSemaphoreTake(h->ctrl_sem, 0) == pdTRUE) {
                    completed = true;
                    break;
                }
                (void)usb_host_client_handle_events(h->client, pdMS_TO_TICKS(5));
            } while (xTaskGetTickCount() - started < wait_ticks);
        } else {
            completed = xSemaphoreTake(h->ctrl_sem, wait_ticks) == pdTRUE;
        }
        // A woken task can preempt the callback before its retirement store.
        // Do not reuse the shared transfer or its semaphore until that store.
        if (!completed || !wait_ctrl_idle(h, 200)) {
#if CONFIG_ESP_RTL_SDR_P1
            if (h->ep0_trace_enabled) { trace.result = ESP_RTL_SDR_ERR_TIMEOUT; trace.dispatch = esp_timer_get_time(); h->ep0_trace.append(trace); }
#endif
            final_err = ESP_RTL_SDR_ERR_TIMEOUT;
            break;
        }
        const int64_t t_wake = esp_timer_get_time();
#if CONFIG_ESP_RTL_SDR_P1
        if (h->ep0_trace_enabled) {
            trace.callback = h->ep0_cb_entry; trace.retire = h->ep0_cb_retire;
            trace.dispatch = t_wake; trace.usb_status = x->status; trace.result = h->ctrl_status;
            if (rtl_usb::is_in(bm)) std::memcpy(trace.payload, x->data_buffer + sizeof(usb_setup_packet_t), std::min<size_t>(8, h->ctrl_data_len));
            h->ep0_trace.append(trace);
        }
#endif
        RTL_LOGD(h, "ep0 timing us: submit=%lld callback=%lld wake=%lld value=%04x index=%04x attempt=%d result=%d",
                 (long long)(t_submitted-t_submit), (long long)(h->ctrl_callback_us-t_submit),
                 (long long)(t_wake-h->ctrl_callback_us), (unsigned)wValue, (unsigned)wIndex, attempt, (int)h->ctrl_status);
        if (h->ctrl_status == ESP_OK) {
            if (rtl_usb::is_in(bm) && response != nullptr && response_length > 0) {
                const uint16_t expected = (response_length < wLength) ? response_length : wLength;
                const uint16_t got = (h->ctrl_data_len < expected) ? h->ctrl_data_len : expected;
                std::memcpy(response, x->data_buffer + sizeof(usb_setup_packet_t), got);
                if (got != expected) {
                    /* Never let the caller see bytes left in the buffer by an earlier transfer. */
                    std::memset(response + got, 0, expected - got);
                    RTL_LOGW(h, "control read came back short: %u of %u (value=%04x index=%04x)",
                             static_cast<unsigned>(got), static_cast<unsigned>(expected),
                             static_cast<unsigned>(wValue), static_cast<unsigned>(wIndex));
                    final_err = ESP_RTL_SDR_ERR_USB;
                    break;
                }
            }
            final_err = ESP_OK;
            break;
        }
        if (h->ctrl_stall) {
            if (expect_stall) {
                final_err = ESP_OK;
                break;
            }
            /* EP0 STALL: recover then retry (common after bulk pause / SYS writes). */
            vTaskDelay(pdMS_TO_TICKS(attempt == 0 ? 25 : 50));
            continue;
        }
        final_err = ESP_RTL_SDR_ERR_USB;
        break;
    }
    return final_err;
}

static esp_err_t ctrl_submit_device(esp_rtl_sdr_handle *h, usb_device_handle_t dev, uint8_t bm,
                                    uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                                    const uint8_t *data, uint16_t wLength, bool expect_stall,
                                    uint8_t *response = nullptr, uint16_t response_length = 0)
{
    if (h->ctrl_xfer == nullptr || dev == nullptr) {
        return ESP_RTL_SDR_ERR_USB;
    }
    if (xSemaphoreTake(h->ctrl_mutex, xTaskGetCurrentTaskHandle() == h->client_task ? 0 : portMAX_DELAY) != pdTRUE)
        return ESP_RTL_SDR_ERR_BUSY;
    const esp_err_t err = ctrl_transfer_locked(h, dev, bm, bRequest, wValue, wIndex, data,
                                               wLength, expect_stall, response, response_length);
    xSemaphoreGive(h->ctrl_mutex);
    return err;
}

static esp_err_t ctrl_submit(esp_rtl_sdr_handle *h, uint8_t bm, uint8_t bRequest,
                             uint16_t wValue, uint16_t wIndex, const uint8_t *data,
                             uint16_t wLength, bool expect_stall,
                             uint8_t *response = nullptr, uint16_t response_length = 0)
{
    if (h == nullptr || h->ctrl_xfer == nullptr) {
        return ESP_RTL_SDR_ERR_USB;
    }
    /* Read h->dev under ctrl_mutex: a disconnect closes it under the same lock, so a transfer can
     * never be submitted to a device that was just closed. device_gone covers the interval between
     * the unplug event and that close. */
    xSemaphoreTake(h->ctrl_mutex, portMAX_DELAY);
    usb_device_handle_t dev = h->dev;
    if (h->device_gone) {
        dev = nullptr;
    }
    const esp_err_t err =
        dev == nullptr ? ESP_RTL_SDR_ERR_USB
                       : ctrl_transfer_locked(h, dev, bm, bRequest, wValue, wIndex, data,
                                              wLength, expect_stall, response, response_length);
    xSemaphoreGive(h->ctrl_mutex);
    return err;
}

#if CONFIG_ESP_RTL_SDR_P1
#include "rtl_ep0_dispatch.inc"
#endif

static uint16_t tuner_i2c_value_for_handle(const esp_rtl_sdr_handle *h)
{
    if (h == nullptr) {
        return kBlogV4TunerI2cValue;
    }
    const RtlTunerDriver *driver = rtl_tuner_driver_for_profile(h->profile);
    if (driver != nullptr && driver->i2c_address != 0) {
        return driver->i2c_address;
    }
    const uint16_t v = rtl_profile_tuner_i2c_value(h->profile);
    return v != 0 ? v : kBlogV4TunerI2cValue;
}

static RtlControlRecord map_tuner_record_for_profile(esp_rtl_sdr_handle *h,
                                                     const RtlControlRecord &rec)
{
    return rtl_profile_map_tuner_record(h != nullptr ? h->profile : RtlProfileId::BlogV4,
                                         rec);
}

static esp_err_t run_record(esp_rtl_sdr_handle *h, const RtlControlRecord &rec,
                           bool expect_stall)
{
    const RtlControlRecord mapped = map_tuner_record_for_profile(h, rec);
    const esp_err_t err = ctrl_submit(h, mapped.request_type, 0, mapped.value, mapped.index,
                                      mapped.data, mapped.length, expect_stall);
    if (err != ESP_OK || h->ctrl_stall) {
        h->tuner_reg_known = 0;
    } else if (mapped.request_type == 0x40 && mapped.index == 0x0610 &&
               mapped.value == tuner_i2c_value_for_handle(h)) {
        if (h->profile == RtlProfileId::NooelecSmartV5 && mapped.length >= 2) {
            /* AUTO preserves current gain nibbles. Reinit writes 05/07 in a
             * burst, so include bursts when returning from Q to the tuner. */
            for (unsigned i = 1; i < mapped.length; ++i) {
                const unsigned reg = mapped.data[0] + i - 1;
                if (reg == 0x05) h->tuner_reg05_low_bits = mapped.data[i] & 0x1f;
                if (reg == 0x07) h->tuner_reg07 = mapped.data[i];
            }
        }
        if (mapped.length == 2 && mapped.data[0] < 32) {
            const uint8_t reg = mapped.data[0];
            h->tuner_reg_val[reg] = mapped.data[1];
            h->tuner_reg_known |= (1u << reg);
        } else if (mapped.length != 1) {
            h->tuner_reg_known = 0;
        }
    }
    if (err != ESP_OK && !expect_stall) {
        /* Name the record the device rejected.
         *
         * Profiles that borrow another board's init template (the R820T2
         * 0x74->0x34 remap used by Blog V3 and Nooelec) will have records
         * their silicon does not accept, and "Dev N EP 0 STALL" from USBH
         * alone cannot say which. Without this, closing those gaps means
         * guessing at register tables - which is exactly what this driver
         * has deliberately avoided doing.
         *
         * Logged at warning level and the error is still returned; this only
         * adds attribution, it does not change control flow. */
        RTL_LOGW(h,
                 "ctrl record rejected: profile=%s req=0x%02x value=0x%04x "
                 "index=0x%04x len=%u data0=0x%02x -> %s%s",
                 rtl_profile_name(h->profile), mapped.request_type,
                 static_cast<unsigned>(mapped.value),
                 static_cast<unsigned>(mapped.index),
                 static_cast<unsigned>(mapped.length),
                 static_cast<unsigned>(mapped.data[0]), esp_err_to_name(err),
                 h->ctrl_stall ? " (STALL)" : "");
    }
    return err;
}

/*
 * RTL2832U's I2C-passthrough (used for every tuner chip-id probe, including
 * kBlogV3ProbeSelect/Read below) does not respond to ANY I2C address until
 * the demod's own SYS/DEMOD bring-up has run -- confirmed by direct PC/pyusb
 * capture 2026-09-11 against a real RTL-SDR Blog V4: probing the V4's own
 * correct tuner address (R828D @ 0x74) cold gets the exact same STALL as
 * every other candidate address; replaying just the measured
 * kRtlInitTransfers[0..kDemodBringupRecordCount) prefix first (the same
 * demod-generic writes this table already runs before ITS OWN tuner
 * auto-detect sweep at kRtlInitTransfers[kDemodBringupRecordCount..]) makes
 * that same probe succeed immediately after. This bring-up is demod-level,
 * not V4-board-specific, so it is safe to run ahead of an ambiguous device's
 * tuner probe. Without it, probe_blog_v3_tuner() below can never succeed
 * against ANY real hardware, which is why the V3/Nooelec profiles have
 * stayed "not Hardware-verified" -- the identification method itself could
 * not have worked, independent of what tuner is actually attached.
 */
constexpr size_t kDemodBringupRecordCount = 86;

static void run_demod_bringup(esp_rtl_sdr_handle *h, usb_device_handle_t dev)
{
    for (size_t i = 0; i < kDemodBringupRecordCount; ++i) {
        const RtlControlRecord &rec = kRtlInitTransfers[i];
        (void)ctrl_submit_device(h, dev, rec.request_type, 0, rec.value, rec.index, rec.data,
                                 rec.length, false);
    }
}

static bool probe_blog_v3_tuner(esp_rtl_sdr_handle *h, usb_device_handle_t dev,
                                RtlProfileProbeResult *out_probe)
{
    if (out_probe == nullptr) {
        return false;
    }
    *out_probe = {};
    run_demod_bringup(h, dev);
    if (ctrl_submit_device(h, dev, kBlogV3ProbeSelect.request_type, 0,
                           kBlogV3ProbeSelect.value, kBlogV3ProbeSelect.index,
                           kBlogV3ProbeSelect.data, kBlogV3ProbeSelect.length,
                           false) != ESP_OK) {
        return false;
    }
    uint8_t chip_id = 0;
    if (ctrl_submit_device(h, dev, kBlogV3ProbeRead.request_type, 0, kBlogV3ProbeRead.value,
                           kBlogV3ProbeRead.index, kBlogV3ProbeRead.data,
                           kBlogV3ProbeRead.length, false, &chip_id,
                           sizeof(chip_id)) != ESP_OK) {
        return false;
    }
    out_probe->completed = true;
    out_probe->chip_id = chip_id;
    return rtl_profile_v3_probe_matches(*out_probe);
}

static bool probe_e4000_tuner(esp_rtl_sdr_handle *h, usb_device_handle_t dev,
                              RtlProfileProbeResult *out_probe)
{
    if (out_probe == nullptr) return false;
    const uint16_t tuner_address = rtl_profile_tuner_i2c_value(RtlProfileId::E4000);
    const RtlControlRecord select = {
        tuner_address, 0x0610, 0x40, 1, {0x02, 0, 0, 0, 0, 0, 0, 0}};
    // The E4000 datasheet specifies one unacknowledged dummy I2C command
    // after power-on/reset. Accept that first NACK, then retry the ID pointer.
    if (ctrl_submit_device(h, dev, select.request_type, 0, select.value, select.index,
                           select.data, select.length, true) != ESP_OK ||
        ctrl_submit_device(h, dev, select.request_type, 0, select.value, select.index,
                           select.data, select.length, false) != ESP_OK) {
        return false;
    }
    uint8_t chip_id = 0;
    if (ctrl_submit_device(h, dev, 0xc0, 0, tuner_address, 0x0600, nullptr, 1, false,
                           &chip_id, sizeof(chip_id)) != ESP_OK) {
        return false;
    }
    out_probe->e4000_completed = true;
    out_probe->e4000_id = chip_id;
    return chip_id == 0x40;
}

static esp_err_t run_e4000_gain(esp_rtl_sdr_handle *h, int requested, bool automatic, int *applied);

static esp_err_t run_e4000_initialize_tuner(esp_rtl_sdr_handle *h)
{
    const uint16_t tuner_address = tuner_i2c_value_for_handle(h);
    for (const auto &rec : kBlogV3TunerRepeaterOn) {
        const esp_err_t e = run_record(h, rec, false);
        if (e != ESP_OK) return e;
    }
    // First E4000 I2C access after a reset is documented as a dummy command
    // that may not be acknowledged. Accept that expected NACK and continue.
    const RtlControlRecord dummy = {
        tuner_address, 0x0610, 0x40, 1, {0x02, 0, 0, 0, 0, 0, 0, 0}};
    const esp_err_t dummy_err = run_record(h, dummy, true);
    if (dummy_err != ESP_OK) return dummy_err;

    const RtlControlRecord init_writes[] = {
        {tuner_address, 0x0610, 0x40, 2, {0x00, 0x06, 0, 0, 0, 0, 0, 0}}, // normal mode; clear POR flag
        {tuner_address, 0x0610, 0x40, 2, {0x06, 0x00, 0, 0, 0, 0, 0, 0}}, // low-power LVDS clock mode
        {tuner_address, 0x0610, 0x40, 2, {0x7a, 0x96, 0, 0, 0, 0, 0, 0}}, // documented clock-output disable key
        {tuner_address, 0x0610, 0x40, 2, {0x11, 0xec, 0, 0, 0, 0, 0, 0}}, // mixer / IF RC filters
        {tuner_address, 0x0610, 0x40, 2, {0x12, 0x1f, 0, 0, 0, 0, 0, 0}}, // narrowest IF channel filter
        {tuner_address, 0x0610, 0x40, 2, {0x7e, 0x01, 0, 0, 0, 0, 0, 0}}, // unlock extended registers
        {tuner_address, 0x0610, 0x40, 2, {0x7f, 0xfe, 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x87, 0x20, 0, 0, 0, 0, 0, 0}}, // required mixer config
        {tuner_address, 0x0610, 0x40, 2, {0x88, 0x01, 0, 0, 0, 0, 0, 0}},
    };
    for (const auto &rec : init_writes) {
        const esp_err_t e = run_record(h, rec, false);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "E4000 init write reg=0x%02x result=%s",
                     static_cast<unsigned>(rec.data[0]), esp_rtl_sdr_err_to_name(e));
            return e;
        }
    }
    // Calibration must not inherit the previous stream's LNA/mixer gain.
    // run_e4000_tune restores the user's requested mode/gain before IQ starts.
    const esp_err_t baseline=run_e4000_gain(h,-10,false,nullptr);
    if (baseline!=ESP_OK) return baseline;
    ESP_LOGW(TAG, "E4000 tuner initialized experimentally; no hardware acceptance recorded");
    return ESP_OK;
}

// Diagnostic-only reads; disabled in production builds and other tuner paths.
static void trace_e4000_start_state(esp_rtl_sdr_handle *h, const char *stage)
{
#if CONFIG_ESP_RTL_SDR_E4000_START_TRACE
    if (h->profile != RtlProfileId::E4000) return;
#if CONFIG_ESP_RTL_SDR_E4000_START_TRACE_DELAY_ONLY
    // Approximate the measured 98 ms snapshot span plus transaction overhead.
    ESP_LOGI(TAG,"E4000_START_DELAY stage=%s delay_ms=110",stage);
    vTaskDelay(pdMS_TO_TICKS(110));
    return;
#endif
    for (const auto &r : kBlogV3TunerRepeaterOn) {
        if (run_record(h,r,false)!=ESP_OK) {
            ESP_LOGW(TAG,"E4000_START_REG stage=%s error=repeater",stage);
            return;
        }
    }
    const uint8_t regs[]={0x07,0x0d,0x10,0x11,0x12,0x14,0x15,0x16,0x17,
                          0x1a,0x20,0x21,0x24,0x29,0x2a,0x2b,0x2c,0x2d,0x70,0x71,0x78};
    const uint16_t address=tuner_i2c_value_for_handle(h);
    for (uint8_t reg : regs) {
        const RtlControlRecord pointer{address,0x0610,0x40,1,{reg}};
        uint8_t value=0;
        esp_err_t err=run_record(h,pointer,false);
        if (err==ESP_OK) err=ctrl_submit(h,0xc0,0,address,0x0600,nullptr,1,false,&value,1);
        ESP_LOGI(TAG,"E4000_START_REG stage=%s target=tuner reg=0x%02x value=0x%02x result=%d",
                 stage,reg,value,static_cast<int>(err));
        if (err!=ESP_OK) return;
    }
    const uint8_t pages[]={0,1,1,1,1,1};
    const uint8_t demod_regs[]={0x19,0x04,0x11,0x93,0x94,0xb1};
    for (size_t i=0;i<std::size(pages);++i) {
        uint8_t value=0;
        const esp_err_t err=ctrl_submit(h,0xc0,0,
            static_cast<uint16_t>((demod_regs[i]<<8)|0x20),pages[i],nullptr,1,false,&value,1);
        ESP_LOGI(TAG,"E4000_START_REG stage=%s target=demod page=%u reg=0x%02x value=0x%02x result=%d",
                 stage,pages[i],demod_regs[i],value,static_cast<int>(err));
        if (err!=ESP_OK) return;
    }
#else
    (void)h;(void)stage;
#endif
}

static esp_err_t run_init_table(esp_rtl_sdr_handle *h)
{
    ESP_LOGI(TAG, "init begin profile=%s records=%u", rtl_profile_name(h->profile),
             static_cast<unsigned>(std::size(kRtlInitTransfers)));
    const RtlTunerDriver *driver = rtl_tuner_driver_for_profile(h->profile);
    if (driver != nullptr) {
        // Only the shared RTL2832U demodulator prefix is safe to reuse.
        // New tuner drivers own their tuner initialization; legacy profiles
        // continue through the existing, unchanged profile-specific table.
        for (size_t i = 0; i < kDemodBringupRecordCount; ++i) {
            const esp_err_t e = run_record(h, kRtlInitTransfers[i], false);
            if (e != ESP_OK) {
                ESP_LOGE(TAG, "%s demod init failed record=%u result=%s",
                         driver->name, static_cast<unsigned>(i), esp_rtl_sdr_err_to_name(e));
                return e;
            }
        }
        trace_e4000_start_state(h,"after_demod_init");
        if (driver->initialize != nullptr) {
            const esp_err_t e = driver->initialize(h);
            if (e != ESP_OK) return e;
        }
        trace_e4000_start_state(h,"after_tuner_init");
        // The shared prefix holds the USB FIFO in reset. Release it even when
        // acquisition metadata is disabled; E4000 PC capture frames 1887/1889.
        constexpr size_t count = std::size(kRtlInitTransfers);
        for (size_t i = count - 2; i < count; ++i) {
            const esp_err_t e = run_record(h, kRtlInitTransfers[i], false);
            if (e != ESP_OK) return e;
        }
        return ESP_OK;
    }
    size_t skipped = 0;
    for (size_t i = 0; i < std::size(kRtlInitTransfers); ++i) {
        if (!rtl_profile_allows_init_record(h->profile, kRtlInitTransfers[i])) {
            skipped++;
            continue;
        }
        const bool stall = i >= kRtlInitExpectedStallFirst && i <= kRtlInitExpectedStallLast;
        esp_err_t e = run_record(h, kRtlInitTransfers[i], stall);
        if (e != ESP_OK) {
            ESP_LOGE(TAG,
                     "init failed profile=%s record=%u value=0x%04x index=0x%04x result=%s",
                     rtl_profile_name(h->profile), static_cast<unsigned>(i),
                     static_cast<unsigned>(kRtlInitTransfers[i].value),
                     static_cast<unsigned>(kRtlInitTransfers[i].index),
                     esp_rtl_sdr_err_to_name(e));
            return e;
        }
    }
    ESP_LOGI(TAG, "init complete profile=%s skipped_v4_board=%u",
             rtl_profile_name(h->profile), static_cast<unsigned>(skipped));
    return ESP_OK;
}

static esp_err_t run_sample_rate(esp_rtl_sdr_handle *h, uint32_t sample_rate_sps)
{
    uint32_t exact = sample_rate_sps;
    if (!esp_rtl_sdr_quantize_sample_rate(sample_rate_sps, &exact)) {
        return ESP_RTL_SDR_ERR_BAD_RATE;
    }
    /* Register value, not the realized ratio. quantize() already folded the
     * bit-27 mirror into `exact`. Masking again clears bit 28, which is what
     * demod bytes 0x9f..0xa2 store; the silicon mirrors bit 27 itself. */
    const uint32_t ratio = resampler_ratio_register(exact);
    const RtlTunerDriver *driver = rtl_tuner_driver_for_profile(h->profile);
    for (size_t i = kRtlSampleRateFirst; i <= kRtlSampleRateLast; ++i) {
        if (driver != nullptr && driver->allows_sample_rate_record != nullptr &&
            !driver->allows_sample_rate_record(i)) {
            continue;
        }
        RtlControlRecord rec = kRtlInitTransfers[i];
        if (i == kRtlSampleRateRatioHighIndex) {
            rec.data[0] = static_cast<uint8_t>(ratio >> 24);
            rec.data[1] = static_cast<uint8_t>(ratio >> 16);
        } else if (i == kRtlSampleRateRatioLowIndex) {
            rec.data[0] = static_cast<uint8_t>(ratio >> 8);
            rec.data[1] = static_cast<uint8_t>(ratio);
        }
        esp_err_t e = run_record(h, rec, false);
        if (e != ESP_OK) {
            h->tuner_reg_known = 0;
            return e;
        }
    }
    /* Experimental readback: page 1, individual resampler bytes 0x9f..0xa2.
     * Read each byte separately so host endianness cannot mask a mismatch. */
    uint32_t observed = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t value = 0;
        const esp_err_t err = ctrl_submit(h, 0xc0, 0,
            static_cast<uint16_t>(((0x9fu + i) << 8) | 0x20u), 1,
            nullptr, 1, false, &value, 1);
        if (err != ESP_OK) {
            RTL_LOGW(h, "rate readback failed sps=%u reg=0x%02x err=%s",
                     static_cast<unsigned>(exact), 0x9fu + i, esp_err_to_name(err));
            return ESP_OK;  // Diagnostic only; preserve the stream-start result.
        }
        observed = (observed << 8) | value;
    }
    RTL_LOGI(h, "rate readback sps=%u expected=0x%08x actual=0x%08x match=%u",
             static_cast<unsigned>(exact), static_cast<unsigned>(ratio),
             static_cast<unsigned>(observed), static_cast<unsigned>(observed == ratio));
    return ESP_OK;
}

static esp_err_t run_records(esp_rtl_sdr_handle *h, const RtlControlRecord *tab, size_t n);

static esp_err_t run_profile_demod_if_restore(esp_rtl_sdr_handle *h)
{
    const uint32_t demod_if_hz = rtl_profile_demod_if_restore_hz(h->profile);
    if (demod_if_hz == 0) {
        return ESP_OK;
    }
    /* Time these separately from the tuner writes. Every one of the 22
     * tuner records in run_tune() costs a uniform ~6.85 ms - too slow for
     * a USB control transfer and too uniform to be per-register device
     * work. These are 2832U demod writes that do NOT pass through the I2C
     * repeater, so if they are fast the repeater is the cost and the fix
     * is fewer tuner writes, not lower latency. */
    const int64_t t_if0 = esp_timer_get_time();
    for (size_t i = kRtlStandardIfFirst; i <= kRtlStandardIfLast; ++i) {
        esp_err_t e = run_record(h, kRtlInitTransfers[i], false);
        if (e != ESP_OK) {
            return e;
        }
    }
    ESP_LOGI(TAG, "demod IF restore profile=%s pll_if_hz=%u demod_if_hz=%u applied=1 records=%u",
             rtl_profile_name(h->profile),
             static_cast<unsigned>(rtl_profile_pll_if_offset_hz(h->profile)),
             static_cast<unsigned>(demod_if_hz),
             static_cast<unsigned>(kRtlStandardIfLast - kRtlStandardIfFirst + 1));
    {
        const int64_t d = esp_timer_get_time() - t_if0;
        const size_t n_if = kRtlStandardIfLast - kRtlStandardIfFirst + 1;
        RTL_LOGD(h, "demod IF records: n=%u total_us=%lld per_us=%lld (no tuner I2C)",
                 (unsigned)n_if, (long long)d, (long long)(d / (n_if ? n_if : 1)));
    }
    return ESP_OK;
}

static esp_err_t run_v3_direct_tune(esp_rtl_sdr_handle *h, uint32_t frequency_hz)
{
    const uint32_t nco =
        rtl_profile_v3_direct_nco_word(frequency_hz, h->freq_correction_ppm);
    const RtlControlRecord records[] = {
        {0x0120, 0x0011, 0x40, 1, {0x10, 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
        {0x1920, 0x0011, 0x40, 1,
         {static_cast<uint8_t>(nco >> 16), 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
        {0x1a20, 0x0011, 0x40, 1,
         {static_cast<uint8_t>(nco >> 8), 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
        {0x1b20, 0x0011, 0x40, 1,
         {static_cast<uint8_t>(nco), 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
    };
    ESP_LOGI(TAG, "%s direct tune rf=%u Hz ppm=%d nco=%06x input=Q",
             rtl_profile_name(h->profile),
             static_cast<unsigned>(frequency_hz), static_cast<int>(h->freq_correction_ppm),
             static_cast<unsigned>(nco));
    return run_records(h, records, std::size(records));
}

static esp_err_t run_v3_enter_direct(esp_rtl_sdr_handle *h, uint32_t frequency_hz)
{
    for (size_t i = 0; i <= kRtlTunerCleanupLast; ++i) {
        esp_err_t err = run_record(h, kRtlCleanupTransfers[i], false);
        if (err != ESP_OK) {
            return err;
        }
    }
    esp_err_t err = run_records(h, kBlogV3DirectEnable, std::size(kBlogV3DirectEnable));
    if (err == ESP_OK) {
        err = run_v3_direct_tune(h, frequency_hz);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "%s RF mode NORMAL_TUNER -> DIRECT_SAMPLING_Q",
                 rtl_profile_name(h->profile));
    }
    return err;
}

static esp_err_t apply_rtl_agc_records(esp_rtl_sdr_handle *h, bool enable);
static esp_err_t apply_r820t2_gain_records(esp_rtl_sdr_handle *h, int tenth_db,
                                           int *applied_tenth);
static esp_err_t apply_tuner_agc_auto_records(esp_rtl_sdr_handle *h);

static esp_err_t run_v3_tuner_reinit(esp_rtl_sdr_handle *h)
{
    for (size_t i = kRtlTunerReinitFirst; i <= kRtlTunerReinitLast; ++i) {
        esp_err_t err = run_record(h, kRtlInitTransfers[i], false);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

/* Reinit resets 05/07 to 83/75. Restore an explicitly applied gain mode before native IQ resumes,
 * rather than reporting a stale gain. This must run only once the I2C repeater has been switched
 * back on (kBlogV3TunerRepeaterOn after the reinit and demod IF restore): written inside the reinit
 * itself it is STALLed, which made every start after a manual gain fail on the Nooelec. */
static esp_err_t run_nooelec_gain_restore(esp_rtl_sdr_handle *h)
{
    if (h->profile != RtlProfileId::NooelecSmartV5) return ESP_OK;
    if (h->gain_mode == ESP_RTL_SDR_GAIN_MODE_MANUAL) {
        return apply_r820t2_gain_records(h, h->gain_tenth_db, &h->gain_tenth_db);
    }
    if (h->tuner_auto_applied) return apply_tuner_agc_auto_records(h);
    return ESP_OK;
}

static esp_err_t run_v3_leave_direct(esp_rtl_sdr_handle *h)
{
    esp_err_t err = run_records(h, kBlogV3TunerRepeaterOn,
                                std::size(kBlogV3TunerRepeaterOn));
    if (err == ESP_OK) {
        err = run_v3_tuner_reinit(h);
    }
    if (err != ESP_OK) {
        return err;
    }
    err = run_profile_demod_if_restore(h);
    if (err == ESP_OK) {
        err = run_records(h, kBlogV3DirectDisable, std::size(kBlogV3DirectDisable));
    }
    return err;
}

static bool profile_has_hf_direct_route(RtlProfileId profile)
{
    return profile == RtlProfileId::BlogV4L || profile == RtlProfileId::BlogV4;
}

/* V4L/V4: tune this RF directly on the tuner (no 28.8 MHz upconverter). The
 * upconverter's LO harmonic folds strong MW (f) onto 28.8 MHz - f, which puts
 * AM broadcast stations on CB channels; the direct input avoids that. */
static bool hf_direct_route(const esp_rtl_sdr_handle *h, uint32_t rf_hz)
{
    if (h == nullptr || !profile_has_hf_direct_route(h->profile)) return false;
    const uint32_t floor_hz = h->hf_direct_min_hz.load();
    return floor_hz != 0 && rf_hz >= floor_hz && rf_hz < ESP_RTL_SDR_XTAL_HZ;
}

static esp_err_t run_e4000_masked_write(esp_rtl_sdr_handle *h, uint8_t reg,
                                       uint8_t mask, uint8_t bits)
{
    const uint16_t address = tuner_i2c_value_for_handle(h);
    const RtlControlRecord pointer{address,0x0610,0x40,1,{reg}};
    esp_err_t err=run_record(h,pointer,false);
    if (err!=ESP_OK) return err;
    uint8_t previous=0;
    err=ctrl_submit(h,0xc0,0,address,0x0600,nullptr,1,false,&previous,1);
    if (err!=ESP_OK) return err;
    const RtlControlRecord write{address,0x0610,0x40,2,
        {reg,static_cast<uint8_t>((previous & ~mask) | (bits & mask))}};
    err=run_record(h,write,false);
    if (err!=ESP_OK) return err;
    // Verify the physical field before reporting gain applied.
    err=run_record(h,pointer,false);
    if (err!=ESP_OK) return err;
    uint8_t observed=0;
    err=ctrl_submit(h,0xc0,0,address,0x0600,nullptr,1,false,&observed,1);
    if (err!=ESP_OK) return err;
    ESP_LOGI(TAG,"E4000_GAIN_REG reg=0x%02x before=0x%02x expected=0x%02x observed=0x%02x mask=0x%02x",
             reg,previous,write.data[1],observed,mask);
    return (observed & mask)==(bits & mask) ? ESP_OK : ESP_FAIL;
}

static esp_err_t run_e4000_gain(esp_rtl_sdr_handle *h, int requested, bool automatic,
                               int *applied)
{
    // First-party captured mode fields; preserve every unrelated register bit.
    esp_err_t err=ESP_OK;
    for (const auto &record : kBlogV3TunerRepeaterOn) {
        err=run_record(h,record,false);
        if (err!=ESP_OK) break;
    }
    // Restore the first-party PC IF baseline, not inherited AGC/retune state.
    if (err==ESP_OK) err=run_e4000_masked_write(h,0x1a,0x1f,automatic ? 0x19 : 0x10);
    if (err==ESP_OK) err=run_e4000_masked_write(h,0x20,0x01,automatic ? 0x01 : 0x00);
    if (err==ESP_OK) err=run_e4000_masked_write(h,0x16,0x7f,0x01);
    if (err==ESP_OK) err=run_e4000_masked_write(h,0x17,0x3f,0x12);
    const auto &step=e4000::kGainSteps[e4000::nearest_gain_index(requested)];
    if (!automatic) {
        if (err==ESP_OK) err=run_e4000_masked_write(h,0x14,0x0f,step.lna);
        if (err==ESP_OK) err=run_e4000_masked_write(h,0x15,0x01,step.mixer);
    }
    if (err!=ESP_OK && h->streaming) {
        h->streaming=false;
        h->control_mailbox.close();
        h->pause_resubmit=true;
        h->state=ESP_RTL_SDR_STATE_FAULT;
        set_error_unlocked(h,ESP_RTL_SDR_ERR_FAULT);
    }
    if (err==ESP_OK && applied && !automatic) *applied=step.tenth_db;
    return err;
}

static esp_err_t run_e4000_set_zero_if(esp_rtl_sdr_handle *h, uint32_t nco_word = 0)
{
    // Experimental dual-ADC composition; provenance and hardware gate: docs/E4000_EXPERIMENTAL.md.
    const RtlControlRecord records[] = {
        {0xb120, 0x0011, 0x40, 1, {0x1b, 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
        {0x0820, 0x0010, 0x40, 1, {0xcd, 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
        {0x1920, 0x0011, 0x40, 1, {static_cast<uint8_t>(nco_word >> 16), 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
        {0x1a20, 0x0011, 0x40, 1, {static_cast<uint8_t>(nco_word >> 8), 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
        {0x1b20, 0x0011, 0x40, 1, {static_cast<uint8_t>(nco_word), 0, 0, 0, 0, 0, 0, 0}},
        {0x0120, 0x000a, 0xc0, 1, {0, 0, 0, 0, 0, 0, 0, 0}},
    };
    for (const auto &rec : records) {
        const esp_err_t err = run_record(h, rec, false);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t run_e4000_tune(esp_rtl_sdr_handle *h, uint32_t frequency_hz)
{
    if (h == nullptr || !rtl_profile_supports_rf_hz(RtlProfileId::E4000, frequency_hz)) {
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }
    e4000::OffsetPlan offset{};
    if (!e4000::make_offset_plan(frequency_hz, h->e4000_rate_sps,
                                h->e4000_offset_requested, &offset)) {
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }
    // Preserve the existing correction of requested RF. Scaling the shifted
    // LO instead would introduce an extra offset*ppm error after hardware DDC.
    const uint32_t corrected_hz =
        apply_freq_correction_hz(frequency_hz, h->freq_correction_ppm) - offset.offset_hz;
    e4000::PllPlan plan{};
    if (!e4000::make_pll_plan(corrected_hz,
                              static_cast<uint32_t>(rtl_profile_pll_xtal_hz(h->profile)), &plan)) {
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }
    // Once controls begin, a failed live transaction can leave NCO, filters
    // and PLL inconsistent. Never resume IQ carrying the old frequency label.
    struct TuneGuard {
        esp_rtl_sdr_handle *handle;
        bool committed = false;
        ~TuneGuard() {
            if (!committed && handle->streaming) {
                handle->streaming = false;
                handle->control_mailbox.close();
                handle->pause_resubmit = true;
                handle->state = ESP_RTL_SDR_STATE_FAULT;
                set_error_unlocked(handle, ESP_RTL_SDR_ERR_FAULT);
            }
        }
    } guard{h};
    esp_err_t err = ESP_OK;
    // The shared sample-rate path can touch demod state; explicitly reopen
    // the RTL2832U I2C repeater before every E4000 retune.
    for (const auto &rec : kBlogV3TunerRepeaterOn) {
        err = run_record(h, rec, false);
        if (err != ESP_OK) return err;
    }
    err = run_e4000_set_zero_if(h, offset.nco_word);
    if (err != ESP_OK) return err;

    if (offset.offset_hz != 0 || h->e4000_offset_applied_hz != 0) {
        const uint16_t address = tuner_i2c_value_for_handle(h);
        const RtlControlRecord filters[] = {
            {address, 0x0610, 0x40, 2, {0x11, offset.filter2}},
            {address, 0x0610, 0x40, 2, {0x12, offset.filter3}},
        };
        for (const auto &rec : filters) {
            err = run_record(h, rec, false);
            if (err != ESP_OK) return err;
        }
    }

    const uint8_t band_bits = static_cast<uint8_t>(static_cast<uint8_t>(plan.band) << 1);
    const uint8_t divider = static_cast<uint8_t>(
        plan.divider_code | (plan.three_phase_mixing ? 0x08u : 0x00u));
    const uint16_t tuner_address = tuner_i2c_value_for_handle(h);
    const RtlControlRecord writes[] = {
        {tuner_address, 0x0610, 0x40, 2, {0x07, band_bits, 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x78, plan.bias_register, 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x10, plan.rf_filter_code, 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x0d, divider, 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x09, plan.integer_divider, 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x0a, static_cast<uint8_t>(plan.fractional_divider & 0xffu), 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x0b, static_cast<uint8_t>(plan.fractional_divider >> 8), 0, 0, 0, 0, 0, 0}},
        {tuner_address, 0x0610, 0x40, 2, {0x0e, 0x05, 0, 0, 0, 0, 0, 0}}, // auto-calibrate VCO
        {tuner_address, 0x0610, 0x40, 2, {0x29, 0x01, 0, 0, 0, 0, 0, 0}}, // request frequency-specific DC calibration
    };
    for (const auto &rec : writes) {
        err = run_record(h, rec, false);
        if (err != ESP_OK) return err;
    }

    int applied_gain=h->gain_tenth_db;
    err=run_e4000_gain(h,h->gain_tenth_db,
                      h->gain_mode==ESP_RTL_SDR_GAIN_MODE_AUTO,&applied_gain);
    if (err!=ESP_OK) return err;
    h->gain_tenth_db=applied_gain;
    h->tuner_auto_applied=h->gain_mode==ESP_RTL_SDR_GAIN_MODE_AUTO;
    h->last_pll_if_hz = offset.offset_hz;
    h->last_lo_hz = corrected_hz;
    h->e4000_offset_applied_hz = offset.offset_hz;
    guard.committed = true;
    if (!plan.vco_in_nominal_range) {
        RTL_LOGW(h, "E4000 RF=%u Hz uses provisional VCO=%llu Hz outside nominal 2.6-3.9 GHz window",
                 static_cast<unsigned>(frequency_hz), static_cast<unsigned long long>(plan.vco_hz));
    }
    RTL_LOGI(h, "E4000 tune rf=%u corrected=%u band=%u div=%u phase3=%u "
                "z=%u x=%u rf_filter=%u vco=%llu nominal=%u",
             static_cast<unsigned>(frequency_hz), static_cast<unsigned>(corrected_hz),
             static_cast<unsigned>(plan.band), static_cast<unsigned>(plan.divider_code),
             plan.three_phase_mixing ? 1u : 0u,
             static_cast<unsigned>(plan.integer_divider),
             static_cast<unsigned>(plan.fractional_divider),
             static_cast<unsigned>(plan.rf_filter_code), static_cast<unsigned long long>(plan.vco_hz),
             plan.vco_in_nominal_range ? 1u : 0u);
    return ESP_OK;
}

static bool e4000_sample_rate_record_allowed(size_t index)
{
    return e4000::allows_sample_rate_record(index, kRtlSampleRateFirst);
}

const RtlTunerDriver *rtl_tuner_driver_for_profile(RtlProfileId profile)
{
    static const RtlTunerDriver e4000_driver = {
        "E4000",
        rtl_profile_tuner_i2c_value(RtlProfileId::E4000),
        e4000::kMinFrequencyHz,
        e4000::kMaxFrequencyHz,
        run_e4000_initialize_tuner,
        run_e4000_tune,
        e4000_sample_rate_record_allowed,
    };
    return profile == RtlProfileId::E4000 ? &e4000_driver : nullptr;
}

/**
 * Program R828D PLL for *user RF* frequency_hz.
 * Blog V4 HF (public): RF < 28.8 MHz is upconverted by 28.8 MHz before the tuner.
 * User-facing metrics keep RF; only the PLL pack uses tuner_hz.
 */
static esp_err_t run_tune(esp_rtl_sdr_handle *h, uint32_t frequency_hz,
                          uint32_t tuner_if_hz = 0)
{
    const RtlProfileId profile = h != nullptr ? h->profile : RtlProfileId::BlogV4;
    const RtlTunerDriver *driver = h != nullptr ? rtl_tuner_driver_for_profile(profile) : nullptr;
    if (driver != nullptr && driver->tune != nullptr) {
        if (frequency_hz < driver->min_rf_hz || frequency_hz > driver->max_rf_hz) {
            ESP_LOGW(TAG, "tuner %s rejects rf=%u", driver->name,
                     static_cast<unsigned>(frequency_hz));
            return ESP_RTL_SDR_ERR_BAD_FREQ;
        }
        return driver->tune(h, frequency_hz);
    }
    if (h != nullptr && !rtl_profile_supports_rf_hz(profile, frequency_hz)) {
        ESP_LOGW(TAG, "profile %s rejects rf=%u",
                 rtl_profile_name(profile), static_cast<unsigned>(frequency_hz));
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }
    const bool hf_direct = hf_direct_route(h, frequency_hz);
    const uint32_t tuner_base =
        rtl_profile_tuner_frequency_hz(profile, frequency_hz, hf_direct);
    const uint32_t tune_hz =
        apply_freq_correction_hz(tuner_base, h != nullptr ? h->freq_correction_ppm.load() : 0);
    uint8_t r16_setup = 0, r16_active = 0, r20 = 0, r21 = 0, r22 = 0;
    const double xtal_hz = rtl_profile_pll_xtal_hz(profile);
    const double if_offset_hz = tuner_if_hz != 0 ? static_cast<double>(tuner_if_hz)
                                                  : rtl_profile_pll_if_offset_hz(profile);
#if CONFIG_ESP_RTL_SDR_P1
    if (h && h->ep0_selected_plan && h->ep0_selected_plan->rf == frequency_hz) {
        const auto &p=*h->ep0_selected_plan;
        if (p.tuner_hz!=tune_hz || p.if_hz!=if_offset_hz) return ESP_ERR_INVALID_STATE;
        r16_setup=p.pll[0]; r16_active=p.pll[1];
        r20=p.pll[2]; r21=p.pll[3]; r22=p.pll[4];
        ++h->ep0_plan_hits;
    } else
#endif
    if (!encode_r820_pll(tune_hz, xtal_hz, if_offset_hz, &r16_setup, &r16_active, &r20, &r21,
                         &r22)) {
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }
    const bool hf = (rtl_profile_device_capabilities(profile) &
                     ESP_RTL_SDR_CAP_HF_UPCONVERTER) != 0 &&
                    esp_rtl_sdr_frequency_uses_hf_upconverter(frequency_hz) && !hf_direct;
    ESP_LOGI(TAG,
             "tune rf=%u Hz tuner=%u Hz ppm=%d hf_upconv=%d r16=%02x/%02x r20=%02x r21=%02x r22=%02x pll_if_hz=%u",
             static_cast<unsigned>(frequency_hz), static_cast<unsigned>(tune_hz),
             h != nullptr ? static_cast<int>(h->freq_correction_ppm) : 0, hf ? 1 : 0, r16_setup,
              r16_active, r20, r21, r22, static_cast<unsigned>(if_offset_hz));
    if (h != nullptr) {
        h->last_pll_if_hz = static_cast<uint32_t>(if_offset_hz + 0.5);
        h->last_lo_hz = r820t2::lo_hz(tune_hz, if_offset_hz);
    }
    /* The R820T2 RF mux and tracking filter follow the LO actually programmed (issue #25); the V4L above 28.8 MHz
     * switches on the same rows (our 2026-10-01 captures). */
    const r820t2::Band *band = nullptr;
    if (r820t2::profile_uses_band_select(profile) || r820t2::v4l_uses_band_select(profile, frequency_hz)) {
        band = &r820t2::band_for_lo_hz(r820t2::lo_hz(tune_hz, if_offset_hz));
    }
#if CONFIG_ESP_RTL_SDR_P1
    const bool program_tune = ep0_eligible(h);
    rtl_ep0::Program program{};
    uint32_t projected_known = h->tuner_reg_known;
    uint8_t projected[32];
    if (program_tune) std::memcpy(projected,h->tuner_reg_val,sizeof(projected));
#endif
    uint32_t rec_us[std::size(kRtlFinalTuneTemplate)] = {0};
    int skipped = 0;
    for (size_t i = 0; i < std::size(kRtlFinalTuneTemplate); ++i) {
        RtlControlRecord rec = kRtlFinalTuneTemplate[i];
        if (profile == RtlProfileId::BlogV4L &&
            !measured_v4l_patch_tune_record(frequency_hz, i, rec, hf_direct)) {
            rec_us[i] = 0;
            skipped++;
            continue;
        }
        if (band != nullptr) {
            r820t2::patch_record(*band, rec);
        }
        if (profile == RtlProfileId::NooelecSmartV5 && i == 6) {
            /* Older V4 template writes manual 0c=68 on every tune. Preserve
             * Nooelec's captured cold f0 or explicitly applied AUTO 6b. */
            rec.data[1] = h->tuner_auto_applied ? 0x6b :
                h->gain_mode == ESP_RTL_SDR_GAIN_MODE_MANUAL ? 0x68 : 0xf0;
        }
        if (i == 3 || i == 7) {
            rec.data[1] = r16_setup;
        }
        if (i == 12) {
            rec.data[1] = r16_active;
        }
        if (i == 13) {
            rec.data[1] = r20;
        }
        if (i == 15) {
            rec.data[1] = r22;
        }
        if (i == 16) {
            rec.data[1] = r21;
        }
        /* Skip a tuner write whose value is already in the register.
         *
         * Only 0x40 / length-2 records are tuner register writes. The
         * length-1 pointer writes and the 0xc0 PLL-lock reads are always
         * run: a read has no cached value and the pointer write is what
         * makes the following read address register 0. */
#if CONFIG_ESP_RTL_SDR_P1
        if (program_tune) {
            const auto mapped = map_tuner_record_for_profile(h,rec);
            // The template contains repeated writes to the same register. Simulate
            // their successful prefix locally; publish the shadow only on success.
            if (mapped.request_type==0x40 && mapped.index==0x0610 && mapped.length==2 && mapped.data[0]<32) {
                const unsigned reg=mapped.data[0];
                if ((projected_known & (1u<<reg)) && projected[reg]==mapped.data[1]) continue;
                projected_known |= 1u<<reg;
                projected[reg]=mapped.data[1];
            }
            if (!program.append(mapped)) return ESP_ERR_INVALID_SIZE;
            continue;
        }
#endif
        if (rec.request_type == 0x40 && rec.length == 2 && rec.data[0] < 32) {
            const uint8_t reg = rec.data[0];
            if ((h->tuner_reg_known & (1u << reg)) != 0 &&
                h->tuner_reg_val[reg] == rec.data[1]) {
                rec_us[i] = 0;
                skipped++;
                continue;
            }
        }
        const int64_t t_rec0 = esp_timer_get_time();
        esp_err_t e = run_record(h, rec, false);
        rec_us[i] = (uint32_t)(esp_timer_get_time() - t_rec0);
        if (e != ESP_OK) {
            return e;
        }
    }
#if CONFIG_ESP_RTL_SDR_P1
    if (program_tune) {
        const auto result=ep0_execute(h,program);
        h->tuner_reg_known=result==ESP_OK ? projected_known : 0;
        if (result==ESP_OK) std::memcpy(h->tuner_reg_val,projected,sizeof(projected));
        return result;
    }
#endif
    {
        /* Per-record timing. run_profile_tune() is 90% of a hot retune
         * (171 of 190 ms) and the retune blanks the stream, so it is paid
         * in lost samples. 22 records at ~7.8 ms each is far slower than a
         * USB control transfer should be, and bus load is not the cause:
         * with the other two receivers stopped the retune was unchanged. */
        char tbuf[200];
        int toff = 0;
        for (size_t i = 0; i < std::size(kRtlFinalTuneTemplate) &&
             toff < (int)sizeof(tbuf) - 8; ++i) {
            toff += snprintf(tbuf + toff, sizeof(tbuf) - (size_t)toff, "%u%s",
                             (unsigned)rec_us[i],
                             (i + 1 < std::size(kRtlFinalTuneTemplate)) ? "," : "");
        }
        RTL_LOGD(h, "tune record us: %s (skipped %d of %u)", tbuf, skipped, (unsigned)std::size(kRtlFinalTuneTemplate));
    }
    return ESP_OK;
}

static esp_err_t run_profile_tune(esp_rtl_sdr_handle *h, uint32_t frequency_hz,
                                  uint32_t previous_frequency_hz,
                                  uint32_t tuner_if_hz = 0)
{
    const bool direct = rtl_profile_uses_v3_direct_sampling(h->profile, frequency_hz);
    const bool was_direct = previous_frequency_hz != 0 &&
                            rtl_profile_uses_v3_direct_sampling(h->profile,
                                                                previous_frequency_hz);
    if (direct) {
        return was_direct ? run_v3_direct_tune(h, frequency_hz)
                          : run_v3_enter_direct(h, frequency_hz);
    }
    if (was_direct) {
        esp_err_t err = run_v3_leave_direct(h);
        if (err != ESP_OK) {
            return err;
        }
        err = run_records(h, kBlogV3TunerRepeaterOn,
                          std::size(kBlogV3TunerRepeaterOn));
        if (err != ESP_OK) {
            return err;
        }
        err = run_nooelec_gain_restore(h);
        if (err != ESP_OK) {
            return err;
        }
        err = run_tune(h, frequency_hz, tuner_if_hz);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "%s RF mode DIRECT_SAMPLING_Q -> NORMAL_TUNER",
                     rtl_profile_name(h->profile));
        }
        return err;
    }
    /* The RTL2832U I2C repeater is needed for tuner writes at both 0x34
     * (V3c/V4L) and 0x74 (Blog V4). Re-assert it before every hot retune. */
    if (rtl_profile_tuner_i2c_value(h->profile) != 0) {
        const int64_t t_rep0 = esp_timer_get_time();
        const esp_err_t rep = run_records(h, kBlogV3TunerRepeaterOn,
                                          std::size(kBlogV3TunerRepeaterOn));
        RTL_LOGD(h, "repeater gate: n=%u total_us=%lld (2832U write, no tuner I2C)",
                 (unsigned)std::size(kBlogV3TunerRepeaterOn),
                 (long long)(esp_timer_get_time() - t_rep0));
        if (rep != ESP_OK) {
            RTL_LOGW(h, "tuner repeater enable failed: %s",
                     esp_rtl_sdr_err_to_name(rep));
            return rep;
        }
    }
    return run_tune(h, frequency_hz, tuner_if_hz);
}

/**
 * R828D triplexer input / band FE.
 * EP0 style: measured Blog V4 IR writes (0x0074/0x0610).
 * UHF block: existing measured path (ADS-B class).
 * HF / VHF: same IR envelope; reg values from measured init transitions
 * (0xa3 / 0xe3 / 0x83 families observed in kRtlInitTransfers).
 */
static esp_err_t run_records(esp_rtl_sdr_handle *h, const RtlControlRecord *tab, size_t n)
{
#if CONFIG_ESP_RTL_SDR_P1
    if (ep0_eligible(h) && n>=2 && n<=rtl_ep0::Program::capacity) {
        rtl_ep0::Program program{};
        for (size_t i=0;i<n;++i) {
            // Tuner shadow side effects belong to run_record. The tuner template
            // has its own equivalence path; keep other tuner groups synchronous.
            if (tab[i].index==0x0610 || !program.append(tab[i])) break;
        }
        if (program.count==n) {
            const auto err=ep0_execute(h,program);
            if (err!=ESP_OK) h->tuner_reg_known=0;
            return err;
        }
    }
#endif
    for (size_t i = 0; i < n; ++i) {
        esp_err_t err = run_record(h, tab[i], false);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static const char *frontend_band_name(MeasuredV4FrontendBand band)
{
    return band == MeasuredV4FrontendBand::HF
               ? "HF"
               : (band == MeasuredV4FrontendBand::UHF ? "UHF" : "VHF");
}

/** Apply one complete capture-derived route; caller owns any bulk-pause window. */
static esp_err_t run_band_frontend(esp_rtl_sdr_handle *h, uint32_t rf_hz,
                                   uint8_t raw_reg05, uint8_t reg07, uint8_t reg0c,
                                   bool bias_companion = false)
{
    /* Blog V4 Cable-2 / GPIO5 / Bias-T composition only. Other profiles skip. */
    if (h == nullptr || !rtl_profile_uses_v4_hf_routing(h->profile)) {
        if (h != nullptr) {
            h->frontend_applied_valid = false;
        }
        return ESP_OK;
    }
    const MeasuredV4FrontendPlan plan =
        measured_v4_frontend_plan(rf_hz, h->bias_tee_want, raw_reg05, hf_direct_route(h, rf_hz));
    const bool uhf = plan.band == MeasuredV4FrontendBand::UHF;
    const bool hf = plan.band == MeasuredV4FrontendBand::HF;
    /* Above 28.8 MHz the V4's RF mux and tracking filter follow the captured band rows (issue #51), keyed on the LO the
     * PLL is using; the measured HF route keeps its fixed values. */
    r820t2::V4Regs mux{static_cast<uint8_t>(uhf ? 0x28 : 0x20), static_cast<uint8_t>(uhf ? 0x68 : 0x2a),
                       static_cast<uint8_t>(hf || uhf ? 0x00 : 0x34)};
    /* The LO run_tune programmed already includes the ppm correction; fall back to RF plus the default IF only if no
     * tune has run on this handle yet. */
    const uint32_t lo_hz = h->last_lo_hz != 0
        ? h->last_lo_hz
        : rf_hz + static_cast<uint32_t>(rtl_profile_pll_if_offset_hz(h->profile) + 0.5);
    r820t2::v4_regs(rf_hz, lo_hz, &mux);
    const RtlControlRecord records[] = {
        measured_v4_ir_reg_write(0x17, mux.r17),
        measured_v4_ir_reg_write(0x1a, mux.r1a),
        measured_v4_ir_reg_write(0x1b, mux.r1b),
        measured_v4_ir_reg_write(0x06, plan.reg06),
        {0x3004, 0x0210, 0x40, 1, {plan.gpd, 0, 0, 0, 0, 0, 0, 0}},
        {0x3003, 0x0210, 0x40, 1, {plan.gpoe, 0, 0, 0, 0, 0, 0, 0}},
        {0x3001, 0x0210, 0x40, 1, {plan.gpo, 0, 0, 0, 0, 0, 0, 0}},
    };

    h->frontend_applied_valid = false;
    esp_err_t err = run_records(h, records, std::size(records));
    if (err == ESP_OK && bias_companion) {
        constexpr RtlControlRecord companion =
            {0x3000, 0x0210, 0x40, 1, {0x20, 0, 0, 0, 0, 0, 0, 0}};
        err = run_record(h, companion, false);
    }
    if (err == ESP_OK) {
        err = run_record(h, measured_v4_ir_reg_write(0x05, plan.reg05), false);
    }
    if (err == ESP_OK) {
        err = run_record(h, measured_v4_ir_reg_write(0x07, reg07), false);
    }
    if (err == ESP_OK) {
        err = run_record(h, measured_v4_ir_reg_write(0x0c, reg0c), false);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "front-end route failed rf=%u band=%s: %s",
                 static_cast<unsigned>(rf_hz), frontend_band_name(plan.band),
                 esp_rtl_sdr_err_to_name(err));
        return err;
    }

    h->tuner_reg05_low_bits = plan.reg05_low_bits;
    h->tuner_reg07 = reg07;
    h->frontend_applied = plan;
    h->frontend_applied_valid = true;
    ESP_LOGI(TAG,
             "front-end route rf=%u band=%s r6=%02x r5=%02x gpio=%02x bias=%d reg05_low=%02x",
             static_cast<unsigned>(rf_hz), frontend_band_name(plan.band), plan.reg06,
             plan.reg05, plan.gpo, plan.bias_tee ? 1 : 0, plan.reg05_low_bits);
    return ESP_OK;
}

static esp_err_t run_band_frontend(esp_rtl_sdr_handle *h, uint32_t rf_hz)
{
    if (h->profile == RtlProfileId::BlogV4L) {
        const auto plan = measured_v4l_frontend_plan(rf_hz, h->bias_tee_want,
                                                       h->tuner_reg05_low_bits,
                                                       hf_direct_route(h, rf_hz));
        const RtlControlRecord gpio[] = {
            {0x3004, 0x0210, 0x40, 1, {plan.gpd}},
            {0x3003, 0x0210, 0x40, 1, {plan.gpoe}},
            {0x3001, 0x0210, 0x40, 1, {plan.gpo}},
        };
        esp_err_t err = run_records(h, gpio, std::size(gpio));
        if (err == ESP_OK) {
            err = run_record(h, measured_v4_ir_reg_write(0x05, plan.reg05), false);
        }
        return err;
    }
    const bool uhf = measured_v4_frontend_band(rf_hz) == MeasuredV4FrontendBand::UHF;
    const uint8_t reg0c = (h->tuner_auto_applied || uhf) ? kMeasuredV4TunerAgcReg0c
                                                        : kMeasuredV4GainReg0c;
    return run_band_frontend(h, rf_hz, h->tuner_reg05_low_bits, h->tuner_reg07, reg0c);
}

/* Filter, PLL and demod IF are one paused-IQ operation. The vendor PC
 * captures prove matching controls at 2.4 MS/s, not analog passband. */
static esp_err_t run_bandwidth_program(esp_rtl_sdr_handle *h, uint32_t rf_hz,
                                       uint32_t previous_rf_hz,
                                       const MeasuredTunerBandwidthPlan &plan)
{
    bool left_direct = false;
    if (previous_rf_hz != 0 &&
        rtl_profile_uses_v3_direct_sampling(h->profile, previous_rf_hz)) {
        const esp_err_t leave = run_v3_leave_direct(h);
        if (leave != ESP_OK) return leave;
        previous_rf_hz = 0; /* already left Q-branch before filter writes */
        left_direct = true;
    }
    esp_err_t err = run_records(h, kBlogV3TunerRepeaterOn,
                                 std::size(kBlogV3TunerRepeaterOn));
    if (err == ESP_OK && left_direct) err = run_nooelec_gain_restore(h);
    if (err == ESP_OK) err = run_record(h, measured_v4_ir_reg_write(0x0a, plan.reg0a), false);
    if (err == ESP_OK) err = run_record(h, measured_v4_ir_reg_write(0x0b, plan.reg0b), false);
    if (err == ESP_OK) err = run_profile_tune(h, rf_hz, previous_rf_hz, plan.if_hz);
    if (err != ESP_OK) return err;
    RtlControlRecord demod_if[kMeasuredBandwidthDemodIfRecordCount];
    measured_bandwidth_demod_if_records(plan, demod_if);
    err = run_records(h, demod_if, std::size(demod_if));
    return err == ESP_OK ? run_band_frontend(h, rf_hz) : err;
}

/* On a failed live write, restore the saved RF/filter/PLL/IF before IQ resumes. */
static esp_err_t apply_bandwidth_transaction(esp_rtl_sdr_handle *h, uint32_t rf_hz,
                                               uint32_t width_hz)
{
    MeasuredTunerBandwidthPlan next{};
    if (!measured_tuner_bandwidth_plan(h->profile, rf_hz, width_hz, &next,
                                       hf_direct_route(h, rf_hz))) {
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    const auto previous = h->bandwidth_applied;
    const uint32_t previous_rf = h->bandwidth_applied_rf_hz;
    const uint32_t tune_from = h->frequency_hz;
    if (!h->bandwidth_applied_valid) {
        const esp_err_t err = run_bandwidth_program(h, rf_hz, tune_from, next);
        if (err != ESP_OK) {
            if (h->streaming) {
                h->state = ESP_RTL_SDR_STATE_FAULT;
                h->streaming = false;
                h->control_mailbox.close();
                h->pause_resubmit = true;
                set_error_unlocked(h, ESP_RTL_SDR_ERR_FAULT);
                return ESP_RTL_SDR_ERR_FAULT;
            }
            return err;
        }
    } else {
        esp_err_t write_error = ESP_OK;
        const auto outcome = rtl_bandwidth_commit(previous, next,
            [&](const MeasuredTunerBandwidthPlan &plan, bool applying_next) {
                const esp_err_t err = run_bandwidth_program(
                    h, applying_next ? rf_hz : previous_rf,
                    applying_next ? tune_from : rf_hz, plan);
                if (applying_next) write_error = err;
                return err;
            });
        if (outcome == RtlBandwidthCommitResult::Fault) {
            h->state = ESP_RTL_SDR_STATE_FAULT;
            h->streaming = false;
            h->control_mailbox.close();
            h->pause_resubmit = true;
            set_error_unlocked(h, ESP_RTL_SDR_ERR_FAULT);
            return ESP_RTL_SDR_ERR_FAULT;
        }
        if (outcome == RtlBandwidthCommitResult::RolledBack) {
            set_error_unlocked(h, write_error);
            return write_error;
        }
    }
    h->bandwidth_applied = next;
    h->bandwidth_applied_rf_hz = rf_hz;
    h->bandwidth_applied_valid = true;
    set_error_unlocked(h, ESP_OK);
    return ESP_OK;
}

static uint32_t frontend_rf_hz(const esp_rtl_sdr_handle *h)
{
    return h->frequency_hz != 0 ? h->frequency_hz.load() : h->preferred_frequency_hz.load();
}

static esp_err_t run_bias_gpio_records(esp_rtl_sdr_handle *h, bool enable)
{
    const RtlControlRecord records[] = {
        {0x3004, 0x0210, 0x40, 1, {0x06}},
        {0x3003, 0x0210, 0x40, 1, {0x19}},
        {0x3001, 0x0210, 0x40, 1, {static_cast<uint8_t>(enable ? 0x19 : 0x18)}},
    };
    return run_records(h, records, std::size(records));
}

/* Call under lifecycle/EP0 exclusion, while the USB client's event pump is
 * alive. A failed control write must not discard the state needed to retry. */
static esp_err_t clear_retained_bias(esp_rtl_sdr_handle *h)
{
    if (!h->bias_kept_across_stop) return ESP_OK;
    if (h->dev && !h->device_gone && (h->device_caps & ESP_RTL_SDR_CAP_BIAS_TEE) != 0) {
        const esp_err_t err = run_bias_gpio_records(h, false);
        if (err != ESP_OK && (!h->device_gone || h->ctrl_inflight.load(std::memory_order_acquire))) return err;
    }
    h->bias_kept_across_stop = false;
    rtl_profile_clear_bias_request(h->bias_tee_want);
    return ESP_OK;
}

static void run_cleanup_best_effort(esp_rtl_sdr_handle *h, bool skip_bias)
{
    if (h == nullptr) {
        return;
    }
    if ((h->device_caps & ESP_RTL_SDR_CAP_BIAS_TEE) != 0 && !skip_bias) {
        (void)run_bias_gpio_records(h, false);
    }
    if (h->profile == RtlProfileId::BlogV3 || h->profile == RtlProfileId::BlogV4L) {
        return;
    }
    if (h->profile != RtlProfileId::BlogV4) return;
    for (const auto &rec : kRtlCleanupTransfers) {
        (void)run_record(h, rec, true);
    }
}

/* -------------------------------------------------------------------------- */
/* Bulk + ring                                                                */
/* -------------------------------------------------------------------------- */

static esp_err_t ensure_acquisition(esp_rtl_sdr_handle *h)
{
    if (!h->acquisition_config.enabled || h->acquisition != nullptr) return ESP_OK;
    void *storage = heap_caps_malloc(sizeof(AcquisitionRuntime), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!storage) return ESP_ERR_NO_MEM;
    auto *runtime = new (storage) AcquisitionRuntime();
    if (!runtime->sidecar.ready()) { runtime->~AcquisitionRuntime(); free(storage); return ESP_ERR_NO_MEM; }
    if (!session_lock()) { runtime->~AcquisitionRuntime(); free(storage); return ESP_ERR_NO_MEM; }
    if (s_usb_session.next_receiver_id == UINT64_MAX) {
        session_unlock(); runtime->~AcquisitionRuntime(); free(storage); return ESP_ERR_INVALID_STATE;
    }
    runtime->receiver_id = ++s_usb_session.next_receiver_id;
    session_unlock();
    h->acquisition = runtime;
    RTL_LOGI(h, "acquisition metadata reserved %u internal bytes, plus 64 queue descriptors on the heap",
             static_cast<unsigned>(sizeof(*runtime)));
    return ESP_OK;
}

static esp_err_t run_acquisition_fifo_reset(esp_rtl_sdr_handle *h)
{
    if (!h->acquisition) return ESP_OK;
    // Reuse the final USB reset pair in our first-party initialization capture.
    // This is per-dongle USB buffer control, not a new tuner register sequence.
    constexpr size_t count = std::size(kRtlInitTransfers);
    static_assert(kRtlInitTransfers[count-2].value == 0x2148 &&
                  kRtlInitTransfers[count-2].data[0] == 0x10 && kRtlInitTransfers[count-2].data[1] == 0x02 &&
                  kRtlInitTransfers[count-1].value == 0x2148 &&
                  kRtlInitTransfers[count-1].data[0] == 0 && kRtlInitTransfers[count-1].data[1] == 0,
                  "capture-derived USB reset pair changed; review epoch fencing");
    return run_records(h, &kRtlInitTransfers[count-2], 2);
}

static bool acquisition_epoch(esp_rtl_sdr_handle *h, uint32_t reason, bool certain = true,
                              const esp_rtl_sdr_retune_timing_t *timing = nullptr)
{
    if (h->device_gone || (reason != ESP_RTL_SDR_ACQ_START && !h->streaming)) certain = false;
#if CONFIG_ESP_RTL_SDR_P1
    if (!certain || reason!=ESP_RTL_SDR_ACQ_RETUNE) {
        for (auto &invalid : h->ep0_plan_invalid) invalid=true;
    }
#endif
    h->control_configuration_certain = certain;
    auto *a = h->acquisition;
    if (!a) return true;
    portENTER_CRITICAL(&a->mux);
    // Detach publishes device_gone before interrupting this same timeline.
    // Never start a new certain epoch after an observed detach/fault.
    if (h->device_gone || (reason != ESP_RTL_SDR_ACQ_START && !h->streaming)) certain = false;
    a->configuration_certain = certain;
    h->control_configuration_certain = certain;
    if (!certain) reason |= ESP_RTL_SDR_ACQ_CONTROL_FAILED;
    const bool ok = a->timeline.begin(a->receiver_id, certain ? h->frequency_hz.load() : 0,
                                     h->requested_sample_rate_sps.load(), h->sample_rate_sps, h->freq_correction_ppm, reason,
                                     h->acquisition_config.settling_guard_us, timing);
    portEXIT_CRITICAL(&a->mux);
    if (!ok) { h->streaming = false; h->control_configuration_certain = false; h->control_mailbox.close(); h->state = ESP_RTL_SDR_STATE_FAULT; }
    return ok;
}

static void acquisition_interrupt(esp_rtl_sdr_handle *h, uint32_t reason)
{
    auto *a = h->acquisition;
    if (!a) return;
    portENTER_CRITICAL(&a->mux);
    a->timeline.interrupt(reason);
    portEXIT_CRITICAL(&a->mux);
}

static void acquisition_discard(esp_rtl_sdr_handle *h, uint32_t reason)
{
    auto *a = h->acquisition;
    if (!a) return;
    portENTER_CRITICAL(&a->mux);
    a->timeline.discard(reason);
    portEXIT_CRITICAL(&a->mux);
}


/* Defined below; bulk_cb's read-only fast path fills the ring directly. */
static void pull_ring_push(esp_rtl_sdr_handle *h, const uint8_t *data, size_t bytes,
                           const esp_rtl_sdr_sample_meta_t *metadata = nullptr);

static void retire_bulk_urb(esp_rtl_sdr_handle *h)
{
    // Publish retirement only after the callback's last use of the semaphore.
    ++h->progress.retirement;
    xSemaphoreGive(h->bulk_done_sem);
    h->live_urbs.fetch_sub(1, std::memory_order_acq_rel);
}

static void bulk_note_completion_error(esp_rtl_sdr_handle *h, usb_transfer_t *xfer)
{
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) h->progress.successful_completion.mark(now_ms());
    else if (xfer->status == USB_TRANSFER_STATUS_CANCELED) ++h->progress.canceled_completion;
    else ++h->progress.failed_completion;
    if (xfer->status != USB_TRANSFER_STATUS_COMPLETED &&
        h->streaming && !h->device_gone &&
        (xfer->status != USB_TRANSFER_STATUS_CANCELED || !h->pause_resubmit)) {
        // A failed transfer is never submitted again from the callback.
        h->ep_stall_recover = true;
    }
}

static void bulk_resubmit_or_retire(esp_rtl_sdr_handle *h, usb_transfer_t *xfer)
{
    if (h->streaming && !h->pause_resubmit && !h->device_gone && !h->ep_stall_recover &&
        xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        const esp_err_t err = usb_host_transfer_submit(xfer);
        if (err == ESP_OK) { h->progress.submit.mark(now_ms()); return; } // same ownership
        ++h->progress.failed_submit;
        RTL_LOGW(h, "bulk resubmit failed: %s; scheduling EP recovery", esp_err_to_name(err));
        acquisition_interrupt(h, ESP_RTL_SDR_ACQ_USB_ERROR);
        h->ep_stall_recover = true;
    }
    retire_bulk_urb(h);
}

static void bulk_cb(usb_transfer_t *xfer)
{
    auto *h = static_cast<esp_rtl_sdr_handle *>(xfer->context);
    if (h == nullptr) {
        return;
    }

    const uint32_t progress_now = now_ms();
    h->progress.completion.mark(progress_now);
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED && xfer->actual_num_bytes >= 2)
        h->progress.iq.mark(progress_now);
    bulk_note_completion_error(h, xfer);
    esp_rtl_sdr_sample_meta_t observed{};
    if (h->acquisition) {
        if ((xfer->status != USB_TRANSFER_STATUS_COMPLETED && xfer->status != USB_TRANSFER_STATUS_CANCELED) ||
            (xfer->status == USB_TRANSFER_STATUS_CANCELED && h->streaming && !h->pause_resubmit && !h->device_gone))
            acquisition_interrupt(h, ESP_RTL_SDR_ACQ_USB_ERROR);
        if (xfer->status == USB_TRANSFER_STATUS_COMPLETED && xfer->actual_num_bytes > 0) {
            auto *a = h->acquisition;
            const size_t bytes = static_cast<size_t>(xfer->actual_num_bytes);
            portENTER_CRITICAL(&a->mux);
            if (bytes & 1) a->timeline.interrupt(ESP_RTL_SDR_ACQ_USB_ERROR);
            observed = a->timeline.observe(bytes, esp_timer_get_time());
            portEXIT_CRITICAL(&a->mux);
            observed.quality = rtl_acq::quality(xfer->data_buffer, bytes, h->acquisition_config.quality_stride_pairs);
            rtl_acq::clock_estimate(observed, h->acquisition_config);
            observed.device_id = h->logical_index;
            observed.usb_addr = h->open_addr;
            if (bytes != h->bulk_len) observed.flags |= ESP_RTL_SDR_ACQ_SHORT_TRANSFER;
            if ((bytes & 1) || observed.sample_count != bytes/2) {
                h->streaming = false;
                h->control_mailbox.close();
                h->state = ESP_RTL_SDR_STATE_FAULT;
                set_error_unlocked(h,ESP_RTL_SDR_ERR_USB);
                RTL_LOGE(h,"acquisition rejected malformed or exhausted sample timeline; stop/restart required");
            }
        }
    }
    if (xfer->status == USB_TRANSFER_STATUS_TIMED_OUT) ++h->progress.timeout_completion;
    {
        RtlMetricsGuard guard(h->metrics_mux);
        h->usb_xfer_count++;
        if (xfer->status == USB_TRANSFER_STATUS_TIMED_OUT) {
            h->usb_timeouts++;
            h->usb_xfer_errors++;
        } else if (xfer->status != USB_TRANSFER_STATUS_COMPLETED &&
                   xfer->status != USB_TRANSFER_STATUS_CANCELED) {
            h->usb_xfer_errors++;
        }
    }

    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED && xfer->actual_num_bytes > 0 &&
        h->streaming && !h->pause_resubmit && !h->device_gone && !h->ep_stall_recover) {
        /* Read-only delivery: copy straight from the URB into the ring.
         *
         * This used to take an IqSlot, memcpy URB -> slot, populate slot
         * metadata, then push slot -> ring and immediately recycle the
         * slot. In READ mode none of that metadata is ever read - it exists
         * for the callback delivery path - so the slot was a pure extra
         * copy plus two queue operations per block, in a context that must
         * stay short.
         *
         * Ownership: pull_ring_push() copies out of xfer->data_buffer and
         * returns before the URB is resubmitted below, so the controller
         * cannot overwrite the buffer while anything still reads it. This
         * is one copy fewer, not zero-copy, which is the honest trade -
         * handing the URB buffer itself onward would require ownership
         * tracking the driver does not have.
         *
         * Delivery modes that use the callback are untouched and still go
         * through the slot path. */
        if (h->pull_buf != nullptr &&
            esp_rtl_sdr_delivery_mode_uses_read(h->cfg.delivery_mode) &&
            !esp_rtl_sdr_delivery_mode_uses_callback_iq(h->cfg.delivery_mode)) {
            const size_t n = static_cast<size_t>(xfer->actual_num_bytes);
            pull_ring_push(h, xfer->data_buffer, n, h->acquisition ? &observed : nullptr);
            const int64_t timestamp = esp_timer_get_time();
            {
                RtlMetricsGuard guard(h->metrics_mux);
                h->metrics.bytes_total += n;
                h->metrics.blocks_total++;
                h->last_xfer_timestamp_us = timestamp;
                if (n != static_cast<size_t>(h->bulk_len)) ++h->metrics.short_transfers;
            }
            h->ep_recoveries_at_data = h->ep_recoveries.load(std::memory_order_relaxed);
            bulk_resubmit_or_retire(h, xfer);
            return;
        }
        IqSlot *slot = nullptr;
        if (xQueueReceive(h->free_q, &slot, 0) == pdTRUE && slot != nullptr) {
            const size_t n = static_cast<size_t>(xfer->actual_num_bytes);
            const size_t copy = (n <= slot->capacity) ? n : slot->capacity;
            std::memcpy(slot->data, xfer->data_buffer, copy);
            slot->bytes = copy;
            if (h->acquisition) h->acquisition->slots[slot - h->ring] = observed;

            const bool certain = h->control_configuration_certain && !h->device_gone;
            slot->frequency_hz = certain ? h->frequency_hz.load() : 0;
            slot->sample_rate_sps = h->sample_rate_sps;
            slot->pull_generation = h->pull_generation.load(std::memory_order_acquire);
            slot->host_timestamp_us = esp_timer_get_time();
            slot->device_id = h->logical_index;
            slot->gain_tenth_db = h->gain_tenth_db;
            slot->bandwidth_hz = h->sample_rate_sps;
            slot->flags = certain ? ESP_RTL_SDR_IQ_FLAG_NONE : ESP_RTL_SDR_IQ_FLAG_CONTROL_UNCERTAIN;
            if (n != static_cast<size_t>(h->bulk_len))
                slot->flags |= ESP_RTL_SDR_IQ_FLAG_SHORT_TRANSFER;
            {
                RtlMetricsGuard guard(h->metrics_mux);
                slot->sequence = ++h->iq_sequence;
                if (n != static_cast<size_t>(h->bulk_len)) ++h->metrics.short_transfers;
                h->last_xfer_timestamp_us = slot->host_timestamp_us;
            }
            h->ep_recoveries_at_data = h->ep_recoveries.load(std::memory_order_relaxed);

            /* Read-only delivery: fill the pull ring here and recycle the
             * slot immediately, instead of routing it through filled_q and
             * the delivery task.
             *
             * DELIVERY_READ never invoked the IQ callback, but the delivery
             * task still ran for every block: pop from filled_q, take the
             * handle lock, compute health, memcpy into the pull ring, push
             * the slot back to free_q. So a byte was copied three times
             * (URB -> slot, slot -> pull ring, pull ring -> caller) and
             * crossed two queues and a mutex before the application saw it.
             * At three receivers and 14.4 MB/s that is ~43 MB/s of memcpy
             * on a 360 MHz core plus per-block scheduling, which is where
             * the aggregate stalled around 8 MB/s while two receivers ran
             * 9.9 MB/s clean.
             *
             * This path drops one copy, both queue round trips and the
             * delivery-task wakeup. Modes that use the callback are
             * untouched - they still need the slot delivered on a task,
             * because a callback must not run in this context. */
            if (esp_rtl_sdr_delivery_mode_uses_read(h->cfg.delivery_mode) &&
                !esp_rtl_sdr_delivery_mode_uses_callback_iq(h->cfg.delivery_mode) &&
                h->pull_buf != nullptr) {
                pull_ring_push(h, slot->data, slot->bytes, h->acquisition ? &h->acquisition->slots[slot - h->ring] : nullptr);
                {
                    RtlMetricsGuard guard(h->metrics_mux);
                    h->metrics.bytes_total += slot->bytes;
                    h->metrics.blocks_total++;
                }
                (void)xQueueSend(h->free_q, &slot, 0);
                bulk_resubmit_or_retire(h, xfer);
                return;
            }
            if (h->filled_q != nullptr) {
                const UBaseType_t waiting = uxQueueMessagesWaiting(h->filled_q);
                RtlMetricsGuard guard(h->metrics_mux);
                if (static_cast<uint32_t>(waiting) + 1u > h->queue_high_water) {
                    h->queue_high_water = static_cast<uint32_t>(waiting) + 1u;
                }
            }
            uint8_t mn = 255, mx = 0;
            for (size_t i = 0; i < copy; i += 64) {
                const uint8_t v = slot->data[i];
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
            if (xQueueSend(h->filled_q, &slot, 0) != pdTRUE) {
                (void)xQueueSend(h->free_q, &slot, 0);
                {
                    RtlMetricsGuard guard(h->metrics_mux);
                    ++h->metrics.overruns;
                }
                acquisition_discard(h, ESP_RTL_SDR_ACQ_QUEUE_STARVE);
            } else {
                RtlMetricsGuard guard(h->metrics_mux);
                h->metrics.bytes_total += copy;
                ++h->metrics.blocks_total;
                if (copy > 0) {
                    if (h->metrics.blocks_total == 1) {
                        h->metrics.sample_min = mn;
                        h->metrics.sample_max = mx;
                    } else {
                        if (mn < h->metrics.sample_min) h->metrics.sample_min = mn;
                        if (mx > h->metrics.sample_max) h->metrics.sample_max = mx;
                    }
                }
            }
        } else {
            /* No free IqSlot. One BLOCK lost - the legacy counter adds 1
             * here and a byte count elsewhere, which is what made it
             * uninterpretable. */
            {
                RtlMetricsGuard guard(h->metrics_mux);
                h->metrics.overruns++;
                h->metrics.consumer_drops++;
                h->metrics.slot_starve_blocks++;
            }
            acquisition_discard(h, ESP_RTL_SDR_ACQ_QUEUE_STARVE);
        }
    } else if (xfer->status != USB_TRANSFER_STATUS_CANCELED &&
               xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        RTL_LOGW(h, "bulk status=%d bytes=%d live_urbs=%u pause=%d gone=%d",
                 xfer->status, xfer->actual_num_bytes,
                 static_cast<unsigned>(h->live_urbs.load()),
                 static_cast<int>(static_cast<bool>(h->pause_resubmit)),
                 static_cast<int>(static_cast<bool>(h->device_gone)));
    }

    bulk_resubmit_or_retire(h, xfer);
}

// Wait for callback-owned retirement. No endpoint commands here.
static bool wait_bulk_idle(esp_rtl_sdr_handle *h, uint32_t ms, bool stop_on_error = false)
{
    const TickType_t start = xTaskGetTickCount();
    const TickType_t ticks = pdMS_TO_TICKS(ms);
    const TickType_t wait = ms && !ticks ? 1 : ticks;
    while (h->live_urbs != 0 && (!stop_on_error || (!h->ep_stall_recover && h->streaming && !h->device_gone)) &&
           xTaskGetTickCount() - start < wait) {
        vTaskDelay(1);
    }
    return h->live_urbs == 0;
}

// Stop/free only: preserve ownership and clear only after callbacks retire.
// Normal tuning never invokes this forced cancellation path.
static bool drain_live_urbs(esp_rtl_sdr_handle *h, uint32_t poll_ms, uint32_t flush_poll_ms)
{
    if (!h || wait_bulk_idle(h, poll_ms)) return true;
    if (!h->dev || h->device_gone) return false;
    const esp_err_t halt = usb_host_endpoint_halt(h->dev, ESP_RTL_SDR_BULK_EP_IN);
    if (h->device_gone) return wait_bulk_idle(h, flush_poll_ms);
    const esp_err_t flush = usb_host_endpoint_flush(h->dev, ESP_RTL_SDR_BULK_EP_IN);
    if (flush != ESP_OK) {
        RTL_LOGW(h, "bulk stop cancellation failed halt=%d flush=%d", (int)halt, (int)flush);
        return false;
    }
    if (!wait_bulk_idle(h, flush_poll_ms)) return false;
    if (h->device_gone) return true;
    const esp_err_t clear = usb_host_endpoint_clear(h->dev, ESP_RTL_SDR_BULK_EP_IN);
    if (clear != ESP_OK) RTL_LOGW(h, "bulk stop endpoint clear failed: %d", (int)clear);
    // Ownership is retired even if endpoint clear fails; stop releases interface.
    return true;
}

static void bulk_stream_fault(esp_rtl_sdr_handle *h, esp_err_t err, const char *why,
                              esp_rtl_sdr_transport_fault_t fault)
{
    h->progress.note_fault(fault,err);
    h->pause_resubmit = true;
    h->streaming = false;
    h->control_mailbox.close();
    h->state = ESP_RTL_SDR_STATE_FAULT;
    set_error_unlocked(h, err);
    acquisition_interrupt(h, ESP_RTL_SDR_ACQ_USB_ERROR);
    RTL_LOGE(h, "bulk stream fault: %s error=%d live_urbs=%u", why, (int)err,
             static_cast<unsigned>(h->live_urbs));
}

/* Poll from both workers: client observes delivery backpressure, delivery
 * can detect absence of USB events. Never wait on an owner or touch USB. */
static void watchdog_poll(esp_rtl_sdr_handle *h)
{
    HandleLock lk(h, 0);
    if (!lk.ok() || h->destroying) return;
    auto &p = h->progress;
    const uint32_t now = now_ms();
    p.last_poll_ms = now;
    const auto suppress = [&](esp_rtl_sdr_progress_state_t status) {
        p.status = status;
        p.arm(now);
    };
    if (h->device_gone) { suppress(ESP_RTL_SDR_PROGRESS_DETACHED); return; }
    if (h->state == ESP_RTL_SDR_STATE_FAULT) { p.status = ESP_RTL_SDR_PROGRESS_FAULT; return; }
    if (h->start_inflight || h->stop_inflight || h->state == ESP_RTL_SDR_STATE_STARTING ||
        h->state == ESP_RTL_SDR_STATE_STOPPING) {
        suppress(ESP_RTL_SDR_PROGRESS_TRANSITION); return;
    }
    if (!h->streaming || h->state != ESP_RTL_SDR_STATE_STREAMING) {
        suppress(ESP_RTL_SDR_PROGRESS_IDLE); return;
    }
    if (h->ep_stall_recover) { suppress(ESP_RTL_SDR_PROGRESS_RECOVERING); return; }
    if (h->pause_resubmit || h->ctrl_inflight || h->ep0_sideband_busy.exchange(true)) {
        suppress(ESP_RTL_SDR_PROGRESS_TRANSITION); return;
    }
    // Own the EP0 window, not the USB transfers. No close/resume can pass it.
    if (!h->streaming || h->device_gone || h->pause_resubmit ||
        h->ep_stall_recover || h->ctrl_inflight) {
        suppress(ESP_RTL_SDR_PROGRESS_TRANSITION);
        h->ep0_sideband_busy = false;
        return;
    }
    const uint32_t limit = rtl_progress::budget(h->bulk_len, h->bulk_num, h->sample_rate_sps);
    p.budget_ms = limit;
    const uint32_t anchor = p.arm_ms.load(std::memory_order_acquire);
    const uint32_t iq_age = p.iq.age(now, anchor);
    const uint32_t completion_age = p.completion.age(now, anchor);
    const uint32_t live = h->live_urbs.load(std::memory_order_acquire);
    auto fault = rtl_progress::fault_for(limit, completion_age, iq_age, live);
    if (fault != ESP_RTL_SDR_PROGRESS_FAULT_NONE) {
        // Re-sample immediately; a concurrent USB callback may have progressed.
        const uint32_t again = now_ms();
        fault = rtl_progress::fault_for(limit, p.completion.age(again, anchor),
                                         p.iq.age(again, anchor), h->live_urbs.load());
    }
    if (fault != ESP_RTL_SDR_PROGRESS_FAULT_NONE && h->streaming &&
        !h->device_gone && !h->ep_stall_recover && !h->ctrl_inflight) {
        p.fault = fault;
        p.status = ESP_RTL_SDR_PROGRESS_FAULT;
        const char *reason = fault == ESP_RTL_SDR_PROGRESS_FAULT_NO_URBS ? "watchdog no URBs" :
            fault == ESP_RTL_SDR_PROGRESS_FAULT_NO_COMPLETION ? "watchdog no USB completion" :
            "watchdog no IQ in completions";
        bulk_stream_fault(h, ESP_RTL_SDR_ERR_TIMEOUT, reason, ESP_RTL_SDR_TRANSPORT_FAULT_WATCHDOG);
    } else {
        const bool read = esp_rtl_sdr_delivery_mode_uses_read(h->cfg.delivery_mode);
        const bool cb = h->cfg.event_cb && esp_rtl_sdr_delivery_mode_uses_callback_iq(h->cfg.delivery_mode);
        if (!read && !cb) p.status = ESP_RTL_SDR_PROGRESS_NO_CONSUMER;
        else if (limit && ((read && p.pull.age(now, anchor) >= limit) ||
                           (cb && p.callback.age(now, anchor) >= limit)))
            p.status = ESP_RTL_SDR_PROGRESS_BACKPRESSURE;
        else if (iq_age == now - anchor) p.status = ESP_RTL_SDR_PROGRESS_WAITING;
        else p.status = ESP_RTL_SDR_PROGRESS_HEALTHY;
    }
    h->ep0_sideband_busy = false;
}

/** Normal retunes/sideband controls must not cancel a healthy bulk pipe.
 * Short grace is a diagnostic threshold, not permission to halt it.
 * The original 800ms hard natural wait bounds the operation. */
static bool bulk_pause_and_drain(esp_rtl_sdr_handle *h, uint32_t natural_ms = 800)
{
    if (!h || !h->streaming || h->device_gone) return false;
    h->pause_resubmit = true;
    const uint32_t grace = natural_ms && natural_ms < 800 ? natural_ms : 800;
    bool drained = wait_bulk_idle(h, grace, true);
    if (!drained && !h->ep_stall_recover && h->streaming && grace < 800) {
        RTL_LOGD(h, "bulk natural drain exceeded grace=%u; waiting without endpoint halt", (unsigned)grace);
        drained = wait_bulk_idle(h, 800 - grace, true);
    }
    if (h->device_gone) return false;
    if (h->ep_stall_recover && h->streaming) {
        // Leave queued control request for after actual error recovery.
        h->pause_resubmit = false;
        RTL_LOGW(h, "bulk pause deferred: endpoint recovery pending");
        return false;
    }
    if (!h->streaming) return false;
    if (!drained) bulk_stream_fault(h, ESP_RTL_SDR_ERR_TIMEOUT, "natural drain timeout", ESP_RTL_SDR_TRANSPORT_FAULT_DRAIN_TIMEOUT);
    return drained;
}

/** Resume only after all old ownership has retired; reserve before submit. */
static esp_err_t bulk_resume(esp_rtl_sdr_handle *h)
{
    if (!h || !h->streaming || !h->bulk || h->device_gone)
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    if (h->live_urbs != 0) {
        bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "resume with outstanding URBs", ESP_RTL_SDR_TRANSPORT_FAULT_RESUME_OWNERSHIP);
        return ESP_RTL_SDR_ERR_USB;
    }
    // The logical EP0 deadline may expire before USB retires the control write.
    // Keep the EP0 window and bulk pause until retirement, or fault boundedly.
    if (h->ctrl_inflight.load(std::memory_order_acquire)) {
        constexpr uint32_t retirement_ms = 300;
        // Resume runs on app/delivery tasks. Fail closed on the client
        // task too, rather than blocking or recursively pumping its callbacks.
        const bool on_client_task = xTaskGetCurrentTaskHandle() == h->client_task;
        const bool retired = !on_client_task && wait_ctrl_idle(h, retirement_ms);
        // A pending stop can time out before acquiring this EP0 window. Until it
        // owns the window, we must resume the stream or publish a fault.
        if (!h->streaming || h->device_gone || h->destroying)
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        if (!retired) {
            bulk_stream_fault(h, ESP_RTL_SDR_ERR_TIMEOUT, "resume control retirement timeout",
                              ESP_RTL_SDR_TRANSPORT_FAULT_RESUME_OWNERSHIP);
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
    }
    h->progress.arm(now_ms());
    h->pause_resubmit = false;
    for (uint32_t i = 0; i < h->bulk_num; ++i) {
        if (!h->bulk[i] || !h->streaming || h->device_gone || h->ep_stall_recover) {
            bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "resume interrupted", ESP_RTL_SDR_TRANSPORT_FAULT_RESUME_INTERRUPTED);
            return ESP_RTL_SDR_ERR_USB;
        }
        auto *x = h->bulk[i];
        x->device_handle = h->dev;
        x->bEndpointAddress = ESP_RTL_SDR_BULK_EP_IN;
        x->num_bytes = h->bulk_len;
        x->callback = bulk_cb;
        x->context = h;
        h->live_urbs.fetch_add(1, std::memory_order_acq_rel);
        const esp_err_t err = usb_host_transfer_submit(x);
        if (err != ESP_OK) {
            ++h->progress.failed_submit;
            h->live_urbs.fetch_sub(1, std::memory_order_acq_rel);
            bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "resume submission failed", ESP_RTL_SDR_TRANSPORT_FAULT_SUBMIT);
            RTL_LOGE(h, "bulk resume submit index=%u result=%d", (unsigned)i, (int)err);
            return ESP_RTL_SDR_ERR_USB;
        }
        h->progress.submit.mark(now_ms());
    }
    // A callback can retire the last submitted URB before submit returns.
    if (!h->streaming || h->device_gone || h->ep_stall_recover || h->live_urbs == 0) {
        bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "resume completion failed", ESP_RTL_SDR_TRANSPORT_FAULT_COMPLETION);
        return ESP_RTL_SDR_ERR_USB;
    }
    return ESP_OK;
}

// Caller owns the EP0 window and has retired all submitted bulk transfers.
static esp_err_t acquisition_recovery_epoch(esp_rtl_sdr_handle *h)
{
    if (!h->acquisition) return ESP_OK; // preserve legacy untagged path
    if (h->device_gone || !h->streaming || h->live_urbs != 0)
        return ESP_RTL_SDR_ERR_USB;
    auto *a = h->acquisition;
    portENTER_CRITICAL(&a->mux);
    const bool certain = a->configuration_certain;
    portEXIT_CRITICAL(&a->mux);
    if (!certain) return ESP_RTL_SDR_ERR_FAULT;
    const esp_err_t reset = run_acquisition_fifo_reset(h);
    if (reset != ESP_OK) return reset;
    if (h->device_gone || !h->streaming) return ESP_RTL_SDR_ERR_NO_DEVICE;
    return acquisition_epoch(h, ESP_RTL_SDR_ACQ_RECOVERY | ESP_RTL_SDR_ACQ_USB_ERROR)
        ? ESP_OK : ESP_RTL_SDR_ERR_FAULT;
}

/** Actual transfer-error recovery only. A halted pipe can be flushed without
 * requesting another halt. Wait for all canceled callbacks before clear.
 * Recovery shares the same admission flag as retunes/stop. */
static constexpr uint32_t kEpRecoverAttempts = 8;

static void bulk_recover_stall(esp_rtl_sdr_handle *h)
{
    if (!h || !h->bulk || !h->streaming || h->device_gone || !h->ep_stall_recover ||
        h->start_inflight.load(std::memory_order_acquire) || h->stop_inflight.load(std::memory_order_acquire)) return;
    if (h->ep0_sideband_busy.exchange(true)) return;
    if (!h->streaming || h->device_gone || h->start_inflight.load(std::memory_order_acquire) || h->stop_inflight.load(std::memory_order_acquire) || !h->ep_stall_recover) {
        h->ep0_sideband_busy = false;
        return;
    }
    h->pause_resubmit = true;
    acquisition_interrupt(h, ESP_RTL_SDR_ACQ_USB_ERROR);
    if (h->ep_recoveries - h->ep_recoveries_at_data >= kEpRecoverAttempts) {
        bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "endpoint recovery limit", ESP_RTL_SDR_TRANSPORT_FAULT_RECOVERY_LIMIT);
    } else {
        ++h->ep_recoveries;
        const auto resumed_before = h->progress.recovery_resume.load();
        const esp_err_t flush = usb_host_endpoint_flush(h->dev, ESP_RTL_SDR_BULK_EP_IN);
        if (flush != ESP_OK) {
            RTL_LOGE(h, "bulk recovery flush failed: %d", (int)flush);
            bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "endpoint flush rejected", ESP_RTL_SDR_TRANSPORT_FAULT_RECOVERY_FLUSH);
        } else if (!wait_bulk_idle(h, 300)) {
            bulk_stream_fault(h, ESP_RTL_SDR_ERR_TIMEOUT, "recovery retirement timeout", ESP_RTL_SDR_TRANSPORT_FAULT_RECOVERY_RETIREMENT);
        } else if (h->device_gone || !h->streaming) {
            bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "device detached during recovery", ESP_RTL_SDR_TRANSPORT_FAULT_RECOVERY_DETACH);
        } else {
            const esp_err_t clear = usb_host_endpoint_clear(h->dev, ESP_RTL_SDR_BULK_EP_IN);
            if (clear != ESP_OK) {
                RTL_LOGE(h, "bulk recovery clear failed: %d", (int)clear);
                bulk_stream_fault(h, ESP_RTL_SDR_ERR_USB, "endpoint clear rejected", ESP_RTL_SDR_TRANSPORT_FAULT_RECOVERY_CLEAR);
            } else {
                const esp_err_t fenced = acquisition_recovery_epoch(h);
                if (fenced != ESP_OK) {
                    bulk_stream_fault(h, fenced, "recovery acquisition boundary failed", ESP_RTL_SDR_TRANSPORT_FAULT_RECOVERY_BOUNDARY);
                } else if (h->device_gone || !h->streaming) {
                    bulk_stream_fault(h, ESP_RTL_SDR_ERR_NO_DEVICE, "device detached before recovery resume", ESP_RTL_SDR_TRANSPORT_FAULT_RECOVERY_DETACH);
                } else {
                    h->ep_stall_recover = false;
                    if (bulk_resume(h) == ESP_OK) {
                        ++h->progress.recovery_resume;
                        RTL_LOGW(h, "bulk EP recovered (attempt %u, live_urbs=%u)",
                                 (unsigned)h->ep_recoveries, static_cast<unsigned>(h->live_urbs));
                    }
                }
            }
        }
        if (h->progress.recovery_resume.load() == resumed_before) ++h->progress.recovery_failure;
    }
    h->ep0_sideband_busy = false;
}

/**
 * Drain outstanding bulks (no resubmit), apply LO, resubmit.
 * Must NOT run on the USB client/host lib tasks (blocks; does EP0).
 * Safe from delivery task or app tasks. Coalesces: if pending changes mid-apply,
 * leaves the newer revision pending for another pass.
 */
static void pull_ring_reset(esp_rtl_sdr_handle *h);   /* defined below; used by a live rate change */

/* The measured tuner-bandwidth plans (vendor control choices, written for 2.4 MS/s) are also the right front-end setup at 2.56 MS/s,
 * the vendor stable ceiling: without them the tuner keeps its boot filter, which clips the upper end of the wider span. */
static inline bool rate_uses_measured_bandwidth(uint32_t sps)
{
    return sps == ESP_RTL_SDR_RATE_2400K || sps == ESP_RTL_SDR_RATE_2560K;
}


static constexpr uint32_t kRetuneControlMask =
    rtl_control::bit(rtl_control::Kind::Frequency) | rtl_control::bit(rtl_control::Kind::Rate) |
    rtl_control::bit(rtl_control::Kind::Ppm);
static constexpr uint32_t kSidebandControlMask = rtl_control::all & ~kRetuneControlMask;
static constexpr uint32_t kGainControlMask =
    rtl_control::bit(rtl_control::Kind::Gain) | rtl_control::bit(rtl_control::Kind::GainMode);
static constexpr uint32_t kBandwidthControlMask = rtl_control::bit(rtl_control::Kind::Bandwidth);

// A rate publication owns the original request and quantized programming
// rate together. Low word remains the exact rate used by route validation.
static constexpr int64_t control_rate_value(uint32_t requested, uint32_t exact)
{
    return static_cast<int64_t>((uint64_t{requested} << 32) | exact);
}
static constexpr uint32_t control_rate_requested(int64_t value)
{
    const uint32_t requested = static_cast<uint32_t>(static_cast<uint64_t>(value) >> 32);
    return requested ? requested : static_cast<uint32_t>(value);
}

// Both live workers use exactly the same sideband programming policy.
static esp_err_t apply_gain_records(esp_rtl_sdr_handle *h, int tenth_db, int *applied_tenth);
static esp_err_t apply_bias_records(esp_rtl_sdr_handle *h, bool enable);
template<class Batch, class Live>
static esp_err_t apply_captured_sideband(esp_rtl_sdr_handle *h, const Batch &batch,
                                        uint32_t mask, uint32_t rf_hz, const Live &live_batch)
{
    const auto bias = batch.get(rtl_control::Kind::Bias);
    const auto mode = batch.get(rtl_control::Kind::GainMode);
    const auto gain = batch.get(rtl_control::Kind::Gain);
    const auto rtl = batch.get(rtl_control::Kind::RtlAgc);
    const auto width = batch.get(rtl_control::Kind::Bandwidth);
    const bool do_bias = bias.revision != 0 && (mask & rtl_control::bit(rtl_control::Kind::Bias));
    const bool bias_en = bias.value != 0;
    const bool do_mode = mode.revision != 0 && (mask & rtl_control::bit(rtl_control::Kind::GainMode));
    const auto mode_val = static_cast<esp_rtl_sdr_gain_mode_t>(mode.value);
    const bool do_gain = gain.revision != 0 && (mask & rtl_control::bit(rtl_control::Kind::Gain));
    const int gain_t = static_cast<int>(gain.value);
    const bool do_rtl = rtl.revision != 0 && (mask & rtl_control::bit(rtl_control::Kind::RtlAgc));
    const bool rtl_en = rtl.value != 0;
    const bool do_bandwidth = width.revision != 0 && (mask & rtl_control::bit(rtl_control::Kind::Bandwidth));
    const uint32_t width_hz = static_cast<uint32_t>(width.value);

    esp_err_t err = ESP_OK;
    if (do_bias && live_batch()) {
        err = apply_bias_records(h, bias_en);
        if (err == ESP_OK) {
            h->bias_tee_want = bias_en;
            h->bias_kept_across_stop = false;
            ESP_LOGI(TAG, "bias-T %s [profile GPIO, async]", bias_en ? "ON" : "OFF");
        } else {
            ESP_LOGW(TAG, "bias-T EP0 failed: %s", esp_rtl_sdr_err_to_name(err));
            rtl_profile_clear_bias_request(h->bias_tee_want);
            // Preserve the OFF obligation until a write confirms the physical switch.
            h->bias_kept_across_stop = !live_batch() || run_bias_gpio_records(h, false) != ESP_OK;
        }
    }

    /* Manual ladder (set_tuner_gain) wins over a stale AUTO queue. */
    const bool apply_auto = do_mode && mode_val == ESP_RTL_SDR_GAIN_MODE_AUTO && !do_gain;
    const bool apply_manual =
        do_gain || (do_mode && mode_val == ESP_RTL_SDR_GAIN_MODE_MANUAL);

    if ((apply_auto || apply_manual) && rtl_profile_uses_v3_direct_sampling(h->profile, rf_hz)) {
        if (err == ESP_OK) err = ESP_RTL_SDR_ERR_UNSUPPORTED;
        ESP_LOGW(TAG, "captured gain control rejected on current direct-sampling route");
    } else if (apply_auto && live_batch()) {
        const esp_err_t aerr = apply_tuner_agc_auto_records(h);
        if (aerr == ESP_OK) {
            h->gain_mode = ESP_RTL_SDR_GAIN_MODE_AUTO;
            h->tuner_auto_applied = true;
            ESP_LOGI(TAG, "tuner AGC AUTO [profile, async]");
        } else {
            ESP_LOGW(TAG, "tuner AGC AUTO EP0 failed: %s", esp_rtl_sdr_err_to_name(aerr));
            if (err == ESP_OK) {
                err = aerr;
            }
        }
    } else if (apply_manual && live_batch()) {
        int applied = 0;
        const int tenth = do_gain ? gain_t : h->gain_tenth_db;
        const esp_err_t gerr = apply_gain_records(h, tenth, &applied);
        if (gerr == ESP_OK) {
            h->gain_tenth_db = applied;
            h->gain_mode = ESP_RTL_SDR_GAIN_MODE_MANUAL;
            h->tuner_auto_applied = false;
            ESP_LOGI(TAG, "tuner gain applied %d (0.1 dB) [async]", applied);
        } else {
            ESP_LOGW(TAG, "tuner gain EP0 failed req=%d: %s", tenth,
                     esp_rtl_sdr_err_to_name(gerr));
            if (err == ESP_OK) {
                err = gerr;
            }
        }
    }

    if (do_rtl && live_batch()) {
        const esp_err_t rerr = apply_rtl_agc_records(h, rtl_en);
        if (rerr == ESP_OK) {
            h->rtl_agc_want = rtl_en;
            ESP_LOGI(TAG, "RTL AGC %s [measured demod 0x19, async]", rtl_en ? "ON" : "OFF");
        } else {
            ESP_LOGW(TAG, "RTL AGC EP0 failed: %s", esp_rtl_sdr_err_to_name(rerr));
            if (err == ESP_OK) {
                err = rerr;
            }
        }
    }

    if (do_bandwidth && live_batch() && h->state != ESP_RTL_SDR_STATE_FAULT) {
        const esp_err_t berr = rate_uses_measured_bandwidth(h->sample_rate_sps)
            ? apply_bandwidth_transaction(h, rf_hz, width_hz)
            : ESP_RTL_SDR_ERR_UNSUPPORTED;
        if (berr == ESP_OK) h->bandwidth_requested_hz = width_hz;
        else if (err == ESP_OK) err = berr;
    }

    return err;
}

#if CONFIG_ESP_RTL_SDR_P1
static uint64_t ep0_config_revision(esp_rtl_sdr_handle *h)
{
    const auto view=h->control_mailbox.view();
    uint64_t revision=0;
    for (unsigned i=0;i<rtl_control::count;++i)
        if (i!=static_cast<unsigned>(rtl_control::Kind::Frequency))
            revision=std::max(revision,view.requests[i].revision);
    return revision;
}

static bool ep0_plan_current(esp_rtl_sdr_handle *h,unsigned slot)
{
    if (slot>=std::size(h->ep0_plans) || h->ep0_plan_invalid[slot]) return false;
    const auto &p=h->ep0_plans[slot];
    return p.epoch && p.epoch==h->control_mailbox.epoch() && p.device==h->dev &&
        p.profile==h->profile && p.rate==h->sample_rate_sps && p.route==h->hf_direct_requested_min_hz &&
        p.recoveries==h->ep_recoveries && p.config_revision==ep0_config_revision(h) &&
        h->control_configuration_certain && !h->device_gone && !h->ep_stall_recover;
}
#endif

static esp_err_t apply_pending_retune(esp_rtl_sdr_handle *h, uint64_t expected_epoch)
{
    if (h == nullptr || !h->streaming || h->device_gone || !expected_epoch ||
        h->control_mailbox.epoch() != expected_epoch) {
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    }
    if (h->start_inflight || h->stop_inflight || h->destroying) return ESP_OK; // lifecycle owner will settle
    if (h->retune_busy || !(h->control_mailbox.pending() & kRetuneControlMask)) return ESP_OK;
    if (h->ep0_sideband_busy.exchange(true)) {
        return ESP_OK; /* another apply in flight; pending remains */
    }
    /* An old caller can acquire EP0 after stop/start. Never execute its
     * request against a replacement stream. Recheck after taking ownership. */
    if (!h->streaming || h->device_gone || h->destroying || h->stop_inflight || h->control_mailbox.epoch() != expected_epoch) {
        h->ep0_sideband_busy = false;
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    }
    if (h->retune_busy || !(h->control_mailbox.pending() & kRetuneControlMask)) {
        h->ep0_sideband_busy = false;
        return ESP_OK;
    }
    if (h->ep_stall_recover) { h->ep0_sideband_busy = false; return ESP_OK; }
    h->retune_busy = true;

    /* Phase timing for the hot retune.
     *
     * A retune blanks the stream, so its cost is paid directly in lost
     * samples: the scanning receiver runs at ~48% duty against a 366 ms
     * hop because each retune takes ~188 ms. Nobody had measured which
     * phase that is. */
    const int64_t t_rt0 = esp_timer_get_time();
    int64_t t_drained = t_rt0, t_tuned = t_rt0, t_frontend = t_rt0, t_fifo = t_rt0;

    const uint32_t grace_ms = h->cfg.retune_drain_grace_ms ? h->cfg.retune_drain_grace_ms : 800;
    if (!bulk_pause_and_drain(h, grace_ms)) {
        // Detach/stop/epoch-close reports NOT_STREAMING; recovery keeps the queued revision for delivery_task_fn.
        const bool gone = !h->streaming || h->device_gone || h->destroying ||
            h->control_mailbox.epoch() != expected_epoch;
        const bool deferred = !gone && h->ep_stall_recover;
        h->retune_busy = false;
        h->ep0_sideband_busy = false;
        return gone ? ESP_RTL_SDR_ERR_NOT_STREAMING : (deferred ? ESP_OK : ESP_RTL_SDR_ERR_TIMEOUT);
    }

    if (!h->streaming || h->device_gone) {
        h->retune_busy = false;
        h->ep0_sideband_busy = false;
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    }

    /* Snapshot after drain to retain latest-value coalescing. The immutable
     * batch owns only its captured revisions, even for equal-valued requests. */
    const auto batch = h->control_mailbox.begin(kRetuneControlMask | kSidebandControlMask, expected_epoch);
    if (!batch) {
        /* A live stream with an unexpectedly invalid mailbox must not remain
         * paused while advertising healthy acquisition. Fail closed. */
        h->streaming = false;
        h->control_mailbox.close();
        h->state = ESP_RTL_SDR_STATE_FAULT;
        acquisition_interrupt(h, ESP_RTL_SDR_ACQ_CONTROL_FAILED);
        set_error_unlocked(h, ESP_RTL_SDR_ERR_FAULT);
        h->retune_busy = false;
        h->ep0_sideband_busy = false;
        return ESP_RTL_SDR_ERR_FAULT;
    }
    const auto live_batch = [&] {
        return h->streaming && !h->device_gone && !h->destroying && h->control_mailbox.current(batch);
    };
    const auto frequency_request = batch.get(rtl_control::Kind::Frequency);
    const uint32_t tune_hz = frequency_request.revision
        ? static_cast<uint32_t>(frequency_request.value) : h->frequency_hz.load();
    const uint32_t new_rate = static_cast<uint32_t>(batch.get(rtl_control::Kind::Rate).value);

    t_drained = esp_timer_get_time();
    h->frontend_applied_valid = false;
    esp_err_t err = ESP_OK;
    const auto width_request = batch.get(rtl_control::Kind::Bandwidth);
    const auto rate_request = batch.get(rtl_control::Kind::Rate);
    const bool width_follows_rate = width_request.revision > rate_request.revision;
    uint32_t consumed = batch.mask & kRetuneControlMask;
    const uint32_t requested_width = width_request.revision
        ? static_cast<uint32_t>(width_request.value) : h->bandwidth_requested_hz;
    uint32_t applied_width = requested_width;
    bool rate_applied = false;
#if CONFIG_ESP_RTL_SDR_P1
    h->ep0_selected_plan=nullptr;
    const unsigned tag=static_cast<uint64_t>(frequency_request.value)>>32;
    if (tag) {
        if (!ep0_plan_current(h,tag-1) || h->ep0_plans[tag-1].rf!=tune_hz)
            err=ESP_ERR_INVALID_STATE;
        else h->ep0_selected_plan=&h->ep0_plans[tag-1];
    }
#endif
    if (!live_batch()) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    if (err == ESP_OK) {
        const auto ppm_request = batch.get(rtl_control::Kind::Ppm);
        if (ppm_request.revision) h->freq_correction_ppm = static_cast<int32_t>(ppm_request.value);
        h->hf_direct_min_hz = h->hf_direct_requested_min_hz.load();
    }
    if (err == ESP_OK && new_rate != 0) {
        /* Live rate change: same drained, EP0-only window as a retune. Only the resampler records are written (no
         * init table, no bias or AGC write); the IF restore and the tune below put the front end back for the new rate. */
        h->rate_configuration_certain = false;
        err = run_sample_rate(h, new_rate);
        if (err == ESP_OK) {
            h->rate_configuration_certain = true;
            h->sample_rate_sps = new_rate;
            h->preferred_sample_rate_sps = new_rate;
            h->requested_sample_rate_sps = control_rate_requested(rate_request.value);
            if (h->profile == RtlProfileId::E4000) h->e4000_rate_sps = new_rate;
            h->bandwidth_applied_valid = false;
            h->bandwidth_requested_hz = 0;
            consumed |= batch.mask & kBandwidthControlMask;
            if (!width_follows_rate) applied_width = 0; // newer width can follow new rate
            rate_applied = true;
            if (!live_batch()) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
            else if (!rtl_profile_uses_v3_direct_sampling(h->profile, tune_hz)) err = run_profile_demod_if_restore(h);
        }
    }
    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    const bool measured_bw = err == ESP_OK && rate_uses_measured_bandwidth(h->sample_rate_sps) &&
        measured_tuner_bandwidth_count(h->profile, tune_hz, hf_direct_route(h, tune_hz)) != 0 &&
        (rtl_profile_demod_if_restore_hz(h->profile) == 0 || h->bandwidth_applied_valid ||
         (width_request.revision && (!rate_applied || width_follows_rate)));
    if (err != ESP_OK) {
        /* the rate write failed: do not tune on top of a half-programmed resampler */
    } else if (measured_bw) {
        MeasuredTunerBandwidthPlan requested{};
        if (!measured_tuner_bandwidth_plan(h->profile, tune_hz, applied_width, &requested,
                                           hf_direct_route(h, tune_hz))) {
            applied_width = 0; /* width from a different route class */
        }
        err = apply_bandwidth_transaction(h, tune_hz, applied_width);
        t_tuned = esp_timer_get_time(); // combined tuning/frontend/bandwidth transaction
    } else {
        err = run_profile_tune(h, tune_hz, h->frequency_hz);
        t_tuned = esp_timer_get_time();
        if (err == ESP_OK) err = live_batch() ? run_band_frontend(h, tune_hz) : ESP_RTL_SDR_ERR_NOT_STREAMING;
    }
    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    // A successful RF transition is the safe place to service captured
    // sideband controls even when a scanner keeps publishing new frequencies.
    // No extra drain/resume; bandwidth was handled by the RF transaction.
    if (err == ESP_OK) {
        h->frequency_hz = tune_hz; // hardware RF is now known; metrics commit below
        uint32_t service = batch.mask & kSidebandControlMask & ~kBandwidthControlMask;
        if (rtl_profile_uses_v3_direct_sampling(h->profile, tune_hz)) {
            if (service & kGainControlMask) ESP_LOGW(TAG, "captured gain request superseded by direct sampling");
            consumed |= service & kGainControlMask;
            service &= ~kGainControlMask;
        }
        if (service) {
            err = apply_captured_sideband(h, batch, service, tune_hz, live_batch);
            consumed |= service;
        }
    }
    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    t_frontend = esp_timer_get_time();
    if (err == ESP_OK) {
        err = run_acquisition_fifo_reset(h);
        if (err != ESP_OK) { h->streaming = false; h->control_mailbox.close(); h->state = ESP_RTL_SDR_STATE_FAULT; }
    }
    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    t_fifo = esp_timer_get_time();
    if (rate_applied && esp_rtl_sdr_delivery_mode_uses_read(h->cfg.delivery_mode)) {
        /* URBs are drained. Fence legacy reads and old queued publication
         * before resuming or announcing the rate; tagged epochs are retained. */
        pull_ring_reset(h);
    }
    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    if (err == ESP_OK) {
        h->frequency_hz = tune_hz;
        { RtlMetricsGuard guard(h->metrics_mux); h->metrics.frequency_hz = tune_hz; h->metrics.sample_rate_sps = h->sample_rate_sps; }
        h->preferred_frequency_hz = tune_hz;
        if (measured_bw) {
            h->bandwidth_requested_hz = applied_width;
        } else {
            h->bandwidth_applied_valid = false;
            h->bandwidth_requested_hz = 0;
        }
        if (width_request.revision && ((rate_applied && !width_follows_rate) || !measured_bw || applied_width != requested_width))
            ESP_LOGW(TAG, "captured bandwidth request superseded by rate/RF route");
        consumed |= batch.mask & kBandwidthControlMask;
        if (rate_applied) ESP_LOGI(TAG, "live rate change applied sps=%u", static_cast<unsigned>(h->sample_rate_sps));
        ESP_LOGI(TAG, "hot retune applied rf=%u Hz tuner=%u Hz direct=%d",
                 static_cast<unsigned>(tune_hz),
                 static_cast<unsigned>(rtl_profile_tuner_frequency_hz(
                     h->profile, tune_hz, hf_direct_route(h, tune_hz))),
                 rtl_profile_uses_v3_direct_sampling(h->profile, tune_hz) ? 1 : 0);
    } else {
        ESP_LOGW(TAG, "hot retune EP0 failed: %s (tune/route may be partially applied)",
                 esp_rtl_sdr_err_to_name(err));
        // Captured width belongs to the failed RF transaction, not the old RF.
        consumed |= batch.mask & kBandwidthControlMask;
    }

#if CONFIG_ESP_RTL_SDR_P1
    h->ep0_selected_plan=nullptr;
#endif
    esp_rtl_sdr_retune_timing_t timing{};
    timing.apply_started_us=t_rt0; timing.transfers_drained_us=t_drained;
    timing.tuner_done_us=t_tuned; timing.frontend_done_us=t_frontend; timing.fifo_done_us=t_fifo;
    timing.combined_bandwidth=measured_bw;
    timing.resume_requested_us=h->state != ESP_RTL_SDR_STATE_FAULT ? esp_timer_get_time() : 0;
    // An RF-only success cannot certify a resampler left partially written.
    if (err == ESP_OK && !h->rate_configuration_certain) err = ESP_RTL_SDR_ERR_USB;
    if (!acquisition_epoch(h, err == ESP_OK ? ESP_RTL_SDR_ACQ_RETUNE : ESP_RTL_SDR_ACQ_CONTROL_FAILED, err == ESP_OK, &timing) && err == ESP_OK)
        err = ESP_RTL_SDR_ERR_FAULT;
    if (live_batch() && h->state != ESP_RTL_SDR_STATE_FAULT) {
        const esp_err_t resumed = bulk_resume(h);
        if (resumed != ESP_OK && err == ESP_OK) err = resumed;
    }
    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    const int64_t t_resumed = esp_timer_get_time();
    RTL_LOGD(h, "retune phases us: drain=%lld tune=%lld frontend=%lld fifo=%lld resume=%lld total=%lld combined_bw=%d result=%d",
             (long long)(t_drained - t_rt0), (long long)(t_tuned - t_drained),
             (long long)(t_frontend - t_tuned), (long long)(t_fifo - t_frontend),
             (long long)(t_resumed - t_fifo), (long long)(t_resumed - t_rt0),
             measured_bw ? 1 : 0, (int)err);

    /* A terminal batch outcome (including failure) consumes only captured
     * revisions. A newer request remains pending for the next EP0 window. */
    if (!h->control_mailbox.finish(batch, consumed) && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    if (err != ESP_OK) set_error_unlocked(h, err);
    // Release the hardware window before user callbacks, but retain the
    // logical retune owner until the ordered event pair has returned.
    h->ep0_sideband_busy = false;

    if (err == ESP_OK && h->control_mailbox.epoch() == expected_epoch && !h->device_gone && !h->destroying) {
        esp_rtl_sdr_event_cb_t cb = h->cfg.event_cb;
        void *ctx = h->cfg.event_ctx;
        if (cb != nullptr) {
            uint32_t f = tune_hz;
            if (rate_applied) {
                uint32_t r = new_rate;
                emit_after_unlock(h, ESP_RTL_SDR_EVT_RATE_CHANGED, &r, cb, ctx);
            }
            if (h->control_mailbox.epoch() == expected_epoch && !h->device_gone && !h->destroying)
                emit_after_unlock(h, ESP_RTL_SDR_EVT_RETUNED, &f, cb, ctx);
        }
    }
    h->retune_busy = false;
    return err;
}

static size_t pull_ring_used(const esp_rtl_sdr_handle *h)
{
    const size_t w = h->pull_w.load(std::memory_order_acquire);
    const size_t r = h->pull_r.load(std::memory_order_acquire);
    return (w >= r) ? (w - r) : (h->pull_cap - r + w);
}

static size_t pull_ring_space(const esp_rtl_sdr_handle *h)
{
    /* -1: one slot stays empty so w == r means empty, never full. */
    return h->pull_cap - 1 - pull_ring_used(h);
}

static void pull_ring_push(esp_rtl_sdr_handle *h, const uint8_t *data, size_t bytes,
                           const esp_rtl_sdr_sample_meta_t *metadata)
{
    if (h == nullptr || h->pull_buf == nullptr || data == nullptr || bytes == 0) {
        return;
    }
    /* Runs in the USB completion callback, which ESP-IDF invokes from
     * usb_host_client_handle_events(). Blocking here stops that client's
     * other USB events being serviced, so this path takes no lock at all.
     *
     * It previously waited up to 5 ms for pull_mux and silently discarded
     * the block on timeout - the most expensive possible way to lose data,
     * after the callback had already copied it.
     *
     * Overrun policy changed with the lock removal: the producer used to
     * drop the OLDEST bytes, which meant writing pull_r and made the ring
     * multi-writer. It now refuses the newest instead, leaving pull_r to
     * the consumer alone. Both are counted the same way. */
    const size_t space = pull_ring_space(h);
    size_t n = (bytes < space) ? bytes : space;
    n &= ~(size_t)1;                    /* keep CU8 I/Q pairs together */
    const size_t ring_lost = bytes-n;
    // Descriptor publication precedes byte publication; consumer still checks byte availability.
    if (h->acquisition) {
        auto &a = *h->acquisition;
        esp_rtl_sdr_sample_meta_t tagged = metadata ? *metadata : esp_rtl_sdr_sample_meta_t{};
        tagged.flags |= a.pull_pending_causes;
        if (n && (!metadata || !a.sidecar.push(tagged,n))) {
            a.metadata_drop_bytes += n;
            a.pull_pending_causes |= ESP_RTL_SDR_ACQ_META_OVERRUN | (tagged.flags & rtl_acq::loss_causes);
            n=0;
        } else if (n) a.pull_pending_causes=0;
        if (ring_lost) a.pull_pending_causes |= ESP_RTL_SDR_ACQ_PULL_OVERRUN | (tagged.flags & rtl_acq::loss_causes);
    }
    if (n < bytes || ring_lost) {
        RtlMetricsGuard guard(h->metrics_mux);
        if (n < bytes) h->metrics.consumer_drops += static_cast<uint32_t>(bytes-n);
        if (ring_lost) {
            h->metrics.ring_overrun_bytes += ring_lost;
            h->metrics.ring_overrun_blocks++;
        }
    }
    if (n == 0) {
        return;
    }

    const size_t w = h->pull_w.load(std::memory_order_relaxed);
    const size_t first = h->pull_cap - w;
    if (n <= first) {
        std::memcpy(h->pull_buf + w, data, n);
    } else {
        std::memcpy(h->pull_buf + w, data, first);
        std::memcpy(h->pull_buf, data + first, n - first);
    }
    /* Release: the copy above must be visible before the reader sees the
     * advanced write index. */
    h->pull_w.store((w + n) % h->pull_cap, std::memory_order_release);
    h->progress.pull.mark(now_ms());

    const size_t used = pull_ring_used(h);
    {
        RtlMetricsGuard guard(h->metrics_mux);
        if (used > h->metrics.ring_high_water) h->metrics.ring_high_water = static_cast<uint32_t>(used);
    }
    if (h->pull_sem != nullptr) {
        xSemaphoreGive(h->pull_sem);
    }
}

static void pull_ring_reset(esp_rtl_sdr_handle *h)
{
    // Opt-in descriptors retain old queued samples and their original epochs.
    if (h == nullptr || h->acquisition) return;
    if (h->pull_mux == nullptr) {
        h->pull_generation.fetch_add(1, std::memory_order_release);
        return;
    }
    /* The direct USB path does not take this mutex. Callers drain all URBs
     * or call before the first submission. Task-side publication and reads
     * take it only around a copy, never while waiting for new samples. */
    xSemaphoreTake(h->pull_mux, portMAX_DELAY);
    h->pull_generation.fetch_add(1, std::memory_order_release);
    h->pull_r.store(0, std::memory_order_relaxed);
    h->pull_w.store(0, std::memory_order_relaxed);
    if (h->pull_sem != nullptr) {
        (void)xSemaphoreTake(h->pull_sem, 0); // binary notification from the old generation
    }
    xSemaphoreGive(h->pull_mux);
}

/* Slot delivery runs on a task. A slot may have been dequeued before a
 * concurrent rate change, so validate and copy under the same reset fence. */
static void pull_ring_publish_slot(esp_rtl_sdr_handle *h, const uint8_t *data, size_t bytes,
                                  uint32_t generation, const esp_rtl_sdr_sample_meta_t *metadata)
{
    if (h->acquisition) {
        pull_ring_push(h, data, bytes, metadata);
        return;
    }
    xSemaphoreTake(h->pull_mux, portMAX_DELAY);
    if (generation == h->pull_generation.load(std::memory_order_acquire)) {
        pull_ring_push(h, data, bytes, nullptr);
    } else {
        RtlMetricsGuard guard(h->metrics_mux);
        h->metrics.consumer_drops += static_cast<uint32_t>(bytes);
    }
    xSemaphoreGive(h->pull_mux);
}

/** Tear down pull ring under handle lock (or during uninstall). Fail-closed. */
static void destroy_pull_ring_unlocked(esp_rtl_sdr_handle *h)
{
    if (h == nullptr) {
        return;
    }
    if (h->pull_buf != nullptr) {
        free(h->pull_buf);
        h->pull_buf = nullptr;
    }
    h->pull_cap = 0;
    h->pull_r.store(0, std::memory_order_relaxed);
    h->pull_w.store(0, std::memory_order_relaxed);
    if (h->pull_mux != nullptr) {
        vSemaphoreDelete(h->pull_mux);
        h->pull_mux = nullptr;
    }
    if (h->pull_sem != nullptr) {
        vSemaphoreDelete(h->pull_sem);
        h->pull_sem = nullptr;
    }
}

static constexpr size_t kPullRingAutoMax = 512u * 1024u;
static constexpr size_t kPullRingAutoFloor = 96000u * 2u; /* ~0.1 s @ 960 kS/s CU8 */

static size_t pull_ring_auto_prefer(const esp_rtl_sdr_handle *h)
{
    size_t need = h->cfg.transfer_bytes * h->cfg.transfer_count * 4u;
    if (need < kPullRingAutoFloor) {
        need = kPullRingAutoFloor;
    }
    if (need > kPullRingAutoMax) {
        need = kPullRingAutoMax;
    }
    return need & ~size_t{1};
}

struct PullHeap {
    uint8_t *psram(size_t n) { return static_cast<uint8_t *>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)); }
    uint8_t *internal(size_t n) { return static_cast<uint8_t *>(heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)); }
    size_t internal_budget() {
        // Existing 32 KiB reserve now applies before any internal auto allocation:
        // delivery stack (6 KiB), synchronization objects and application headroom.
        const size_t reserve = 32u * 1024u;
        size_t n = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const size_t total = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (n > total) n = total;
        return n > reserve ? n - reserve : 0;
    }
};

/**
 * Lazy pull-ring init. Serialized on the handle API lock so delivery_task and
 * esp_rtl_sdr_read cannot race a double-alloc or leave a half-initialized ring.
 *
 * Auto size prefers ~4× URB (min ~192 KiB). If that cannot allocate (typical
 * Tab5-class board with no PSRAM), shrink to the largest even internal block
 * down to 64 KiB so default drop-in still works. Explicit pull_ring_bytes
 * stays fail-closed (NO_MEM, no shrink).
 */
static esp_err_t ensure_pull_ring(esp_rtl_sdr_handle *h, TickType_t lock_ticks = kApiLockTicks)
{
    if (h == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    HandleLock lk(h, lock_ticks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }

    if (h->pull_buf != nullptr && h->pull_cap > 0 && h->pull_mux != nullptr &&
        h->pull_sem != nullptr) {
        return ESP_OK;
    }
    /* Incomplete prior attempt must not satisfy a false success path. */
    if (h->pull_buf != nullptr || h->pull_mux != nullptr || h->pull_sem != nullptr ||
        h->pull_cap != 0) {
        destroy_pull_ring_unlocked(h);
    }

    const bool auto_size = (h->cfg.pull_ring_bytes == 0);
    size_t need = auto_size ? pull_ring_auto_prefer(h) : h->cfg.pull_ring_bytes;
    need &= ~size_t{1};
    if (need < 2u) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t prefer = need;
    PullHeap heap;
    const auto placement =
        h->cfg.pull_ring_placement == ESP_RTL_SDR_PULL_RING_INTERNAL ? rtl_usb::PullPlacement::internal :
        h->cfg.pull_ring_placement == ESP_RTL_SDR_PULL_RING_PSRAM ? rtl_usb::PullPlacement::psram :
        rtl_usb::PullPlacement::any;
    uint8_t *buf = rtl_usb::allocate_pull(heap, prefer, auto_size, need, placement);
    if (buf == nullptr) {
        RTL_LOGE(h, "pull ring alloc failed requested=%u auto=%d internal_budget=%u",
                 static_cast<unsigned>(prefer), auto_size, static_cast<unsigned>(heap.internal_budget()));
        return ESP_ERR_NO_MEM;
    }
    if (need != prefer) {
        RTL_LOGW(h, "pull ring auto shrunk %u -> %u bytes; buffering=%u ms at preferred rate",
                 static_cast<unsigned>(prefer), static_cast<unsigned>(need),
                 static_cast<unsigned>(h->preferred_sample_rate_sps ? need * 500u / h->preferred_sample_rate_sps : 0));
    }
    ESP_LOGI(TAG, "pull ring %u bytes auto=%d", static_cast<unsigned>(need),
             auto_size ? 1 : 0);

    SemaphoreHandle_t mux = xSemaphoreCreateMutex();
    SemaphoreHandle_t sem = xSemaphoreCreateBinary();
    if (mux == nullptr || sem == nullptr) {
        if (mux != nullptr) {
            vSemaphoreDelete(mux);
        }
        if (sem != nullptr) {
            vSemaphoreDelete(sem);
        }
        free(buf);
        return ESP_ERR_NO_MEM;
    }

    /* Publish fully-formed ring only after all pieces exist. */
    h->pull_buf = buf;
    h->pull_cap = need;
    h->pull_r.store(0, std::memory_order_relaxed);
    h->pull_w.store(0, std::memory_order_relaxed);
    /* The direct USB producer stays lock-free; task-side users share this
     * mutex with the lifecycle reset. */
    h->pull_mux = mux;
    h->pull_sem = sem;
    return ESP_OK;
}

static void fill_health_info(const esp_rtl_sdr_handle *h, esp_rtl_sdr_health_info_t *out);
static esp_err_t apply_pending_sideband_ep0(esp_rtl_sdr_handle *h);

/** Emit EVT_HEALTH on overall change, or every N IQ blocks while streaming.
 *  See docs/RUNTIME_CONSTANTS.md — apps may poll get_health() at any rate. */
static constexpr uint32_t kHealthPeriodBlocks = 48;

static void delivery_task_fn(void *arg)
{
    auto *h = static_cast<esp_rtl_sdr_handle *>(arg);
    while (h->tasks_run) {
        watchdog_poll(h);
        /* A halted bulk IN endpoint can only be cleared from a task. */
        if (!h->start_inflight.load(std::memory_order_acquire) &&
            h->streaming && h->ep_stall_recover && !h->pause_resubmit &&
            !h->retune_busy && !h->ep0_sideband_busy) {
            bulk_recover_stall(h);
        }
        /* Async EP0 off the USB client task (retune first, then gain/bias). */
        if (!h->start_inflight.load(std::memory_order_acquire) &&
            h->streaming && (h->control_mailbox.pending() & kRetuneControlMask) && !h->retune_busy &&
            !h->ep0_sideband_busy) {
            (void)apply_pending_retune(h, h->control_mailbox.epoch());
        }
        if (!h->start_inflight.load(std::memory_order_acquire) &&
            h->streaming && !h->retune_busy && !h->ep0_sideband_busy &&
            (h->control_mailbox.pending() & kSidebandControlMask)) {
            (void)apply_pending_sideband_ep0(h);
        }

        if (h->filled_q == nullptr) {
            // READ still needs this task for queued hardware controls/recovery.
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        IqSlot *slot = nullptr;
        if (xQueueReceive(h->filled_q, &slot, pdMS_TO_TICKS(50)) != pdTRUE || slot == nullptr) {
            continue;
        }
        esp_rtl_sdr_iq_block_t block{};
        block.data = slot->data;
        block.bytes = slot->bytes;
        block.sequence = slot->sequence;
        block.frequency_hz = slot->frequency_hz;
        block.sample_rate_sps = slot->sample_rate_sps;
        block.host_timestamp_us = slot->host_timestamp_us;
        block.device_id = slot->device_id;
        block.gain_tenth_db = slot->gain_tenth_db;
        block.bandwidth_hz = slot->bandwidth_hz;
        block.flags = slot->flags;

        esp_rtl_sdr_event_cb_t cb = nullptr;
        void *ctx = nullptr;
        esp_rtl_sdr_delivery_mode_t mode = ESP_RTL_SDR_DELIVERY_BOTH;
        bool emit_health = false;
        esp_rtl_sdr_health_info_t health{};
        {
            HandleLock lk(h, kQueryLockTicks);
            if (lk.ok()) {
                cb = h->cfg.event_cb;
                ctx = h->cfg.event_ctx;
                mode = h->cfg.delivery_mode;
                h->health_emit_blocks++;
                if (cb != nullptr && h->streaming) {
                    fill_health_info(h, &health);
                    const bool changed = (health.overall != h->last_emitted_health);
                    const bool periodic =
                        (h->health_emit_blocks % kHealthPeriodBlocks) == 0;
                    if (changed || periodic) {
                        h->last_emitted_health = health.overall;
                        emit_health = true;
                    }
                }
            }
        }

        /* Lazy pull ring: allocate only when mode uses read() and IQ arrives. */
        if (esp_rtl_sdr_delivery_mode_uses_read(mode)) {
            if (ensure_pull_ring(h) == ESP_OK) {
                pull_ring_publish_slot(h, slot->data, slot->bytes, slot->pull_generation,
                                       h->acquisition ? &h->acquisition->slots[slot - h->ring] : nullptr);
            } else {
                HandleLock lk(h, kQueryLockTicks);
                if (lk.ok()) {
                    RtlMetricsGuard guard(h->metrics_mux);
                    h->metrics.consumer_drops +=
                        static_cast<uint32_t>(slot->bytes > 0 ? slot->bytes : 1);
                }
            }
        }

        if (cb != nullptr) {
            if (esp_rtl_sdr_delivery_mode_uses_callback_iq(mode)) {
                emit_after_unlock(h, ESP_RTL_SDR_EVT_IQ_BLOCK, &block, cb, ctx);
                if (h->acquisition) {
                    auto meta = h->acquisition->callback_cursor.deliver(
                        h->acquisition->slots[slot - h->ring], static_cast<uint32_t>(slot->bytes/2));
                    esp_rtl_sdr_iq_block_ex_t extended{slot->data, slot->bytes & ~size_t{1}, meta};
                    emit_after_unlock(h, ESP_RTL_SDR_EVT_IQ_BLOCK_EX, &extended, cb, ctx);
                }
                h->progress.callback.mark(now_ms());
            }
            if (emit_health) {
                emit_after_unlock(h, ESP_RTL_SDR_EVT_HEALTH, &health, cb, ctx);
            }
        }
        (void)xQueueSend(h->free_q, &slot, portMAX_DELAY);
    }
    worker_task_exit(h);
}

static void release_bulk_pool(esp_rtl_sdr_handle *h)
{
    if (h == nullptr) {
        return;
    }
    /* Never free usb_transfer_t while IDF DWC HCD may still own a bulk desc
     * (Tab5 _buffer_parse_bulk assert: desc_status != SUCCESS). */
    if (h->live_urbs > 0) {
        ESP_LOGW(TAG, "free_bulk_pool refused: live_urbs=%u",
                 static_cast<unsigned>(h->live_urbs));
        return;
    }
    if (h->bulk != nullptr) {
        for (uint32_t i = 0; i < h->bulk_num; ++i) {
            if (h->bulk[i] != nullptr) {
                usb_host_transfer_free(h->bulk[i]);
                h->bulk[i] = nullptr;
            }
        }
        free(h->bulk);
        h->bulk = nullptr;
    }
    h->bulk_num = 0;
}

/* Called when a stream ends. With keep_transfers the buffers stay for the next start. */
static void free_bulk_pool(esp_rtl_sdr_handle *h)
{
    if (h == nullptr || (h->cfg.keep_transfers && !h->destroying)) {
        return;
    }
    release_bulk_pool(h);
}

static void fill_bulk_transfer(esp_rtl_sdr_handle *h, usb_transfer_t *x, uint32_t len)
{
    x->device_handle = h->dev; /* a replugged dongle has a new handle */
    x->bEndpointAddress = ESP_RTL_SDR_BULK_EP_IN;
    x->num_bytes = len;
    x->callback = bulk_cb;
    x->context = h;
}

static esp_err_t alloc_bulk_pool(esp_rtl_sdr_handle *h, uint32_t num, uint32_t len)
{
    /* free_bulk_pool() refuses while live_urbs > 0, and this used to carry
     * straight on and overwrite h->bulk with a fresh array - leaking the old
     * array and every usb_transfer_t in it, then allocating a second full
     * pool on top of the first.
     *
     * That is ~64 KiB of DMA-capable memory per restart at 4 x 16384, and it
     * is not hypothetical: stop() deliberately skips free_bulk_pool when the
     * drain times out, so exactly the case that leaves URBs live is the case
     * that reached here. A few stop/start cycles then failed with
     * ESP_ERR_NO_MEM and the receiver stayed dead while the others ran.
     *
     * A stop that timed out has usually completed its URBs by the time
     * anything restarts the stream, so try to reclaim them first. If they
     * really are still live, fail loudly rather than leak - the caller gets
     * an error it can report instead of a receiver that silently never
     * comes back. */
    if (h->live_urbs > 0) {
        (void)drain_live_urbs(h, 800, 300);
    }
    if (h->live_urbs > 0) {
        ESP_LOGE(TAG, "alloc_bulk_pool: %u URBs still live; refusing to leak the pool",
                 static_cast<unsigned>(h->live_urbs));
        return ESP_ERR_INVALID_STATE;
    }
    if (h->bulk != nullptr && h->bulk_num == num && h->bulk_len == len) {
        for (uint32_t i = 0; i < num; ++i) {
            fill_bulk_transfer(h, h->bulk[i], len);
        }
        return ESP_OK;
    }
    release_bulk_pool(h);
    if (h->bulk != nullptr) {
        ESP_LOGE(TAG, "alloc_bulk_pool: previous pool not released");
        return ESP_ERR_INVALID_STATE;
    }
    h->bulk = static_cast<usb_transfer_t **>(calloc(num, sizeof(usb_transfer_t *)));
    if (h->bulk == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    h->bulk_num = num;
    h->bulk_len = len;
    for (uint32_t i = 0; i < num; ++i) {
        esp_err_t ret = usb_host_transfer_alloc(len, 0, &h->bulk[i]);
        if (ret != ESP_OK) {
            RTL_LOGE(h, "USB transfer alloc failed at %u/%u, bytes=%u internal=%u largest_dma=%u: %s",
                     static_cast<unsigned>(i), static_cast<unsigned>(num), static_cast<unsigned>(len),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)), esp_err_to_name(ret));
            release_bulk_pool(h); /* never keep a partial pool */
            return ret;
        }
        fill_bulk_transfer(h, h->bulk[i], len);
    }
    return ESP_OK;
}

static void destroy_iq_ring(esp_rtl_sdr_handle *h)
{
    if (h == nullptr) {
        return;
    }
    for (size_t i = 0; i < kRingDepth; ++i) {
        if (h->ring[i].data != nullptr) {
            free(h->ring[i].data);
            h->ring[i].data = nullptr;
        }
        h->ring[i].capacity = 0;
        h->ring[i].bytes = 0;
    }
    if (h->free_q != nullptr) {
        vQueueDelete(h->free_q);
        h->free_q = nullptr;
    }
    if (h->filled_q != nullptr) {
        vQueueDelete(h->filled_q);
        h->filled_q = nullptr;
    }
}

static esp_err_t ensure_ring(esp_rtl_sdr_handle *h, size_t slot_bytes)
{
    if (h->free_q != nullptr && h->filled_q != nullptr && h->ring[0].data != nullptr) {
        return ESP_OK;
    }
    /* Partial prior failure — tear down before rebuild (fail-closed). */
    destroy_iq_ring(h);

    QueueHandle_t free_q = xQueueCreate(kRingDepth, sizeof(IqSlot *));
    QueueHandle_t filled_q = xQueueCreate(kRingDepth, sizeof(IqSlot *));
    if (free_q == nullptr || filled_q == nullptr) {
        if (free_q) {
            vQueueDelete(free_q);
        }
        if (filled_q) {
            vQueueDelete(filled_q);
        }
        return ESP_ERR_NO_MEM;
    }
    IqSlot temp[kRingDepth]{};
    for (size_t i = 0; i < kRingDepth; ++i) {
        temp[i].capacity = slot_bytes;
        temp[i].data = static_cast<uint8_t *>(
            heap_caps_malloc(slot_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (temp[i].data == nullptr) {
            temp[i].data =
                static_cast<uint8_t *>(heap_caps_malloc(slot_bytes, MALLOC_CAP_INTERNAL));
        }
        if (temp[i].data == nullptr) {
            for (size_t j = 0; j < i; ++j) {
                free(temp[j].data);
            }
            vQueueDelete(free_q);
            vQueueDelete(filled_q);
            return ESP_ERR_NO_MEM;
        }
    }
    h->free_q = free_q;
    h->filled_q = filled_q;
    for (size_t i = 0; i < kRingDepth; ++i) {
        h->ring[i] = temp[i];
        IqSlot *p = &h->ring[i];
        xQueueSend(h->free_q, &p, 0);
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* USB client / host tasks                                                    */
/* -------------------------------------------------------------------------- */

static void str_desc_ascii(const usb_str_desc_t *d, char *out, size_t out_sz)
{
    if (out_sz == 0) {
        return;
    }
    if (d == nullptr) {
        out[0] = '\0';
        return;
    }
    const size_t nchars = (d->bLength > 2) ? (d->bLength - 2) / 2 : 0;
    const size_t n = (nchars < out_sz - 1) ? nchars : out_sz - 1;
    for (size_t i = 0; i < n; ++i) {
        const uint16_t v = d->wData[i];
        out[i] = (v >= 32 && v <= 126) ? static_cast<char>(v) : '?';
    }
    out[n] = '\0';
}

static void fill_topology(const usb_device_info_t *info, uint8_t *parent_addr, uint8_t *hub_port)
{
    if (parent_addr != nullptr) {
        *parent_addr = 0;
    }
    if (hub_port != nullptr) {
        *hub_port = 0;
    }
    if (info == nullptr || info->parent.dev_hdl == nullptr) {
        return;
    }
    if (hub_port != nullptr) {
        *hub_port = info->parent.port_num;
    }
    usb_device_info_t pinfo{};
    if (usb_host_device_info(info->parent.dev_hdl, &pinfo) == ESP_OK && parent_addr != nullptr) {
        *parent_addr = pinfo.dev_addr;
    }
}

static RtlProfileId identify_profile(esp_rtl_sdr_handle *h, usb_device_handle_t dev,
                                     const usb_device_desc_t *dd, const usb_device_info_t *info,
                                     esp_rtl_sdr_device_info_t *out)
{
    if (dd == nullptr || info == nullptr || out == nullptr) {
        return RtlProfileId::Unknown;
    }
    char mfg[48]{}, prod[48]{}, ser[32]{};
    str_desc_ascii(info->str_desc_manufacturer, mfg, sizeof(mfg));
    str_desc_ascii(info->str_desc_product, prod, sizeof(prod));
    str_desc_ascii(info->str_desc_serial_num, ser, sizeof(ser));

    RtlProfileProbeResult probe{};
    RtlProfileId profile = rtl_profile_from_descriptors(dd->idVendor, dd->idProduct, mfg, prod);
    if (profile == RtlProfileId::Unknown && dd->idVendor == kVid && dd->idProduct == kPid) {
        /* ctrl_submit_device pumps client events when probing from client_task. */
        (void)probe_blog_v3_tuner(h, dev, &probe);
        profile = rtl_profile_select(dd->idVendor, dd->idProduct, mfg, prod, probe);
        if (profile == RtlProfileId::Unknown) {
            (void)probe_e4000_tuner(h, dev, &probe);
            profile = rtl_profile_select(dd->idVendor, dd->idProduct, mfg, prod, probe);
        }
    }
    if (profile == RtlProfileId::Unknown) {
        return RtlProfileId::Unknown;
    }
    out->vid = dd->idVendor;
    out->pid = dd->idProduct;
    out->high_speed = (info->speed == USB_SPEED_HIGH);
    out->present = true;
    std::snprintf(out->manufacturer, sizeof(out->manufacturer), "%s", mfg);
    std::snprintf(out->product, sizeof(out->product), "%s", prod);
    std::snprintf(out->serial, sizeof(out->serial), "%s", ser);
    return profile;
}

/** Probe address; if accepted profile, fill candidate and close unless keep_open. */
static bool probe_candidate(esp_rtl_sdr_handle *h, uint8_t addr, DeviceCandidate *out,
                            bool keep_open)
{
    if (h == nullptr || out == nullptr || h->client == nullptr || h->device_gone) {
        return false;
    }
    out->valid = false;
    /* Already owning this address. */
    if (h->dev != nullptr && h->open_addr == addr) {
        out->addr = addr;
        out->parent_addr = h->usb_parent_addr;
        out->hub_port = h->usb_hub_port;
        out->info = h->info;
        out->profile = h->profile;
        out->valid = true;
        return true;
    }
    if (has_deferred_close(h)) return false;
    if (!session_lock()) return false;
    const bool reserved = rtl_probe_claim_try(&s_usb_session.claims, addr, h->logical_index);
    if (!reserved) {
        (void)rtl_claim_check_probe_contention(&s_usb_session.claims, addr, h->logical_index,
                                                h->probe_release_rescans_left != 0 && !h->dev);
        ++s_usb_session.claim_conflicts;
    }
    session_unlock();
    if (!reserved) return false;

    portENTER_CRITICAL(&h->attachment_mux);
    const bool begun = h->attachment.begin();
    portEXIT_CRITICAL(&h->attachment_mux);
    if (!begun) { release_probe_claim(h, addr); return false; }
    usb_device_handle_t dev = nullptr;
    const esp_err_t opened = usb_host_device_open(h->client, addr, &dev);
    portENTER_CRITICAL(&h->attachment_mux);
    h->attachment.opened(opened == ESP_OK ? dev : nullptr);
    portEXIT_CRITICAL(&h->attachment_mux);
    if (opened != ESP_OK) { release_probe_claim(h, addr); return false; }

    // Even failed closes retain the address claim in deferred_close.
    const auto close_probe = [&]() {
        const bool closed = close_device_safely(h, dev, addr);
        portENTER_CRITICAL(&h->attachment_mux);
        const bool was_usable = h->attachment.usable(dev) && !h->device_gone;
        h->attachment.end_temporary();
        portEXIT_CRITICAL(&h->attachment_mux);
        return closed && was_usable;
    };
    const auto usable = [&]() {
        portENTER_CRITICAL(&h->attachment_mux);
        const bool ok = h->attachment.usable(dev) && !h->device_gone && !h->ctrl_inflight;
        portEXIT_CRITICAL(&h->attachment_mux);
        return ok;
    };
    if (!usable()) { (void)close_probe(); return false; }
    const usb_device_desc_t *dd = nullptr;
    usb_device_info_t info{};
    if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK ||
        usb_host_device_info(dev, &info) != ESP_OK) {
        (void)close_probe();
        return false;
    }
    esp_rtl_sdr_device_info_t di{};
    const RtlProfileId profile = identify_profile(h, dev, dd, &info, &di);
    const usb_config_desc_t *config = nullptr;
    const bool usable_config =
        profile != RtlProfileId::Unknown && usb_host_get_active_config_descriptor(dev, &config) == ESP_OK &&
        config != nullptr &&
        rtl_usb::config_has_bulk_in(reinterpret_cast<const uint8_t *>(config), config->wTotalLength,
                                    ESP_RTL_SDR_BULK_EP_IN);
    if (profile != RtlProfileId::Unknown && !usable_config) {
        RTL_LOGW(h, "usb addr=%u: no usable bulk IN endpoint in the configuration descriptor",
                 static_cast<unsigned>(addr));
    }
    if (profile == RtlProfileId::Unknown || !usable_config || !usable()) {
        (void)close_probe();
        return false;
    }
    uint8_t parent_addr = 0;
    uint8_t hub_port = 0;
    fill_topology(&info, &parent_addr, &hub_port);
    out->addr = addr;
    out->parent_addr = parent_addr;
    out->hub_port = hub_port;
    out->info = di;
    out->profile = profile;
    out->valid = true;
    if (keep_open) {
        // Promotion and DEV_GONE classification share one identity fence.
        portENTER_CRITICAL(&h->attachment_mux);
        const bool promoted = !h->device_gone && !h->ctrl_inflight && h->dev == nullptr && h->attachment.promote(dev);
        if (promoted) h->dev = dev;
        portEXIT_CRITICAL(&h->attachment_mux);
        if (promoted) {
            if (session_lock()) {
                rtl_probe_claim_promote(&s_usb_session.claims, addr, h->logical_index);
                session_unlock();
            }
            h->open_addr = addr;
            h->usb_parent_addr = parent_addr;
            h->usb_hub_port = hub_port;
            apply_profile_to_handle(h, profile, di);
            out->valid = !h->device_gone;
            return out->valid;
        }
        (void)close_probe();
        out->valid = false;
        return false;
    }
    const bool valid = usable();
    const bool closed = close_probe();
    out->valid = valid && closed;
    return out->valid;
}

static void rebuild_candidate_list(esp_rtl_sdr_handle *h)
{
    h->candidate_count = 0;
    for (auto &c : h->candidates) {
        c = DeviceCandidate{};
    }
    uint8_t addrs[16];
    int n = 0;
    if (usb_host_device_addr_list_fill(sizeof(addrs), addrs, &n) != ESP_OK || n <= 0) {
        return;
    }
    for (int i = 0; i < n && h->candidate_count < ESP_RTL_SDR_MAX_DEVICES; ++i) {
        /* Never probe a device another handle already owns.
         *
         * probe_candidate() opens the device and runs EP0 control
         * transfers. On a device with an active bulk stream that halts its
         * pipe, and the next resubmit fails with ESP_ERR_INVALID_STATE -
         * the stream dies silently while still reporting STATE_STREAMING.
         * With one dongle this almost never showed; with two it killed the
         * second receiver 5.15 s after start, once per rescan.
         *
         * Applications were left choosing between hot-plug discovery and
         * stable streams. They should not have to: a claimed address is
         * already identified by its owner, so it is carried through as a
         * candidate without being touched. Only unclaimed addresses get
         * the invasive probe. */
        if (!session_lock()) return;
        const bool held_by_other = rtl_claim_check_probe_contention(
            &s_usb_session.claims, addrs[i], h->logical_index, h->probe_release_rescans_left != 0 && !h->dev);
        session_unlock();
        if (held_by_other) {
            DeviceCandidate held{};
            held.addr = addrs[i];
            h->candidates[h->candidate_count++] = held;
            continue;
        }
        DeviceCandidate cand{};
        if (probe_candidate(h, addrs[i], &cand, false)) {
            h->candidates[h->candidate_count++] = cand;
        }
    }
}

static bool serial_matches_preferred(const esp_rtl_sdr_handle *h, const char *serial)
{
    if (h->preferred_serial[0] == '\0') {
        return true;
    }
    return serial != nullptr && std::strcmp(h->preferred_serial, serial) == 0;
}

static bool candidate_claimed_by_other(const esp_rtl_sdr_handle *h, uint8_t addr)
{
    if (!session_lock()) {
        return true;
    }
    const bool taken = rtl_claim_check_probe_contention(
        &s_usb_session.claims, addr, h->logical_index, h->probe_release_rescans_left != 0 && !h->dev);
    session_unlock();
    return taken;
}

/** Open preferred candidate. If fire_events is false, caller emits after unlock. */
static void open_selected_candidate(esp_rtl_sdr_handle *h, bool fire_events = true)
{
    if (h->dev != nullptr || h->device_gone || h->candidate_count == 0) {
        return;
    }
    size_t idx = h->preferred_device_index;
    if (h->preferred_serial[0] != '\0') {
        bool found = false;
        for (size_t i = 0; i < h->candidate_count; ++i) {
            if (std::strcmp(h->candidates[i].info.serial, h->preferred_serial) == 0) {
                idx = i;
                found = true;
                break;
            }
        }
        if (!found) {
            RTL_LOGW(h, "preferred serial not found; no device open");
            return;
        }
    } else if (idx == ESP_RTL_SDR_BIND_ANY || idx >= h->candidate_count) {
        idx = SIZE_MAX;
        for (size_t i = 0; i < h->candidate_count; ++i) {
            if (!candidate_claimed_by_other(h, h->candidates[i].addr)) {
                idx = i;
                break;
            }
        }
        if (idx == SIZE_MAX) {
            RTL_LOGW(h, "no unclaimed RTL-SDR candidate");
            return;
        }
    } else if (candidate_claimed_by_other(h, h->candidates[idx].addr)) {
        RTL_LOGW(h, "candidate index %u addr=%u claimed by another handle",
                 static_cast<unsigned>(idx), static_cast<unsigned>(h->candidates[idx].addr));
        return;
    }
    DeviceCandidate cand{};
    if (!probe_candidate(h, h->candidates[idx].addr, &cand, true)) {
        RTL_LOGW(h, "failed to open candidate index %u addr=%u", static_cast<unsigned>(idx),
                 static_cast<unsigned>(h->candidates[idx].addr));
        return;
    }
    h->preferred_device_index = idx;
    h->enum_index = static_cast<uint8_t>(idx);
    char path[24];
    esp_rtl_sdr_format_usb_path(cand.parent_addr, cand.hub_port, path, sizeof(path));
    RTL_LOGI(h, "USB device opened addr=%u path=%s serial=%s hs=%d index=%u",
             static_cast<unsigned>(cand.addr), path, cand.info.serial,
             static_cast<int>(cand.info.high_speed), static_cast<unsigned>(idx));
    RTL_LOGI(h, "tuner=%s manufacturer=%s product=%s caps=0x%08x",
             rtl_profile_name(cand.profile), cand.info.manufacturer, cand.info.product,
             static_cast<unsigned>(rtl_profile_device_capabilities(cand.profile)));

    if (fire_events) {
        esp_rtl_sdr_event_cb_t cb = h->cfg.event_cb;
        void *ctx = h->cfg.event_ctx;
        if (cb) {
            emit_after_unlock(h, ESP_RTL_SDR_EVT_ENUMERATED, &h->info, cb, ctx);
            emit_after_unlock(h, ESP_RTL_SDR_EVT_READY, nullptr, cb, ctx);
        }
    }
}

/** Probe a new address only after the previous attachment has been closed. */
static void try_open_device(esp_rtl_sdr_handle *h, uint8_t addr)
{
    if (h->dev != nullptr || h->device_gone) {
        return;
    }
    if (candidate_claimed_by_other(h, addr)) {
        RTL_LOGI(h, "usb probe skip addr=%u (claimed by another handle)",
                 static_cast<unsigned>(addr));
        return;
    }
    DeviceCandidate cand{};
    if (!probe_candidate(h, addr, &cand, false)) {
        RTL_LOGW(h, "reject USB addr=%u (not accepted profile)", static_cast<unsigned>(addr));
        return;
    }
    /* Rebuild list and open preferred (may be this device or another). */
    rebuild_candidate_list(h);
    if (!serial_matches_preferred(h, cand.info.serial) && h->preferred_serial[0] != '\0') {
        /* Not the preferred serial; leave closed unless no preference match later. */
        open_selected_candidate(h, false);
        return;
    }
    /* Prefer explicit index when serial unset and bind is not ANY. */
    size_t match_idx = 0;
    for (size_t i = 0; i < h->candidate_count; ++i) {
        if (h->candidates[i].addr == addr) {
            match_idx = i;
            break;
        }
    }
    if (h->preferred_serial[0] == '\0' && h->preferred_device_index != ESP_RTL_SDR_BIND_ANY &&
        match_idx != h->preferred_device_index && h->candidate_count > 1) {
        open_selected_candidate(h, false);
        return;
    }
    if (probe_candidate(h, addr, &cand, true)) {
        h->preferred_device_index = match_idx;
        h->enum_index = static_cast<uint8_t>(match_idx);
        char path[24];
        esp_rtl_sdr_format_usb_path(cand.parent_addr, cand.hub_port, path, sizeof(path));
        RTL_LOGI(h, "USB device opened addr=%u path=%s serial=%s hs=%d",
                 static_cast<unsigned>(cand.addr), path, cand.info.serial,
                 static_cast<int>(cand.info.high_speed));
        RTL_LOGI(h, "tuner=%s caps=0x%08x", rtl_profile_name(cand.profile),
                 static_cast<unsigned>(rtl_profile_device_capabilities(cand.profile)));

    }
}

static void client_event_cb(const usb_host_client_event_msg_t *event, void *arg)
{
    auto *h = static_cast<esp_rtl_sdr_handle *>(arg);
    if (h == nullptr || event == nullptr) {
        return;
    }
    if (event->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        /* ESP-IDF's own enumeration (enum.c) survived long enough to deliver
         * this event, so the fault-guard's risky window is over for now. */
        usb_fault_guard_disarm();
        if (session_lock()) {
            s_usb_session.new_dev_events++;
            session_unlock();
        }
        const uint8_t addr = event->new_dev.address;
        const bool queued = h->probe_q != nullptr && xQueueSend(h->probe_q, &addr, 0) == pdTRUE;
        RTL_LOGI(h, "usb new_device addr=%u queued=%d", static_cast<unsigned>(addr),
                 static_cast<int>(queued));
        if (!queued) {
            RTL_LOGE(h, "usb probe_queue_full addr=%u", static_cast<unsigned>(addr));
        }
    } else if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        portENTER_CRITICAL(&h->attachment_mux);
        const bool active = h->attachment.gone(event->dev_gone.dev_hdl);
        if (active) {
            h->device_gone = true;
            h->control_mailbox.close();
            acquisition_interrupt(h, ESP_RTL_SDR_ACQ_DISCONNECTED);
        }
        portEXIT_CRITICAL(&h->attachment_mux);
        RTL_LOGW(h, "usb dev_gone active=%d addr=%u", static_cast<int>(active),
                 static_cast<unsigned>(h->open_addr));
        if (active && session_lock()) {
            s_usb_session.gone_events++;
            session_unlock();
        }
    }
}

static void host_lib_task_fn(void *arg)
{
    (void)arg;
    while (s_usb_session.host_task_run) {
        uint32_t flags = 0;
        /* 50 ms: faster join on uninstall than 100 ms. */
        usb_host_lib_handle_events(pdMS_TO_TICKS(50), &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            s_usb_session.all_devices_free.store(true, std::memory_order_release);
        }
    }
    s_usb_session.host_task_exited.store(true, std::memory_order_release);
    vTaskDelete(nullptr);
}

static constexpr uint32_t kEnumCheckEveryMs = 500;
static constexpr uint32_t kRootPortOffMs = 300;

/* Detach is not proof of retirement. Pump events between attempts, never
 * force cancellation or close while a previous owner can reach the device. */
static bool release_after_unplug(esp_rtl_sdr_handle *h)
{
    if (h->ep0_sideband_busy.exchange(true)) return false;
    if (h->retune_busy || h->live_urbs != 0 || h->ctrl_inflight) {
        h->ep0_sideband_busy = false;
        return false;
    }
    return true;
}

/**
 * A dongle that fails to enumerate (seen on ESP32-P4 resets with the dongle attached: "ENUM:
 * CHECK_SHORT_DEV_DESC FAILED") is never reported to clients, so nothing retries until it is replugged. When this
 * driver installed the host library and no device on the bus has finished enumeration for a while, power-cycle the
 * root port so the hub state machine enumerates again, backing off 10/20/40/60 s (rtl_usb::EnumRetry).
 * Session-wide: whichever handle's client task gets here first does the check, at most every kEnumCheckEveryMs.
 * A device that is open resets the timer, so a device that has been working never counts as "none".
 */
static void recover_failed_enumeration(esp_rtl_sdr_handle *h)
{
    if (h->dev != nullptr) {
        if (session_lock()) {
            s_usb_session.enum_retry.device_present();
            session_unlock();
        }
        return;
    }
    if (!session_lock()) {
        return;
    }
    const TickType_t tick_now = xTaskGetTickCount();
    const bool somebody_else_owns_host = s_usb_session.external_host || !s_usb_session.host_installed;
    if (somebody_else_owns_host || s_usb_session.bringing_up ||
        (tick_now - s_usb_session.enum_last_scan) < pdMS_TO_TICKS(kEnumCheckEveryMs)) {
        session_unlock();
        return;
    }
    s_usb_session.enum_last_scan = tick_now;
    /* Only fully enumerated devices count: one whose enumeration failed stays in the host library's device list
     * at address 0 until it is unplugged, which is the case this exists for. */
    uint8_t addrs[ESP_RTL_SDR_MAX_DEVICES * 4];
    int addressed = 0;
    const esp_err_t listed = usb_host_device_addr_list_fill(sizeof(addrs), addrs, &addressed);
    if (listed != ESP_OK || addressed > 0) {
        s_usb_session.enum_retry.device_present();
        session_unlock();
        return;
    }
    const uint32_t now_ms = static_cast<uint32_t>(tick_now) * portTICK_PERIOD_MS;
    const uint32_t waited_ms = s_usb_session.enum_retry.current_wait_ms();
    const bool due = s_usb_session.enum_retry.no_device(now_ms);
    session_unlock();
    if (!due) {
        return;
    }

    RTL_LOGW(h, "usb: nothing has enumerated for %u ms, cycling the root port power",
             static_cast<unsigned>(waited_ms));
    /* Re-enumeration is the same risky window install() guards; NEW_DEV or the settle timer disarms it. */
    usb_fault_guard_disarm();
    usb_fault_guard_arm();
    if (usb_host_lib_set_root_port_power(false) == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(kRootPortOffMs));
        (void)usb_host_lib_set_root_port_power(true);
    }
    if (session_lock()) {
        s_usb_session.enum_retry.cycled(static_cast<uint32_t>(xTaskGetTickCount()) * portTICK_PERIOD_MS);
        session_unlock();
    }
}

/**
 * Close a detached device after its active start attempt has finished unwinding.
 * Returns false while startup or API-lock contention requires another client tick.
 */
static bool complete_pending_disconnect(esp_rtl_sdr_handle *h)
{
    HandleLock admission(h, 0);
    if (!admission.ok() || !h->device_gone || h->destroying ||
        h->start_inflight.load(std::memory_order_acquire) || h->stop_inflight.load(std::memory_order_acquire)) return false;
    h->streaming = false;
    h->control_mailbox.close();
    h->state = ESP_RTL_SDR_STATE_FAULT;
    if (!release_after_unplug(h)) return false;
    if (!close_opened_device(h)) {
        h->ep0_sideband_busy = false;
        return false;
    }
    RTL_LOGW(h, "usb disconnected: attachment ownership retired");
    clear_profile_runtime_state(h);
    h->info = {};
    h->info.present = false;
    h->state = ESP_RTL_SDR_STATE_IDLE;
    h->device_gone.store(false, std::memory_order_release);
    h->ep0_sideband_busy = false;
    const uint8_t rescan = 0;
    (void)xQueueSend(h->probe_q, &rescan, 0);
    esp_rtl_sdr_event_cb_t cb = h->cfg.event_cb;
    void *ctx = h->cfg.event_ctx;
    admission.release();
    if (cb) emit_after_unlock(h, ESP_RTL_SDR_EVT_DISCONNECTED, nullptr, cb, ctx);
    return true;
}

static bool take_released_probe_rescan(const esp_rtl_sdr_handle *h)
{
    if (!session_lock()) return false;
    const bool released = rtl_claim_take_probe_rescan(&s_usb_session.claims, h->logical_index);
    session_unlock();
    return released;
}

/** Pump USB completions, finish deferred disconnects, and probe queued attachments. */
static void client_task_fn(void *arg)
{
    auto *h = static_cast<esp_rtl_sdr_handle *>(arg);
    while (h->tasks_run) {
#if CONFIG_ESP_RTL_SDR_P1
        const auto wait = h->ep0_running ? pdMS_TO_TICKS(1) : pdMS_TO_TICKS(20);
        usb_host_client_handle_events(h->client, wait);
        if (h->ep0_running && xSemaphoreTake(h->ep0_gate, 0) == pdTRUE) {
            if (h->ep0_running) ep0_dispatch(h);
            xSemaphoreGive(h->ep0_gate);
        }
#else
        usb_host_client_handle_events(h->client, pdMS_TO_TICKS(20));
#endif
        watchdog_poll(h);
        (void)complete_pending_disconnect(h);
        HandleLock admission(h, 0);
        if (!admission.ok() || h->destroying) continue;
        retry_deferred_closes(h);
        if (has_deferred_close(h) || h->device_gone) continue;
        recover_failed_enumeration(h);
        uint8_t addr = 0;
        const bool queued = xQueueReceive(h->probe_q, &addr, 0) == pdTRUE;
        const bool released = !queued && take_released_probe_rescan(h);
        // Each ordinary request grants a small bounded chain of coalesced
        // release-driven rescans. A retry may wait on a re-claimed address,
        // but cannot cause indefinite probe ping-pong with another client.
        if (queued) h->probe_release_rescans_left = 3;
        else if (!released || h->dev || h->probe_release_rescans_left == 0) continue;
        else --h->probe_release_rescans_left;
        const bool had_device = h->dev != nullptr;
        if (addr == 0) {
            rebuild_candidate_list(h);
            open_selected_candidate(h, false);
        } else {
            try_open_device(h, addr);
        }
        const bool opened = !had_device && h->dev != nullptr && !h->device_gone;
        const auto info = h->info;
        const auto cb = h->cfg.event_cb;
        void *ctx = h->cfg.event_ctx;
        admission.release();
        if (opened && cb) {
            emit_after_unlock(h, ESP_RTL_SDR_EVT_ENUMERATED, &info, cb, ctx);
            emit_after_unlock(h, ESP_RTL_SDR_EVT_READY, nullptr, cb, ctx);
        }
    }
    worker_task_exit(h);
}

static esp_err_t session_acquire(esp_rtl_sdr_handle *h)
{
    if (!session_lock()) {
        return ESP_ERR_NO_MEM;
    }
    const int slot = session_alloc_slot();
    if (slot < 0) {
        session_unlock();
        ESP_LOGE(TAG, "too many concurrent RTL handles (max %u)",
                 static_cast<unsigned>(ESP_RTL_SDR_MAX_DEVICES));
        return ESP_ERR_NO_MEM;
    }
    h->logical_index = static_cast<uint8_t>(slot);
    std::snprintf(h->log_id, sizeof(h->log_id), "RTL%u",
                  static_cast<unsigned>(slot) % ESP_RTL_SDR_MAX_DEVICES);

    const TickType_t acquire_at = xTaskGetTickCount();
    while (s_usb_session.bringing_up) {
        session_unlock();
        vTaskDelay(pdMS_TO_TICKS(5));
        if (!session_lock()) return ESP_ERR_NO_MEM;
        if (xTaskGetTickCount() - acquire_at >= pdMS_TO_TICKS(2000)) {
            session_free_slot(slot);
            h->logical_index = 0xFF;
            session_unlock();
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
    }
    // A failed final teardown retains its session; do not resurrect a stopped host.
    if (s_usb_session.teardown_pending || (s_usb_session.host_installed && !s_usb_session.host_task_run)) {
        session_free_slot(slot);
        h->logical_index = 0xFF;
        session_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    const bool first = (s_usb_session.refcount == 0);
    if (first) {
        s_usb_session.external_host = h->cfg.host_library_already_installed;
        rtl_claim_clear(&s_usb_session.claims);
        s_usb_session.new_dev_events = 0;
        s_usb_session.gone_events = 0;
        s_usb_session.claim_conflicts = 0;
        if (!s_usb_session.external_host) {
            s_usb_session.bringing_up = true;
        }
    }
    s_usb_session.refcount++;
    const bool need_install = first && !s_usb_session.external_host;
    session_unlock();

    h->owns_host = false;
    h->host_task = nullptr;

    if (need_install) {
        usb_host_config_t hc{};
        hc.intr_flags = ESP_INTR_FLAG_LEVEL1;
        hc.root_port_unpowered = true;
        /*
         * Do not set peripheral_map here: field is not present on all IDF 5.3/5.4
         * headers. Default install selects the primary HS host on ESP32-P4.
         */
        esp_err_t ret = usb_host_install(&hc);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "usb_host_install: %s", esp_err_to_name(ret));
            if (session_lock()) {
                s_usb_session.refcount--;
                s_usb_session.bringing_up = false;
                session_free_slot(slot);
                session_unlock();
            }
            h->logical_index = 0xFF;
            return ret;
        }
        if (session_lock()) {
            s_usb_session.host_installed = true;
            s_usb_session.host_task_run = true;
            s_usb_session.host_task_exited = false;
            s_usb_session.all_devices_free = false;
            session_unlock();
        }
        if (xTaskCreatePinnedToCore(host_lib_task_fn, "rtl_usb_lib", 4096, nullptr, kUsbPrio,
                                    &s_usb_session.host_task, kUsbCore) != pdPASS) {
            const esp_err_t cleanup = usb_host_uninstall();
            if (session_lock()) {
                s_usb_session.host_task_run = false;
                s_usb_session.host_task_exited = true; // no task was created
                s_usb_session.bringing_up = false;
                if (cleanup == ESP_OK) {
                    s_usb_session.host_installed = false;
                    s_usb_session.refcount--;
                    session_free_slot(slot);
                    h->logical_index = 0xFF;
                } else {
                    s_usb_session.teardown_pending = true;
                    ESP_LOGE(TAG, "host task creation rollback retained USB host: %s", esp_err_to_name(cleanup));
                }
                session_unlock();
            }
            return ESP_ERR_NO_MEM;
        }
        ret = usb_host_lib_set_root_port_power(true);
        if (session_lock()) {
            s_usb_session.teardown_pending = ret != ESP_OK;
            s_usb_session.bringing_up = false;
            session_unlock();
        }
        if (ret != ESP_OK) return ret;
        RTL_LOGI(h, "USB host session started (shared)");
    } else {
        RTL_LOGI(h, "USB host session joined refcount now includes this handle");
    }
    return ESP_OK;
}

struct SessionShutdown {
    esp_err_t free_devices() {
        if (!s_usb_session.host_task_run) return ESP_OK; // retry after a failed join/uninstall
        if (s_usb_session.free_requested && s_usb_session.all_devices_free.load(std::memory_order_acquire)) return ESP_OK;
        s_usb_session.all_devices_free = false;
        s_usb_session.free_requested = true;
        const esp_err_t err = usb_host_device_free_all();
        if (err == ESP_OK) {
            // No enumerated devices does not prove the enumeration EP0 pipe is gone.
            // IDF exposes no public enumeration-idle query; retain the host safely.
            ESP_LOGE(TAG, "uninstall: empty device list cannot prove enumeration idle; host retained");
            return ESP_ERR_INVALID_STATE;
        }
        if (err != ESP_ERR_NOT_FINISHED) return err;
        const TickType_t start = xTaskGetTickCount();
        while (!s_usb_session.all_devices_free.load(std::memory_order_acquire)) {
            if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(2000)) return ESP_RTL_SDR_ERR_TIMEOUT;
            vTaskDelay(1);
        }
        return ESP_OK;
    }
    void stop_events() { s_usb_session.host_task_run = false; }
    esp_err_t join_events() {
        const TickType_t start = xTaskGetTickCount();
        while (!s_usb_session.host_task_exited.load(std::memory_order_acquire)) {
            if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(500)) return ESP_RTL_SDR_ERR_TIMEOUT;
            vTaskDelay(1);
        }
        return ESP_OK;
    }
    esp_err_t uninstall() { return usb_host_uninstall(); }
};

static esp_err_t session_release(esp_rtl_sdr_handle *h)
{
    if (h == nullptr || h->logical_index >= ESP_RTL_SDR_MAX_DEVICES) return ESP_OK;
    if (!session_lock()) return ESP_ERR_NO_MEM;
    // Serialize the final release with acquire and other releases. The host task
    // does not take this mutex, so it can finish device cleanup while we wait.
    if (s_usb_session.refcount == 1 && s_usb_session.host_installed && !s_usb_session.external_host) {
        s_usb_session.teardown_pending = true;
        SessionShutdown host;
        const esp_err_t err = rtl_usb::shutdown_host(host);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "USB session retained after teardown failure: %s", esp_err_to_name(err));
            session_unlock();
            return err;
        }
        s_usb_session.host_installed = false;
        s_usb_session.teardown_pending = false;
        s_usb_session.free_requested = false;
        s_usb_session.host_task = nullptr;
    }
    session_free_slot(h->logical_index);
    --s_usb_session.refcount;
    h->logical_index = 0xFF;
    session_unlock();
    return ESP_OK;
}

static esp_err_t start_usb_stack(esp_rtl_sdr_handle *h)
{
    h->tasks_run = true;
    h->worker_task_count = 0;
    h->probe_q = xQueueCreate(kProbeQueueDepth, sizeof(uint8_t));
    if (h->probe_q == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = session_acquire(h);
    if (ret != ESP_OK) {
        return ret;
    }

    usb_host_client_config_t cc{};
    cc.is_synchronous = false;
    cc.max_num_event_msg = 8;
    cc.async.client_event_callback = client_event_cb;
    cc.async.callback_arg = h;
    ret = usb_host_client_register(&cc, &h->client);
    if (ret != ESP_OK) {
        return ret;
    }
    h->client_registered = true;

    const UBaseType_t prio =
        h->cfg.usb_task_priority ? h->cfg.usb_task_priority : kClientPrio;
    const BaseType_t core =
        (h->cfg.usb_task_core_id == 0xFF) ? kUsbCore : h->cfg.usb_task_core_id;
    char cli_name[12];
    std::snprintf(cli_name, sizeof(cli_name), "rtl_cli%u",
                  static_cast<unsigned>(h->logical_index));
    if (xTaskCreatePinnedToCore(client_task_fn, cli_name, 6144, h, prio, &h->client_task,
                                core) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    h->worker_task_count++;

    /* Scan already-attached devices from the registered client's task. */
    const uint8_t rescan = 0;
    if (xQueueSend(h->probe_q, &rescan, 0) != pdTRUE) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Lifecycle                                                                  */
/* -------------------------------------------------------------------------- */

esp_err_t esp_rtl_sdr_install(const esp_rtl_sdr_config_t *config,
                                 esp_rtl_sdr_handle_t *out_handle)
{
    if (out_handle != nullptr) {
        *out_handle = nullptr;
    }
    if (config == nullptr || out_handle == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t verr = esp_rtl_sdr_config_validate(config);
    if (verr != ESP_OK) {
        return verr;
    }

    auto *h = new (std::nothrow) esp_rtl_sdr_handle();
    if (h == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    h->lock = xSemaphoreCreateMutex();
    h->ctrl_sem = xSemaphoreCreateBinary();
    h->ctrl_mutex = xSemaphoreCreateMutex();
    h->bulk_done_sem = xSemaphoreCreateCounting(ESP_RTL_SDR_MAX_XFER_COUNT, 0);
    if (h->lock == nullptr || h->ctrl_sem == nullptr || h->ctrl_mutex == nullptr ||
        h->bulk_done_sem == nullptr) {
        destroy_install_sync_objects(h);
        delete h;
        return ESP_ERR_NO_MEM;
    }

    h->magic = kHandleMagic;
    {
        esp_rtl_sdr_config_t full;
        esp_rtl_sdr_config_default(&full);
        std::memcpy(&full, config, config->struct_size);
        full.struct_size = sizeof(full);
        h->cfg = full;
    }
    h->state = ESP_RTL_SDR_STATE_IDLE;
    clear_profile_runtime_state(h);
    h->info = {};
    h->info.present = false;
    h->preferred_device_index = h->cfg.bind_device_index;
    if (h->cfg.bind_serial[0] != '\0') {
        std::snprintf(h->preferred_serial, sizeof(h->preferred_serial), "%s",
                      h->cfg.bind_serial);
    }

    if (usb_host_transfer_alloc(kCtrlXferBytes, 0, &h->ctrl_xfer) != ESP_OK) {
        h->magic = 0;
        destroy_install_sync_objects(h);
        delete h;
        return ESP_ERR_NO_MEM;
    }

    if (usb_fault_guard_boot_check()) {
        s_usb_fault_guard_safe_mode_this_boot = true;
        ESP_LOGE(TAG,
                 "USB fault guard latched: %u consecutive enumeration-time panics; "
                 "skipping usb_host_install this boot. Call "
                 "esp_rtl_sdr_usb_fault_guard_reset() to retry.",
                 static_cast<unsigned>(s_usb_fault_guard.panic_count));
        h->magic = 0;
        usb_host_transfer_free(h->ctrl_xfer);
        h->ctrl_xfer = nullptr;
        destroy_install_sync_objects(h);
        delete h;
        return ESP_RTL_SDR_ERR_USB_SAFE_MODE;
    }
    s_usb_fault_guard_safe_mode_this_boot = false;

    usb_fault_guard_arm();
    esp_err_t ret = start_usb_stack(h);
    if (ret != ESP_OK) {
        /* Failed for a reason unrelated to a crash (e.g. ENOMEM) — don't
         * hold the guard armed across a boot where nothing will run. */
        usb_fault_guard_disarm();
        const esp_err_t cleanup = esp_rtl_sdr_uninstall(h);
        if (cleanup != ESP_OK) {
            *out_handle = h;
            RTL_LOGE(h, "install failed; cleanup handle returned, uninstall retry required: %s",
                     esp_err_to_name(cleanup));
        }
        return ret;
    }

    RTL_LOGI(h, "install v%s caps=0x%08x xfer=%ux%u bind=%s",
             esp_rtl_sdr_get_version_string(),
             static_cast<unsigned>(esp_rtl_sdr_get_capabilities()),
             static_cast<unsigned>(config->transfer_count),
             static_cast<unsigned>(config->transfer_bytes),
             h->preferred_device_index == ESP_RTL_SDR_BIND_ANY ? "any" : "index");
    *out_handle = h;
    return ESP_OK;
}

static esp_err_t stop_stream_internal(esp_rtl_sdr_handle *h, uint32_t timeout_ms, bool keep_bias = false);

esp_err_t esp_rtl_sdr_uninstall(esp_rtl_sdr_handle_t handle)
{
    if (handle == nullptr) {
        return ESP_OK;
    }
    if (handle->magic != kHandleMagic || handle->lock == nullptr) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    {
        HandleLock lk(handle, kUninstallLockTicks);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        const auto self = xTaskGetCurrentTaskHandle();
        portENTER_CRITICAL(&handle->callback_mux);
        const bool reentrant = handle->callbacks.contains(self);
        const bool busy = !handle->callbacks.empty() || handle->retune_busy || handle->uninstall_active ||
            handle->start_inflight.load(std::memory_order_acquire) ||
            handle->stop_inflight.load(std::memory_order_acquire);
        if (!reentrant && !busy) {
            handle->uninstall_active = true;
            handle->destroying = true;
        }
        portEXIT_CRITICAL(&handle->callback_mux);
        if (reentrant) return ESP_RTL_SDR_ERR_REENTRANT;
        if (busy) return ESP_RTL_SDR_ERR_BUSY;
        handle->control_mailbox.close();
    }

    auto retain = [&](esp_err_t err) {
        HandleLock lk(handle);
        handle->uninstall_active = false;
        set_error_unlocked(handle, err);
        RTL_LOGE(handle, "uninstall incomplete; handle retained, retry uninstall: %s", esp_err_to_name(err));
        return err;
    };
    usb_fault_guard_disarm();
    // Keep the event pump alive through drain and any retained bias OFF write.
    if (handle->tasks_run) {
        const esp_err_t stopped = stop_stream_internal(handle, ESP_RTL_SDR_DEFAULT_STOP_TIMEOUT_MS);
        if (stopped != ESP_OK) return retain(stopped);
    }
    handle->tasks_run = false;
    const TickType_t joined_at = xTaskGetTickCount();
    while (handle->workers_exited.load(std::memory_order_acquire) < handle->worker_task_count) {
        if (xTaskGetTickCount() - joined_at >= pdMS_TO_TICKS(2000)) return retain(ESP_RTL_SDR_ERR_TIMEOUT);
        vTaskDelay(1);
    }
    handle->client_task = nullptr;
    handle->delivery_task = nullptr;
    if (handle->client_registered) {
        // A previous join timeout may have left completions pending without a worker.
        (void)usb_host_client_handle_events(handle->client, 0);
    }
    if (handle->live_urbs != 0 || handle->ctrl_inflight.load(std::memory_order_acquire)) {
        return retain(ESP_RTL_SDR_ERR_TIMEOUT);
    }
    if (!close_opened_device(handle)) return retain(ESP_ERR_INVALID_STATE);
    retry_deferred_closes(handle);
    for (auto dev : handle->deferred_close) {
        if (dev != nullptr) return retain(ESP_ERR_INVALID_STATE);
    }
    if (handle->client_registered) {
        const esp_err_t err = usb_host_client_deregister(handle->client);
        if (err != ESP_OK) return retain(err);
        handle->client_registered = false;
    }
    const esp_err_t released = session_release(handle);
    if (released != ESP_OK) return retain(released);

    free_bulk_pool(handle);
    if (handle->ctrl_xfer) {
        usb_host_transfer_free(handle->ctrl_xfer);
        handle->ctrl_xfer = nullptr;
    }
    destroy_iq_ring(handle);
    destroy_pull_ring_unlocked(handle);
    if (handle->acquisition) {
        RTL_LOGI(handle, "acquisition metadata-pressure drops=%llu bytes",
                 static_cast<unsigned long long>(handle->acquisition->metadata_drop_bytes));
        handle->acquisition->~AcquisitionRuntime();
        free(handle->acquisition);
        handle->acquisition = nullptr;
    }
    if (handle->probe_q) {
        vQueueDelete(handle->probe_q);
        handle->probe_q = nullptr;
    }

    HandleLock lk(handle, kUninstallLockTicks);
    handle->magic = 0;
    handle->state = ESP_RTL_SDR_STATE_UNINSTALLED;
    SemaphoreHandle_t lock = handle->lock;
    handle->lock = nullptr;
    lk.release();
    if (handle->ctrl_sem) {
        vSemaphoreDelete(handle->ctrl_sem);
    }
    if (handle->ctrl_mutex) {
        vSemaphoreDelete(handle->ctrl_mutex);
    }
    if (handle->bulk_done_sem) {
        vSemaphoreDelete(handle->bulk_done_sem);
    }
    if (lock) {
        (void)xSemaphoreTake(lock, 0);
        vSemaphoreDelete(lock);
    }
    delete handle;
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Queries                                                                    */
/* -------------------------------------------------------------------------- */

esp_rtl_sdr_state_t esp_rtl_sdr_get_state(esp_rtl_sdr_handle_t handle)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_STATE_UNINSTALLED;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_STATE_FAULT;
    }
    return handle->state;
}

esp_err_t esp_rtl_sdr_get_last_error(esp_rtl_sdr_handle_t handle)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    RtlMetricsGuard guard(handle->metrics_mux);
    return handle->last_error;
}

esp_rtl_sdr_profile_t esp_rtl_sdr_get_profile(esp_rtl_sdr_handle_t handle)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_PROFILE_UNKNOWN;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_PROFILE_UNKNOWN;
    }
    return rtl_profile_to_public(handle->profile);
}

uint32_t esp_rtl_sdr_get_device_capabilities(esp_rtl_sdr_handle_t handle)
{
    if (!handle_ok(handle)) {
        return 0;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return 0;
    }
    return handle->device_caps;
}

esp_err_t esp_rtl_sdr_get_device_info(esp_rtl_sdr_handle_t handle,
                                         esp_rtl_sdr_device_info_t *out_info)
{
    if (out_info == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    *out_info = handle->info;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_metrics(esp_rtl_sdr_handle_t handle,
                                     esp_rtl_sdr_metrics_t *out_metrics)
{
    if (out_metrics == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    uint32_t started_ms;
    {
        RtlMetricsGuard guard(handle->metrics_mux);
        *out_metrics = handle->metrics;
        started_ms = handle->stream_start_ms;
    }
    if (handle->state == ESP_RTL_SDR_STATE_STREAMING && started_ms != 0) {
        out_metrics->uptime_ms = now_ms() - started_ms;
        if (out_metrics->uptime_ms > 0) {
            out_metrics->effective_sps = static_cast<uint32_t>(
                (out_metrics->bytes_total * 500ull) / out_metrics->uptime_ms);
        }
    }
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_progress(esp_rtl_sdr_handle_t handle,
                                  esp_rtl_sdr_progress_t *out)
{
    if (!out || out->struct_size != sizeof(*out)) return ESP_ERR_INVALID_ARG;
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    const auto &p = handle->progress;
    esp_rtl_sdr_progress_t snapshot{};
    snapshot.struct_size = sizeof(snapshot);
    snapshot.status = p.status.load();
    snapshot.watchdog_fault = p.fault.load();
    snapshot.observed_ms = now_ms();
    snapshot.last_poll_ms = p.last_poll_ms.load();
    snapshot.watchdog_budget_ms = p.budget_ms.load();
    snapshot.outstanding_urbs = handle->live_urbs.load();
    snapshot.control_inflight = handle->ctrl_inflight.load();
    snapshot.transition_active = handle->start_inflight || handle->stop_inflight || handle->ep0_sideband_busy || handle->pause_resubmit;
    const auto stamp = [](const rtl_progress::Stamp &v, uint32_t &count, uint32_t &ms) {
        count = v.count.load(std::memory_order_acquire);
        ms = count ? v.ms.load(std::memory_order_acquire) : 0;
    };
    stamp(p.submit,snapshot.submit_count,snapshot.last_submit_ms);
    stamp(p.completion,snapshot.completion_count,snapshot.last_completion_ms);
    stamp(p.iq,snapshot.iq_count,snapshot.last_iq_ms);
    stamp(p.pull,snapshot.pull_publish_count,snapshot.last_pull_publish_ms);
    stamp(p.callback,snapshot.callback_return_count,snapshot.last_callback_return_ms);
    stamp(p.successful_completion,snapshot.successful_completion_count,snapshot.last_successful_completion_ms);
    snapshot.failed_completion_count = p.failed_completion.load();
    snapshot.canceled_completion_count = p.canceled_completion.load();
    snapshot.timeout_completion_count = p.timeout_completion.load();
    snapshot.failed_submit_count = p.failed_submit.load();
    snapshot.retirement_count = p.retirement.load();
    snapshot.recovery_attempt_count = handle->ep_recoveries.load();
    snapshot.recovery_resume_count = p.recovery_resume.load();
    snapshot.recovery_failure_count = p.recovery_failure.load();
    snapshot.transport_fault = p.transport_fault.load(std::memory_order_acquire);
    snapshot.transport_error = p.transport_error.load(std::memory_order_relaxed);
    *out = snapshot;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_identity(esp_rtl_sdr_handle_t handle, esp_rtl_sdr_identity_t *out)
{
    if (out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    esp_rtl_sdr_identity_default(out);
    out->logical_index = handle->logical_index;
    out->usb_addr = handle->open_addr;
    out->parent_addr = handle->usb_parent_addr;
    out->hub_port = handle->usb_hub_port;
    out->enum_index = handle->enum_index;
    out->vid = handle->info.vid;
    out->pid = handle->info.pid;
    std::snprintf(out->serial, sizeof(out->serial), "%s", handle->info.serial);
    std::snprintf(out->manufacturer, sizeof(out->manufacturer), "%s", handle->info.manufacturer);
    std::snprintf(out->product, sizeof(out->product), "%s", handle->info.product);
    esp_rtl_sdr_format_usb_path(handle->usb_parent_addr, handle->usb_hub_port, out->usb_path,
                                sizeof(out->usb_path));
    out->high_speed = handle->info.high_speed;
    out->present = handle->info.present && handle->dev != nullptr;
    out->profile = rtl_profile_to_public(handle->profile);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_logical_index(esp_rtl_sdr_handle_t handle, uint8_t *out_index)
{
    if (out_index == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    *out_index = handle->logical_index;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_capture_meta(esp_rtl_sdr_handle_t handle,
                                       esp_rtl_sdr_capture_meta_t *out)
{
    if (out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    ControlQueryGuard query(handle);
    if (!query.ok()) return ESP_RTL_SDR_ERR_BUSY;
    const bool uncertain = handle->state == ESP_RTL_SDR_STATE_FAULT ||
        (handle->state == ESP_RTL_SDR_STATE_STREAMING &&
         (!handle->control_configuration_certain || handle->device_gone));
    const uint32_t center = uncertain ? 0 : (handle->frequency_hz != 0
        ? handle->frequency_hz.load() : handle->preferred_frequency_hz.load());
    const uint32_t tuner = uncertain ? 0 : handle->profile == RtlProfileId::E4000 &&
                                  handle->state == ESP_RTL_SDR_STATE_STREAMING
                               ? handle->last_lo_hz
                               : hf_direct_route(handle, center)
                               ? center
                               : esp_rtl_sdr_tuner_frequency_hz(center);
    uint32_t sequence, drops, errors;
    int64_t timestamp;
    {
        RtlMetricsGuard guard(handle->metrics_mux);
        sequence = handle->iq_sequence;
        timestamp = handle->last_xfer_timestamp_us;
        drops = handle->metrics.consumer_drops;
        errors = handle->usb_xfer_errors;
    }
    esp_rtl_sdr_fill_capture_meta(
        out, handle->logical_index, handle->open_addr, handle->usb_hub_port, sequence,
        timestamp, 0, center, tuner, handle->sample_rate_sps,
        static_cast<uint8_t>(handle->gain_mode), handle->gain_tenth_db,
        static_cast<int>(handle->freq_correction_ppm), rtl_profile_to_public(handle->profile),
        handle->bias_tee_want, handle->state, drops, errors, uncertain ? ESP_RTL_SDR_IQ_FLAG_CONTROL_UNCERTAIN : 0);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_stream_stats(esp_rtl_sdr_handle_t handle,
                                       esp_rtl_sdr_stream_stats_t *out)
{
    if (out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    esp_rtl_sdr_stream_stats_default(out);
    out->device_id = handle->logical_index;
    uint32_t started_ms;
    {
        RtlMetricsGuard guard(handle->metrics_mux);
        out->bytes_received = handle->metrics.bytes_total;
        out->slot_starve_blocks = handle->metrics.slot_starve_blocks;
        out->ring_overrun_blocks = handle->metrics.ring_overrun_blocks;
        out->ring_overrun_bytes = handle->metrics.ring_overrun_bytes;
        out->pull_lock_miss_blocks = handle->metrics.pull_lock_miss_blocks;
        out->pull_lock_miss_bytes = handle->metrics.pull_lock_miss_bytes;
        out->bytes_consumed = handle->metrics.bytes_consumed;
        out->ring_high_water_bytes = handle->metrics.ring_high_water;
        out->samples_received = handle->metrics.bytes_total / 2u;
        out->usb_transfer_count = handle->usb_xfer_count;
        out->usb_transfer_errors = handle->usb_xfer_errors;
        out->usb_timeouts = handle->usb_timeouts;
        out->short_transfers = handle->metrics.short_transfers;
        out->buffer_overruns = handle->metrics.overruns;
        out->dropped_buffers = handle->metrics.consumer_drops;
        out->queue_high_water = handle->queue_high_water;
        out->last_transfer_timestamp_us = handle->last_xfer_timestamp_us;
        started_ms = handle->stream_start_ms;
    }
    if (handle->state == ESP_RTL_SDR_STATE_STREAMING && started_ms != 0) {
        out->stream_uptime_ms = now_ms() - started_ms;
        if (out->stream_uptime_ms > 0) {
            out->effective_sample_rate = static_cast<uint32_t>(
                (out->bytes_received * 500ull) / out->stream_uptime_ms);
        }
    }
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_hub_stats(esp_rtl_sdr_handle_t handle, esp_rtl_sdr_hub_stats_t *out)
{
    (void)handle;
    if (out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    session_fill_hub_stats(out);
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Streaming                                                                  */
/* -------------------------------------------------------------------------- */

static esp_err_t stop_stream_internal(esp_rtl_sdr_handle *h, uint32_t timeout_ms, bool keep_bias)
{
    if (timeout_ms == 0) {
        timeout_ms = ESP_RTL_SDR_DEFAULT_STOP_TIMEOUT_MS;
    }
    if (timeout_ms > ESP_RTL_SDR_MAX_TIMEOUT_MS) {
        timeout_ms = ESP_RTL_SDR_MAX_TIMEOUT_MS;
    }

    /* Stop owns the same EP0 window as live retune/sideband, so a queued
     * bias ON can never race the final OFF cleanup. */
    const int64_t deadline_us = esp_timer_get_time() +
                                static_cast<int64_t>(timeout_ms) * 1000;
    while (h->ep0_sideband_busy.exchange(true)) {
        if (esp_timer_get_time() >= deadline_us) return ESP_RTL_SDR_ERR_TIMEOUT;
        vTaskDelay(1);
    }

    // A callback may be waiting for the calling application task. Do not
    // wait on it or let STOPPED overtake an admitted retune event pair.
    if (h->retune_busy) {
        h->ep0_sideband_busy = false;
        return ESP_RTL_SDR_ERR_BUSY;
    }
    const bool may_retain_bias = h->streaming && !h->device_gone && h->state == ESP_RTL_SDR_STATE_STREAMING;
    const bool was_streaming = h->streaming || h->state == ESP_RTL_SDR_STATE_STREAMING ||
                               h->state == ESP_RTL_SDR_STATE_STOPPING;
    h->state = ESP_RTL_SDR_STATE_STOPPING;
    h->pause_resubmit = true;
    h->streaming = false;
    h->frontend_applied_valid = false;
    // A pending OFF must not be discarded into a retained ON across stop.
    // EP0 is owned and stop admission excludes new live publishers.
    const auto bias_request = h->control_mailbox.peek(rtl_control::Kind::Bias);
    const bool bias_off_queued = bias_request.revision && !bias_request.value;
    h->control_mailbox.close();
    /* keep_bias (public stop only): bias is the owner's accessory switch (an LNA), not part of the stream. A
     * stop/start on the same attached dongle leaves it as the owner set it. Uninstall, a failed start, reset,
     * detach and any bias error still clear it, so a fresh attachment always starts OFF. */
    const bool bias_was_on = h->bias_kept_across_stop ||
        (h->bias_tee_want && (h->device_caps & ESP_RTL_SDR_CAP_BIAS_TEE) != 0);
    const bool retain_bias = keep_bias && may_retain_bias && bias_was_on && h->bias_tee_want && !bias_off_queued;
    // Keep the marker across drain/OFF failures. A retry then checks the
    // physical switch even if the stream interface was already released.
    h->bias_kept_across_stop = bias_was_on;
    if (!bias_was_on) rtl_profile_clear_bias_request(h->bias_tee_want);
    h->bandwidth_applied_valid = false;
    h->bandwidth_requested_hz = 0;

    /* Same order as bulk_pause_and_drain (shared drain_live_urbs): poll natural
     * completions first, halt/flush/clear only if still live, poll again.
     * stop clears streaming before drain, so call the helper directly (pause
     * early-returns when !streaming). Never free_bulk_pool while live_urbs>0
     * — that races Tab5 DWC HCD (_buffer_parse_bulk desc_status assert) on
     * band-switch stop->start (e.g. POCSAG). */
    uint32_t poll_ms = 800;
    uint32_t flush_ms = 300;
    if (timeout_ms < poll_ms + flush_ms) {
        flush_ms = timeout_ms / 4;
        poll_ms = timeout_ms - flush_ms;
    }
    const bool drained = drain_live_urbs(h, poll_ms, flush_ms);

    if (drained) {
        /* Hygiene for next start after live_urbs is verified 0. */
        if (h->bulk_done_sem != nullptr) {
            while (xSemaphoreTake(h->bulk_done_sem, 0) == pdTRUE) {
            }
        }
        h->live_urbs = 0;
        h->pause_resubmit = false;
    } else {
        ESP_LOGW(TAG, "stop: drain timeout live_urbs=%u; skip free_bulk_pool",
                 static_cast<unsigned>(h->live_urbs));
        /* Keep pause_resubmit so late bulk_cb does not resubmit. */
    }

    esp_err_t cleanup_error = drained ? ESP_OK : ESP_RTL_SDR_ERR_TIMEOUT;
    if (drained && h->ctrl_inflight.load(std::memory_order_acquire)) {
        cleanup_error = ESP_RTL_SDR_ERR_TIMEOUT;
        RTL_LOGW(h, "stop: control transfer still outstanding; retain interface");
    }
    if (cleanup_error == ESP_OK && bias_was_on && !retain_bias) {
        // This also handles uninstall after public stop released the interface.
        cleanup_error = clear_retained_bias(h);
    }
    if (cleanup_error == ESP_OK && h->iface_claimed && h->dev != nullptr) {
        if (!h->device_gone) run_cleanup_best_effort(h, bias_was_on);
        if (h->ctrl_inflight.load(std::memory_order_acquire)) {
            cleanup_error = ESP_RTL_SDR_ERR_TIMEOUT;
            RTL_LOGW(h, "stop: cleanup control still outstanding; retain interface");
        } else {
            const esp_err_t released = usb_host_interface_release(h->client, h->dev, 0);
            if (released == ESP_OK) h->iface_claimed = false;
            else {
                cleanup_error = ESP_RTL_SDR_ERR_USB;
                RTL_LOGE(h, "stop: interface release failed: %s; retain claim", esp_err_to_name(released));
            }
        }
    }

    if (drained) {
        free_bulk_pool(h);
        /* The direct USB producer is lock-free. Only reset after retirement;
         * if draining failed, stream start resets before its first submit. */
        pull_ring_reset(h);
    }
    { RtlMetricsGuard guard(h->metrics_mux); h->stream_start_ms = 0; }
    if (cleanup_error == ESP_OK) {
        h->state = ESP_RTL_SDR_STATE_IDLE;
        set_error_unlocked(h, ESP_OK);
    } else {
        h->state = ESP_RTL_SDR_STATE_FAULT;
        h->pause_resubmit = true;
        set_error_unlocked(h, cleanup_error);
    }

    h->ep0_sideband_busy = false;
    if (was_streaming && !h->destroying) {
        esp_rtl_sdr_event_cb_t cb = h->cfg.event_cb;
        void *ctx = h->cfg.event_ctx;
        if (cb) {
            emit_after_unlock(h, ESP_RTL_SDR_EVT_STOPPED, nullptr, cb, ctx);
        }
    }
    return cleanup_error;
}

/**
 * Initialize and start the current attachment, keeping it alive through cleanup.
 * A disconnect cancels startup; the client closes the old device after this returns.
 */
esp_err_t esp_rtl_sdr_start(esp_rtl_sdr_handle_t handle,
                               const esp_rtl_sdr_stream_config_t *stream)
{
    if (stream == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }

    /* Fill zeros from preferred LO/rate (Phase 1 desktop-shaped set_* APIs). */
    esp_rtl_sdr_stream_config_t local = *stream;
    {
        HandleLock lk(handle, kQueryLockTicks);
        if (lk.ok()) {
            if (local.sample_rate_sps == 0) {
                local.sample_rate_sps = handle->preferred_sample_rate_sps;
            }
            if (local.preset == ESP_RTL_SDR_PRESET_CUSTOM_HZ && local.frequency_hz == 0) {
                local.frequency_hz = handle->preferred_frequency_hz;
            }
        }
    }

    esp_err_t verr = esp_rtl_sdr_stream_config_validate(&local);
    if (verr != ESP_OK) {
        HandleLock lk(handle, kQueryLockTicks);
        if (lk.ok()) {
            set_error_unlocked(handle, verr);
        }
        return verr;
    }
    const uint32_t requested_sps = stream->sample_rate_sps ? stream->sample_rate_sps : handle->requested_sample_rate_sps.load();
    uint32_t exact_sps = 0;
    if (!esp_rtl_sdr_quantize_sample_rate(local.sample_rate_sps, &exact_sps)) {
        HandleLock lk(handle, kQueryLockTicks);
        if (lk.ok()) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BAD_RATE);
        }
        return ESP_RTL_SDR_ERR_BAD_RATE;
    }
    local.sample_rate_sps = exact_sps;

    uint32_t freq = 0;
    verr = resolve_stream_frequency(&local, &freq);
    if (verr != ESP_OK) {
        return verr;
    }

    HandleLock lk(handle);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    esp_err_t re = check_not_reentrant(handle);
    if (re != ESP_OK) {
        set_error_unlocked(handle, re);
        return re;
    }
    if (handle->state == ESP_RTL_SDR_STATE_FAULT) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_FAULT);
        return ESP_RTL_SDR_ERR_FAULT;
    }
    if (handle->destroying || handle->start_inflight || handle->stop_inflight || handle->state != ESP_RTL_SDR_STATE_IDLE) {
        /* STREAMING / STOPPING / STARTING — no concurrent start. */
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
        return ESP_RTL_SDR_ERR_BUSY;
    }
    if (handle->dev == nullptr || handle->device_gone || !handle->info.present) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_NO_DEVICE);
        return ESP_RTL_SDR_ERR_NO_DEVICE;
    }
    if (handle->profile == RtlProfileId::Unknown) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_UNSUPPORTED_DEVICE);
        return ESP_RTL_SDR_ERR_UNSUPPORTED_DEVICE;
    }
    if (!rtl_profile_supports_stream(handle->profile)) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_UNSUPPORTED);
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    if (!rtl_profile_supports_rf_hz(handle->profile, freq)) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_BAD_FREQ);
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }
    handle->state = ESP_RTL_SDR_STATE_STARTING;
    handle->hf_direct_min_hz = handle->hf_direct_requested_min_hz.load();
    handle->rate_configuration_certain = false;
    StartInFlight start_operation(handle);

    /* USB work without holding API mutex across long EP0 sequences */
    lk.release();

    esp_err_t ret = ESP_OK;
    do {
        ret = usb_host_interface_claim(handle->client, handle->dev, 0, 0);
        if (ret != ESP_OK) {
            ret = ESP_RTL_SDR_ERR_USB;
            break;
        }
        handle->iface_claimed = true;

        if (rtl_profile_uses_r820t2_i2c_remap(handle->profile)) {
            /* Shared R820-family addressing, independently captured board
             * differences. Nooelec's 2026-09-30 PC captures cover Q mode,
             * gain and bandwidth. The implemented Nooelec profile also passed
             * standalone Tab5 streaming/control checks; RF calibration is separate.
             *
             * Blog V3 is soak-verified as of 2026-09-21: 1.62 GB at
             * 1.024 MS/s over 787 s, concurrently with a Blog V4 at
             * 2.4 MS/s behind an external USB hub, with usb_transfer_errors
             * = 0 and IQ age never above 5 ms. Measured rate 2.06 MB/s
             * against 2.048 nominal. Zero init records were rejected.
             *
             * This older V3 soak is not Nooelec ESP32-P4 validation. */
            if (handle->profile == RtlProfileId::BlogV3) {
                ESP_LOGI(TAG,
                         "%s: R820T2 stream (I2C 0x34 remap); soak-verified "
                         "2026-09-21 (1.62 GB, 787 s, 0 usb errors)",
                         rtl_profile_name(handle->profile));
            } else if (handle->profile == RtlProfileId::BlogV4L) {
                /* Separate captured V4L upconverter route, not V3 direct Q. */
                ESP_LOGI(TAG,
                         "%s: R828S on the shared R820T2 stream path "
                         "(I2C 0x34 remap); measured HF upconverter route",
                         rtl_profile_name(handle->profile));
            } else {
                ESP_LOGI(TAG,
                         "%s: implemented profile (first-party capture 2026-09-30, I2C 0x34, direct Q); "
                         "RF calibration is a separate acceptance gate",
                         rtl_profile_name(handle->profile));
            }
        }
        trace_e4000_start_state(handle,"before_init");
        ret = run_init_table(handle);
        if (ret != ESP_OK) {
            break;
        }
        /* A new attachment starts with bias OFF. The one exception is a stop()/start() pair on the same device where
         * the owner had bias ON: stop() recorded that, and it is restored here (and only if the dongle has bias). */
        if ((handle->device_caps & ESP_RTL_SDR_CAP_BIAS_TEE) != 0) {
            const bool restore = handle->bias_kept_across_stop && handle->bias_tee_want;
            if (!restore) rtl_profile_clear_bias_request(handle->bias_tee_want);
            ret = run_bias_gpio_records(handle, restore);
            handle->bias_kept_across_stop = ret != ESP_OK;
            if (ret != ESP_OK) { rtl_profile_clear_bias_request(handle->bias_tee_want); break; }
        } else {
            handle->bias_kept_across_stop = false;
        }
        ret = run_sample_rate(handle, local.sample_rate_sps);
        if (ret != ESP_OK) {
            break;
        }
        trace_e4000_start_state(handle,"after_sample_rate");
        // A start configuration can override the preferred rate. Use the rate
        // just programmed, not the previous stream's rate, for E4000 IF.
        if (handle->profile == RtlProfileId::E4000) {
            handle->e4000_rate_sps = local.sample_rate_sps;
        }
        const bool cold_tuner_reinit =
            rtl_profile_needs_cold_tuner_reinit(handle->profile, freq);
        if (cold_tuner_reinit) {
            ret = run_records(handle, kBlogV3TunerRepeaterOn,
                              std::size(kBlogV3TunerRepeaterOn));
            if (ret == ESP_OK) {
                ret = run_v3_tuner_reinit(handle);
            }
            if (ret != ESP_OK) {
                break;
            }
        }
        if (!rtl_profile_uses_v3_direct_sampling(handle->profile, freq)) {
            ret = run_profile_demod_if_restore(handle);
            if (ret != ESP_OK) {
                break;
            }
        }
        if (cold_tuner_reinit) {
            ret = run_records(handle, kBlogV3TunerRepeaterOn,
                              std::size(kBlogV3TunerRepeaterOn));
            if (ret != ESP_OK) {
                break;
            }
            ret = run_nooelec_gain_restore(handle);
            if (ret != ESP_OK) {
                break;
            }
        }
        /* V3c and Nooelec cold captures use 3.57 MHz. Only an explicit
         * bandwidth request switches Nooelec to its captured variable IF;
         * AUTO is 1.815 MHz there, unlike the older V3c AUTO policy. */
        if (rtl_profile_demod_if_restore_hz(handle->profile) == 0 &&
            rate_uses_measured_bandwidth(local.sample_rate_sps) &&
            measured_tuner_bandwidth_count(handle->profile, freq, hf_direct_route(handle, freq)) != 0) {
            ret = apply_bandwidth_transaction(handle, freq, 0);
        } else {
            ret = run_profile_tune(handle, freq, 0);
            if (ret == ESP_OK) ret = run_band_frontend(handle, freq);
        }
        if (ret != ESP_OK) {
            break;
        }

        trace_e4000_start_state(handle,"after_tune");
        // Initialization disables RTL digital AGC. Restore the retained request
        // after rate/tuner setup, before any IQ transfer can be submitted.
        if (handle->rtl_agc_want &&
            (handle->device_caps & ESP_RTL_SDR_CAP_RTL_AGC) != 0) {
            ret = apply_rtl_agc_records(handle, true);
            if (ret != ESP_OK) {
                break;
            }
        }
        ret = alloc_bulk_pool(handle, static_cast<uint32_t>(handle->cfg.transfer_count),
                              static_cast<uint32_t>(handle->cfg.transfer_bytes));
        if (ret != ESP_OK) {
            break;
        }

        ret = ensure_acquisition(handle);
        if (ret != ESP_OK) { RTL_LOGE(handle, "acquisition metadata alloc failed"); break; }
        // READ copies URBs directly into the pull ring; CPU callback slots are unused.
        if (esp_rtl_sdr_delivery_mode_uses_callback_iq(handle->cfg.delivery_mode)) {
            ret = ensure_ring(handle, handle->cfg.transfer_bytes);
            if (ret != ESP_OK) break;
        }
        /* Allocate the pull ring before the first URB is submitted.
         *
         * It used to be lazy - created on the first IQ push or the first
         * read() - which left a window at stream start where blocks arrived
         * with nowhere to go. Every stream start therefore shed a burst of
         * buffers before settling: measured at 999,424 bytes (61 x 16 KiB)
         * on one receiver at boot, with zero drops afterwards. It looked
         * like an ongoing fault because the counter is cumulative.
         *
         * bulk_cb's read-only fast path also needs pull_buf to exist, or it
         * falls back to the slow queue path for exactly those first blocks -
         * the ones least able to afford it.
         *
         * CALLBACK-only still never allocates the large buffer. */
        if (esp_rtl_sdr_delivery_mode_uses_read(handle->cfg.delivery_mode)) {
            const esp_err_t pr = ensure_pull_ring(handle);
            if (pr != ESP_OK) {
                RTL_LOGE(handle, "pull ring alloc failed: %s",
                         esp_err_to_name(pr));
                ret = pr;
                break;
            }
            pull_ring_reset(handle);
        }


        if (handle->delivery_task == nullptr) {
            handle->tasks_run = true;
            char del_name[12];
            std::snprintf(del_name, sizeof(del_name), "rtl_iq%u",
                          static_cast<unsigned>(handle->logical_index));
            if (xTaskCreatePinnedToCore(delivery_task_fn, del_name, 6144, handle,
                                        kDeliveryPrio, &handle->delivery_task,
                                        kDeliveryCore) != pdPASS) {
                ret = ESP_ERR_NO_MEM;
                break;
            }
            handle->worker_task_count++;
        }

        handle->frequency_hz = freq;
        handle->sample_rate_sps = local.sample_rate_sps;
        handle->preferred_frequency_hz = freq;
        handle->preferred_sample_rate_sps = local.sample_rate_sps;
        handle->requested_sample_rate_sps = requested_sps;
        const uint32_t started_ms = now_ms();
        {
            RtlMetricsGuard guard(handle->metrics_mux);
            handle->metrics.frequency_hz = freq;
            handle->metrics.sample_rate_sps = local.sample_rate_sps;
            handle->metrics.bytes_total = 0;
            handle->metrics.bytes_consumed = 0;
            handle->metrics.slot_starve_blocks = 0;
            handle->metrics.ring_overrun_blocks = 0;
            handle->metrics.ring_overrun_bytes = 0;
            handle->metrics.pull_lock_miss_blocks = 0;
            handle->metrics.pull_lock_miss_bytes = 0;
            handle->metrics.ring_high_water = 0;
            handle->metrics.blocks_total = 0;
            handle->metrics.overruns = 0;
            handle->metrics.consumer_drops = 0;
            handle->metrics.short_transfers = 0;
            handle->usb_xfer_count = 0;
            handle->usb_xfer_errors = 0;
            handle->usb_timeouts = 0;
            handle->queue_high_water = 0;
            handle->last_xfer_timestamp_us = 0;
            handle->iq_sequence = 0;
            handle->stream_start_ms = started_ms;
        }
        handle->progress.reset(started_ms);
        RTL_LOGI(handle, "stream start freq=%u sps=%u urbs=%ux%u",
                 static_cast<unsigned>(freq), static_cast<unsigned>(local.sample_rate_sps),
                 static_cast<unsigned>(handle->cfg.transfer_count),
                 static_cast<unsigned>(handle->cfg.transfer_bytes));
        handle->retune_busy = false;
        handle->pause_resubmit = false;
        handle->ep_stall_recover = false;
        handle->ep_recoveries = 0;
        handle->ep_recoveries_at_data = 0;
        handle->live_urbs = 0;
        handle->health_emit_blocks = 0;
        handle->last_emitted_health = ESP_RTL_SDR_HEALTH_UNKNOWN;
        ret = run_acquisition_fifo_reset(handle);
        if (ret != ESP_OK) break;
        handle->acquisition_configuration_locked = true;
        handle->rate_configuration_certain = true;
        if (!acquisition_epoch(handle, ESP_RTL_SDR_ACQ_START)) { ret = ESP_ERR_INVALID_STATE; break; }
        handle->progress.arm(now_ms());
        handle->streaming = true;

        for (uint32_t i = 0; i < handle->bulk_num; ++i) {
            if (handle->ep_stall_recover || handle->device_gone) { ret = ESP_RTL_SDR_ERR_USB; break; }
            handle->live_urbs.fetch_add(1, std::memory_order_acq_rel);
            ret = usb_host_transfer_submit(handle->bulk[i]);
            if (ret != ESP_OK) {
                ++handle->progress.failed_submit;
                handle->live_urbs.fetch_sub(1, std::memory_order_acq_rel);
                handle->streaming = false;
                handle->control_mailbox.close();
                ret = ESP_RTL_SDR_ERR_USB;
                break;
            }
            handle->progress.submit.mark(now_ms());
        }
        if (ret != ESP_OK) {
            break;
        }

        esp_rtl_sdr_event_cb_t cb = nullptr;
        void *ctx = nullptr;
        {
            HandleLock lk2(handle);
            if (!lk2.ok()) {
                ret = ESP_RTL_SDR_ERR_TIMEOUT;
                break;
            }
            if (handle->device_gone) {
                ret = ESP_RTL_SDR_ERR_NO_DEVICE;
                break;
            }
            if (!handle->streaming || handle->ep_stall_recover) {
                RTL_LOGE(handle, "bulk startup completion failed");
                ret = ESP_RTL_SDR_ERR_USB;
                break;
            }
            /* Invalidate the tuner cache before opening live admission. A
             * concurrent observed detach/fault closes the same mailbox and
             * changes the atomic lifecycle predicate before any later open. */
            handle->tuner_reg_known = 0;
            esp_rtl_sdr_state_t expected = ESP_RTL_SDR_STATE_STARTING;
            if (!handle->state.compare_exchange_strong(expected, ESP_RTL_SDR_STATE_STREAMING) ||
                !handle->control_mailbox.open_if([&] {
                    return handle->streaming && !handle->device_gone &&
                        handle->state == ESP_RTL_SDR_STATE_STREAMING;
                })) {
                ret = handle->device_gone ? ESP_RTL_SDR_ERR_NO_DEVICE : ESP_RTL_SDR_ERR_FAULT;
                break;
            }
            set_error_unlocked(handle, ESP_OK);
            cb = handle->cfg.event_cb;
            ctx = handle->cfg.event_ctx;
        }
        if (cb) {
            emit_after_unlock(handle, ESP_RTL_SDR_EVT_STREAM_STARTED, nullptr, cb, ctx);
        }
        ESP_LOGI(TAG, "stream start freq=%u exact_rate=%u urbs=%ux%u",
                 static_cast<unsigned>(freq), static_cast<unsigned>(exact_sps),
                 static_cast<unsigned>(handle->bulk_num),
                 static_cast<unsigned>(handle->bulk_len));
        return ESP_OK;
    } while (0);

    const esp_err_t cleanup_result = stop_stream_internal(handle, 1000);
    HandleLock lk3(handle);
    if (lk3.ok()) {
        if (handle->device_gone) ret = ESP_RTL_SDR_ERR_NO_DEVICE;
        if (cleanup_result != ESP_OK) {
            RTL_LOGE(handle, "start cleanup incomplete: %s (original error=%d)",
                     esp_err_to_name(cleanup_result), (int)ret);
            if (!handle->device_gone) ret = cleanup_result;
            handle->state = ESP_RTL_SDR_STATE_FAULT;
        } else if (ret == ESP_RTL_SDR_ERR_USB) {
            handle->state = ESP_RTL_SDR_STATE_FAULT;
        } else {
            handle->state = ESP_RTL_SDR_STATE_IDLE;
        }
        set_error_unlocked(handle, ret);
    }
    return ret;
}

esp_err_t esp_rtl_sdr_retune_hz(esp_rtl_sdr_handle_t handle, uint32_t frequency_hz)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    uint32_t q = 0;
    if (!esp_rtl_sdr_normalize_frequency(frequency_hz, &q)) {
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }

    /*
     * Always queue the LO. If called from the event callback, apply is deferred to
     * the delivery task (true async). From an app task, apply immediately.
     */
    bool from_callback = false;
    uint64_t request_epoch = 0;
    {
        HandleLock lk(handle, kQueryLockTicks);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (handle->state != ESP_RTL_SDR_STATE_STREAMING || !handle->streaming ||
            handle->device_gone || handle->destroying || handle->stop_inflight ||
            handle->uninstall_active) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        request_epoch = handle->control_mailbox.epoch();
        if (!rtl_profile_supports_rf_hz(handle->profile, q)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BAD_FREQ);
            return ESP_RTL_SDR_ERR_BAD_FREQ;
        }
        if (!handle->control_mailbox.publish(request_epoch, rtl_control::Kind::Frequency, q)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        from_callback = check_not_reentrant(handle) == ESP_RTL_SDR_ERR_REENTRANT;
        set_error_unlocked(handle, ESP_OK);
    }

    if (from_callback) {
        /* Delivery task will drain bulks + EP0 + EVT_RETUNED. */
        return ESP_OK;
    }

    return apply_pending_retune(handle, request_epoch);
}

#if CONFIG_ESP_RTL_SDR_P1
#include "rtl_ep0_benchmark.inc"
#endif

esp_err_t esp_rtl_sdr_stop(esp_rtl_sdr_handle_t handle, uint32_t timeout_ms)
{
    if (handle == nullptr) return ESP_OK;
    if (!handle_live(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    if (handle->destroying || handle->uninstall_active ||
        handle->start_inflight || handle->stop_inflight)
        return ESP_RTL_SDR_ERR_BUSY;
    esp_err_t re = check_not_reentrant(handle);
    if (re != ESP_OK) {
        set_error_unlocked(handle, re);
        return re;
    }
    if (handle->state == ESP_RTL_SDR_STATE_IDLE ||
        handle->state == ESP_RTL_SDR_STATE_UNINSTALLED) return ESP_OK;
    if (handle->state == ESP_RTL_SDR_STATE_STARTING) return ESP_RTL_SDR_ERR_BUSY;
    StartInFlight stop_operation(handle->stop_inflight);
    lk.release();
    return stop_stream_internal(handle, timeout_ms, /*keep_bias=*/true);
}

esp_err_t esp_rtl_sdr_reset(esp_rtl_sdr_handle_t handle)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    if (handle->destroying || handle->uninstall_active) return ESP_RTL_SDR_ERR_BUSY;
    if (handle->state == ESP_RTL_SDR_STATE_STREAMING ||
        handle->state == ESP_RTL_SDR_STATE_STOPPING ||
        handle->state == ESP_RTL_SDR_STATE_STARTING) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
        return ESP_RTL_SDR_ERR_BUSY;
    }
    /* After timed-out stop (FAULT, live_urbs>0, pool kept): refuse reset so
     * start cannot alloc_bulk_pool -> free_bulk_pool orphan the old array
     * while callbacks may still fire. Caller should retry stop until drain. */
    if (handle->live_urbs > 0 || handle->iface_claimed ||
        handle->ctrl_inflight.load(std::memory_order_acquire) ||
        handle->ep0_sideband_busy.load(std::memory_order_acquire) || handle->retune_busy ||
        handle->start_inflight.load(std::memory_order_acquire) || handle->stop_inflight || handle->device_gone) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
        return ESP_RTL_SDR_ERR_BUSY;
    }
    const esp_err_t reentrant = check_not_reentrant(handle);
    if (reentrant != ESP_OK) {
        set_error_unlocked(handle, reentrant);
        return reentrant;
    }
    const esp_err_t bias_off = clear_retained_bias(handle);
    if (bias_off != ESP_OK) {
        set_error_unlocked(handle, bias_off);
        return bias_off;
    }
    /* live_urbs==0 but pool still allocated (e.g. odd FAULT path): free it. */
    if (handle->bulk != nullptr) {
        free_bulk_pool(handle);
    }
    handle->control_mailbox.close();
    handle->state = ESP_RTL_SDR_STATE_IDLE;
    { RtlMetricsGuard guard(handle->metrics_mux); handle->metrics = {}; }
    set_error_unlocked(handle, ESP_OK);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_release_iq_block(esp_rtl_sdr_handle_t handle,
                                          const esp_rtl_sdr_iq_block_t *block)
{
    if (block == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)handle;
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Phase 1 — desktop-shaped ergonomics                                        */
/* -------------------------------------------------------------------------- */

esp_err_t esp_rtl_sdr_set_center_freq(esp_rtl_sdr_handle_t handle, uint32_t frequency_hz)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    uint32_t q = 0;
    if (frequency_hz == 0 || !esp_rtl_sdr_normalize_frequency(frequency_hz, &q)) {
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }

    uint64_t epoch = 0;
    bool from_callback = false;
    {
        HandleLock lk(handle, kQueryLockTicks);
        if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
        if (handle->destroying || (handle->start_inflight && handle->state != ESP_RTL_SDR_STATE_STREAMING) ||
            handle->stop_inflight || handle->uninstall_active || handle->device_gone) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
            return ESP_RTL_SDR_ERR_BUSY;
        }
        if (handle->state == ESP_RTL_SDR_STATE_IDLE) {
            const auto re = check_not_reentrant(handle);
            if (re != ESP_OK) { set_error_unlocked(handle, re); return re; }
            handle->preferred_frequency_hz = q;
            handle->frequency_hz = q;
            { RtlMetricsGuard guard(handle->metrics_mux); handle->metrics.frequency_hz = q; }
            set_error_unlocked(handle, ESP_OK);
            return ESP_OK;
        }
        if (handle->state != ESP_RTL_SDR_STATE_STREAMING || !handle->streaming) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        if (!rtl_profile_supports_rf_hz(handle->profile, q)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BAD_FREQ);
            return ESP_RTL_SDR_ERR_BAD_FREQ;
        }
        epoch = handle->control_mailbox.epoch();
        if (!handle->control_mailbox.publish(epoch, rtl_control::Kind::Frequency, q)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        from_callback = check_not_reentrant(handle) == ESP_RTL_SDR_ERR_REENTRANT;
        set_error_unlocked(handle, ESP_OK);
    }
    // Publication and epoch capture happen under the same API admission.
    // Do not release and re-enter retune_hz against a replacement stream.
    return from_callback ? ESP_OK : apply_pending_retune(handle, epoch);
}

esp_err_t esp_rtl_sdr_get_center_freq(esp_rtl_sdr_handle_t handle, uint32_t *out_hz)
{
    if (out_hz == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    RtlMetricsGuard guard(handle->metrics_mux);
    *out_hz = handle->metrics.frequency_hz ? handle->metrics.frequency_hz : handle->preferred_frequency_hz.load();
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_set_sample_rate(esp_rtl_sdr_handle_t handle, uint32_t sample_rate_sps)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    uint32_t exact = 0;
    if (!esp_rtl_sdr_quantize_sample_rate(sample_rate_sps, &exact)) {
        return ESP_RTL_SDR_ERR_BAD_RATE;
    }
    HandleLock lk(handle);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    esp_err_t re = check_not_reentrant(handle);
    if (re != ESP_OK) {
        set_error_unlocked(handle, re);
        return re;
    }
    if (handle->state != ESP_RTL_SDR_STATE_IDLE || handle->start_inflight ||
        handle->stop_inflight || handle->destroying || handle->uninstall_active) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
        return ESP_RTL_SDR_ERR_BUSY;
    }
    handle->preferred_sample_rate_sps = exact;
    handle->requested_sample_rate_sps = sample_rate_sps;
    handle->sample_rate_sps = exact;
    { RtlMetricsGuard guard(handle->metrics_mux); handle->metrics.sample_rate_sps = exact; }
    set_error_unlocked(handle, ESP_OK);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_set_sample_rate_live(esp_rtl_sdr_handle_t handle, uint32_t sample_rate_sps)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    uint32_t exact = 0;
    if (!esp_rtl_sdr_quantize_sample_rate(sample_rate_sps, &exact)) {
        return ESP_RTL_SDR_ERR_BAD_RATE;
    }
    bool from_callback = false;
    uint64_t request_epoch = 0;
    {
        HandleLock lk(handle, kQueryLockTicks);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (handle->state != ESP_RTL_SDR_STATE_STREAMING || !handle->streaming ||
            handle->device_gone || handle->destroying || handle->stop_inflight ||
            handle->uninstall_active) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        request_epoch = handle->control_mailbox.epoch();
        if (request_epoch && !handle->control_mailbox.peek(rtl_control::Kind::Rate).revision &&
            handle->control_configuration_certain && handle->sample_rate_sps == exact &&
            handle->requested_sample_rate_sps == sample_rate_sps) {
            set_error_unlocked(handle, ESP_OK);
            return ESP_OK;   /* already at this rate: nothing to do, no blanking */
        }
        if (!handle->control_mailbox.publish(request_epoch, rtl_control::Kind::Rate,
                                                control_rate_value(sample_rate_sps, exact))) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        from_callback = check_not_reentrant(handle) == ESP_RTL_SDR_ERR_REENTRANT;
        set_error_unlocked(handle, ESP_OK);
    }
    if (from_callback) {
        return ESP_OK;   /* the delivery task applies it */
    }
    return apply_pending_retune(handle, request_epoch);
}

esp_err_t esp_rtl_sdr_get_sample_rate(esp_rtl_sdr_handle_t handle, uint32_t *out_sps)
{
    if (out_sps == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    RtlMetricsGuard guard(handle->metrics_mux);
    *out_sps = handle->metrics.sample_rate_sps ? handle->metrics.sample_rate_sps : handle->preferred_sample_rate_sps.load();
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_configure_acquisition(esp_rtl_sdr_handle_t handle,
                                         const esp_rtl_sdr_acquisition_config_t *config)
{
    if (!config || config->struct_size != sizeof(*config) || config->quality_stride_pairs > 256 ||
        config->sample_clock_error_ppb < -1000000 || config->sample_clock_error_ppb > 1000000 ||
        config->settling_guard_us > 1000000)
        return ESP_ERR_INVALID_ARG;
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    const esp_err_t reentrant = check_not_reentrant(handle);
    if (reentrant != ESP_OK) return reentrant;
    if (handle->state != ESP_RTL_SDR_STATE_IDLE || handle->acquisition_configuration_locked || handle->acquisition) return ESP_ERR_INVALID_STATE;
    handle->acquisition_config = *config;
    return ESP_OK;
}

static esp_err_t acquisition_read(esp_rtl_sdr_handle *h, uint8_t *out, size_t capacity,
                                  uint32_t timeout_ms, size_t *out_bytes,
                                  esp_rtl_sdr_sample_meta_t *metadata)
{
    if (!h->acquisition || !h->pull_buf || !h->pull_mux ||
        !esp_rtl_sdr_delivery_mode_uses_read(h->cfg.delivery_mode)) return ESP_RTL_SDR_ERR_UNSUPPORTED;
    if (timeout_ms > ESP_RTL_SDR_MAX_TIMEOUT_MS) return ESP_ERR_INVALID_ARG;
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(h->pull_mux, budget) != pdTRUE) return ESP_RTL_SDR_ERR_TIMEOUT;
    struct Unlock { SemaphoreHandle_t lock; ~Unlock() { xSemaphoreGive(lock); } } unlock{h->pull_mux};
    for (;;) {
        const size_t r = h->pull_r.load(std::memory_order_relaxed);
        const size_t w = h->pull_w.load(std::memory_order_acquire);
        const size_t used = w >= r ? w-r : h->pull_cap-r+w;
        esp_rtl_sdr_sample_meta_t span{};
        size_t bytes = 0;
        if (used && h->acquisition->sidecar.peek(capacity < used ? capacity : used, span, bytes)) {
            const size_t first = bytes < h->pull_cap-r ? bytes : h->pull_cap-r;
            std::memcpy(out, h->pull_buf+r, first);
            if (bytes > first) std::memcpy(out+first, h->pull_buf, bytes-first);
            const auto delivered = h->acquisition->read_cursor.deliver(span, static_cast<uint32_t>(bytes/2));
            h->acquisition->sidecar.consume(bytes);
            h->pull_r.store((r+bytes)%h->pull_cap, std::memory_order_release);
            { RtlMetricsGuard guard(h->metrics_mux); h->metrics.bytes_consumed += bytes; }
            if (metadata) *metadata = delivered;
            *out_bytes = bytes;
            return ESP_OK;
        }
        if (!h->streaming) return ESP_RTL_SDR_ERR_NOT_STREAMING;
        const TickType_t elapsed = xTaskGetTickCount()-started;
        if (elapsed >= budget) return ESP_RTL_SDR_ERR_TIMEOUT;
        const TickType_t wait = budget-elapsed < pdMS_TO_TICKS(20) ? budget-elapsed : pdMS_TO_TICKS(20);
        if (h->pull_sem) (void)xSemaphoreTake(h->pull_sem, wait);
        else vTaskDelay(wait);
    }
}

esp_err_t esp_rtl_sdr_read_ex(esp_rtl_sdr_handle_t handle, uint8_t *out_buf, size_t max_bytes,
                            uint32_t timeout_ms, size_t *out_bytes, esp_rtl_sdr_sample_meta_t *metadata)
{
    if (out_bytes) *out_bytes = 0;
    if (!out_buf || !out_bytes || !metadata || metadata->struct_size != sizeof(*metadata) || max_bytes < 2)
        return ESP_ERR_INVALID_ARG;
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    return acquisition_read(handle, out_buf, max_bytes & ~size_t{1}, timeout_ms, out_bytes, metadata);
}

esp_err_t esp_rtl_sdr_read(esp_rtl_sdr_handle_t handle, uint8_t *out_buf, size_t max_bytes,
                           uint32_t timeout_ms, size_t *out_bytes)
{
    if (out_buf == nullptr || out_bytes == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_bytes = 0;
    max_bytes &= ~size_t{1}; /* even only */
    if (max_bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }

    /* One deadline covers every wait below, so timeout_ms is the longest this call blocks. */
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    const auto remaining = [&]() -> TickType_t {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        return elapsed < budget ? budget - elapsed : 0;
    };

    {
        HandleLock lk(handle, remaining());
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (handle->state != ESP_RTL_SDR_STATE_STREAMING || !handle->streaming) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        if (!esp_rtl_sdr_delivery_mode_uses_read(handle->cfg.delivery_mode)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_UNSUPPORTED);
            return ESP_RTL_SDR_ERR_UNSUPPORTED;
        }
    }

    if (handle->acquisition) {
        const uint32_t left_ms = static_cast<uint32_t>(remaining()) * portTICK_PERIOD_MS;
        return acquisition_read(handle, out_buf, max_bytes, std::min(left_ms, timeout_ms), out_bytes, nullptr);
    }

    /* Lazy allocate pull ring on first read if IQ has not filled it yet. */
    {
        esp_err_t pr = ensure_pull_ring(handle, remaining());
        if (pr != ESP_OK) {
            HandleLock lk(handle, remaining());
            if (lk.ok()) {
                set_error_unlocked(handle, pr);
            }
            return pr;
        }
    }

    {
        HandleLock lk(handle, remaining());
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (handle->pull_buf == nullptr || handle->pull_mux == nullptr) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_READY);
            return ESP_RTL_SDR_ERR_NOT_READY;
        }
    }

    for (;;) {
        if (xSemaphoreTake(handle->pull_mux, remaining()) != pdTRUE) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        /* The direct USB producer is lock-free; the mutex protects this
         * copy and read index from a concurrent legacy ring reset. */
        const size_t r = handle->pull_r.load(std::memory_order_relaxed);
        const size_t w = handle->pull_w.load(std::memory_order_acquire);
        const size_t used = (w >= r) ? (w - r) : (handle->pull_cap - r + w);
        const size_t n = (max_bytes < used ? max_bytes : used) & ~size_t{1};
        if (n > 0) {
            const size_t first = handle->pull_cap - r;
            const size_t c1 = (n < first) ? n : first;
            std::memcpy(out_buf, handle->pull_buf + r, c1);
            if (n > c1) {
                std::memcpy(out_buf + c1, handle->pull_buf, n - c1);
            }
            handle->pull_r.store((r + n) % handle->pull_cap, std::memory_order_release);
            { RtlMetricsGuard guard(handle->metrics_mux); handle->metrics.bytes_consumed += n; }
        }
        xSemaphoreGive(handle->pull_mux);
        if (n > 0) {
            *out_bytes = n;
            return ESP_OK;
        }
        if (!handle->streaming) return ESP_RTL_SDR_ERR_NOT_STREAMING;
        const TickType_t spent = xTaskGetTickCount() - started;
        if (spent >= budget) return ESP_RTL_SDR_ERR_TIMEOUT;
        const TickType_t wait = std::min<TickType_t>(budget - spent, pdMS_TO_TICKS(20));
        if (handle->pull_sem != nullptr) {
            (void)xSemaphoreTake(handle->pull_sem, wait);
        } else {
            vTaskDelay(wait);
        }
    }
}

esp_err_t esp_rtl_sdr_start_hz(esp_rtl_sdr_handle_t handle, uint32_t frequency_hz,
                               uint32_t sample_rate_sps)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    esp_rtl_sdr_stream_config_t st;
    esp_rtl_sdr_stream_config_default(&st);
    st.preset = ESP_RTL_SDR_PRESET_CUSTOM_HZ;
    st.frequency_hz = frequency_hz;
    st.sample_rate_sps = sample_rate_sps;
    /* Zeros filled from preferred inside start(). */
    return esp_rtl_sdr_start(handle, &st);
}

/* -------------------------------------------------------------------------- */
/* Phase 2 — ppm + multi-device                                               */
/* -------------------------------------------------------------------------- */

esp_err_t esp_rtl_sdr_set_freq_correction(esp_rtl_sdr_handle_t handle, int ppm)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    if (ppm < ESP_RTL_SDR_PPM_MIN || ppm > ESP_RTL_SDR_PPM_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t epoch = 0;
    {
        HandleLock lk(handle);
        if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
        const auto re = check_not_reentrant(handle);
        if (re != ESP_OK) { set_error_unlocked(handle, re); return re; }
        if (handle->destroying || handle->start_inflight || handle->stop_inflight ||
            handle->uninstall_active || handle->device_gone) return ESP_RTL_SDR_ERR_BUSY;
        if (handle->state == ESP_RTL_SDR_STATE_IDLE) {
            handle->freq_correction_ppm = ppm;
            set_error_unlocked(handle, ESP_OK);
            return ESP_OK;
        }
        if (handle->state != ESP_RTL_SDR_STATE_STREAMING || !handle->streaming)
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        epoch = handle->control_mailbox.epoch();
        // PPM is independent of the pending RF; never replace a newer LO.
        if (!handle->control_mailbox.publish(epoch, rtl_control::Kind::Ppm, ppm))
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        set_error_unlocked(handle, ESP_OK);
    }
    return apply_pending_retune(handle, epoch);
}

esp_err_t esp_rtl_sdr_get_freq_correction(esp_rtl_sdr_handle_t handle, int *out_ppm)
{
    if (out_ppm == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    const auto ppm = handle->control_mailbox.latest(rtl_control::Kind::Ppm);
    *out_ppm = ppm.revision ? static_cast<int>(ppm.value) : handle->freq_correction_ppm.load();
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_usb_device_count(size_t *out_count)
{
    if (out_count == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;
    uint8_t addrs[ESP_RTL_SDR_MAX_DEVICES * 4];
    int n = 0;
    const esp_err_t ret = usb_host_device_addr_list_fill(sizeof(addrs), addrs, &n);
    if (ret != ESP_OK) {
        return ret;
    }
    if (n > 0) {
        *out_count = static_cast<size_t>(n);
    }
    return ESP_OK;
}

/* USB 2.0 ch11 hub class. Not pulled from usb_types_ch11.h so this builds
 * against IDF versions that keep those headers private. */
static constexpr uint8_t kHubClass           = 0x09;
static constexpr uint8_t kReqTypeSetPortFeat = 0x23; /* host->dev, class, other */
static constexpr uint8_t kReqClearFeature    = 0x01;
static constexpr uint8_t kReqSetFeature      = 0x03;
static constexpr uint16_t kFeatPortPower     = 8;

esp_err_t esp_rtl_sdr_hub_port_power_cycle(esp_rtl_sdr_handle_t handle, uint32_t off_ms)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    esp_rtl_sdr_handle *h = handle;
    HandleLock lk(h);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    if (has_deferred_close(h)) return ESP_RTL_SDR_ERR_BUSY;
    if (h->client == nullptr) {
        return ESP_RTL_SDR_ERR_NOT_READY;
    }
    if (off_ms == 0) {
        off_ms = 300;
    }

    uint8_t addrs[ESP_RTL_SDR_MAX_DEVICES * 4];
    int n = 0;
    if (usb_host_device_addr_list_fill(sizeof(addrs), addrs, &n) != ESP_OK || n <= 0) {
        return ESP_ERR_NOT_FOUND;
    }

    int hubs = 0;
    for (int i = 0; i < n; ++i) {
        if (has_deferred_close(h)) break;
        usb_device_handle_t dev = nullptr;
        if (usb_host_device_open(h->client, addrs[i], &dev) != ESP_OK) {
            continue;
        }
        const usb_device_desc_t *dd = nullptr;
        if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK || dd == nullptr ||
            dd->bDeviceClass != kHubClass) {
            close_device_safely(h, dev);
            continue;
        }

        /* bNbrPorts lives in the hub descriptor. Reading it needs another
         * class request, and a wrong port number is harmless (the hub
         * stalls it), so probe a fixed small range instead of adding a
         * descriptor round trip to a recovery path. */
        const uint8_t kMaxPorts = 8;
        /* Report which ports actually accept the request.
         *
         * These results used to be discarded, which made it impossible to
         * tell a hub that implements per-port power switching from one that
         * merely advertises it. That matters: when the cycle ran, only ONE
         * downstream device disappeared, and on a hub reporting "all ports
         * power at once" a real power drop should take every one of them.
         * So either the hub ignores PORT_POWER or most of these requests
         * fail - and until they are logged, nobody knows which. */
        uint8_t off_ok = 0, on_ok = 0;
        ESP_LOGW(TAG, "hub at addr %u: dropping downstream port power for %u ms",
                 static_cast<unsigned>(addrs[i]), static_cast<unsigned>(off_ms));
        for (uint8_t port = 1; port <= kMaxPorts; ++port) {
            if (ctrl_submit_device(h, dev, kReqTypeSetPortFeat, kReqClearFeature,
                                   kFeatPortPower, port, nullptr, 0, true) == ESP_OK) {
                off_ok++;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(off_ms));
        for (uint8_t port = 1; port <= kMaxPorts; ++port) {
            if (ctrl_submit_device(h, dev, kReqTypeSetPortFeat, kReqSetFeature,
                                   kFeatPortPower, port, nullptr, 0, true) == ESP_OK) {
                on_ok++;
            }
        }
        ESP_LOGW(TAG, "hub at addr %u: PORT_POWER accepted off=%u/%u on=%u/%u",
                 static_cast<unsigned>(addrs[i]), off_ok, kMaxPorts, on_ok, kMaxPorts);
        ESP_LOGW(TAG, "hub at addr %u: downstream port power restored",
                 static_cast<unsigned>(addrs[i]));
        close_device_safely(h, dev);
        hubs++;
    }
    return (hubs > 0) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t esp_rtl_sdr_refresh_device_list(esp_rtl_sdr_handle_t handle)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    if (handle->client == nullptr) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_READY);
        return ESP_RTL_SDR_ERR_NOT_READY;
    }
    rebuild_candidate_list(handle);
    ESP_LOGI(TAG, "device list count=%u", static_cast<unsigned>(handle->candidate_count));
    set_error_unlocked(handle, ESP_OK);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_device_count(esp_rtl_sdr_handle_t handle, size_t *out_count)
{
    if (out_count == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    *out_count = handle->candidate_count;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_device_at(esp_rtl_sdr_handle_t handle, size_t index,
                                    esp_rtl_sdr_device_info_t *out_info)
{
    if (out_info == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    if (index >= handle->candidate_count || !handle->candidates[index].valid) {
        return ESP_RTL_SDR_ERR_BAD_DEVICE;
    }
    *out_info = handle->candidates[index].info;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_candidate_identity(esp_rtl_sdr_handle_t handle, size_t index,
                                             esp_rtl_sdr_identity_t *out)
{
    if (out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    if (index >= handle->candidate_count || !handle->candidates[index].valid) {
        return ESP_RTL_SDR_ERR_BAD_DEVICE;
    }
    const DeviceCandidate &c = handle->candidates[index];
    esp_rtl_sdr_identity_default(out);
    out->logical_index = handle->logical_index;
    out->usb_addr = c.addr;
    out->parent_addr = c.parent_addr;
    out->hub_port = c.hub_port;
    out->enum_index = static_cast<uint8_t>(index);
    out->vid = c.info.vid;
    out->pid = c.info.pid;
    std::snprintf(out->serial, sizeof(out->serial), "%s", c.info.serial);
    std::snprintf(out->manufacturer, sizeof(out->manufacturer), "%s", c.info.manufacturer);
    std::snprintf(out->product, sizeof(out->product), "%s", c.info.product);
    esp_rtl_sdr_format_usb_path(c.parent_addr, c.hub_port, out->usb_path, sizeof(out->usb_path));
    out->high_speed = c.info.high_speed;
    out->present = c.info.present;
    out->profile = rtl_profile_to_public(c.profile);
    return ESP_OK;
}

/* Caller holds the API lock and has ruled out streaming/start/stop. */
static esp_err_t close_for_device_replacement(esp_rtl_sdr_handle *h)
{
    if (h->device_gone || h->ep0_sideband_busy || h->retune_busy ||
        h->ctrl_inflight.load(std::memory_order_acquire) || h->live_urbs != 0)
        return ESP_RTL_SDR_ERR_BUSY;
    const esp_err_t bias_off = clear_retained_bias(h);
    if (bias_off != ESP_OK) return bias_off;
    if (!close_opened_device(h)) return ESP_RTL_SDR_ERR_BUSY;
    clear_profile_runtime_state(h);
    h->info = {};
    h->info.present = false;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_select_device(esp_rtl_sdr_handle_t handle, size_t index)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    esp_rtl_sdr_event_cb_t cb = nullptr;
    void *ctx = nullptr;
    bool fire = false;
    esp_rtl_sdr_device_info_t info_snap{};
    {
        HandleLock lk(handle);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        esp_err_t re = check_not_reentrant(handle);
        if (re != ESP_OK) {
            set_error_unlocked(handle, re);
            return re;
        }
        if (handle->device_gone || handle->destroying || handle->start_inflight || handle->stop_inflight ||
            handle->state == ESP_RTL_SDR_STATE_STREAMING ||
            handle->state == ESP_RTL_SDR_STATE_STOPPING ||
            handle->state == ESP_RTL_SDR_STATE_STARTING) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
            return ESP_RTL_SDR_ERR_BUSY;
        }
        rebuild_candidate_list(handle);
        if (index >= handle->candidate_count) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BAD_DEVICE);
            return ESP_RTL_SDR_ERR_BAD_DEVICE;
        }
        const bool already_open = handle->dev && handle->open_addr == handle->candidates[index].addr;
        if (handle->dev && !already_open) {
            const esp_err_t closed = close_for_device_replacement(handle);
            if (closed != ESP_OK) {
                set_error_unlocked(handle, closed);
                return closed;
            }
        }
        handle->preferred_device_index = index;
        handle->preferred_serial[0] = '\0';
        if (already_open) {
            set_error_unlocked(handle, ESP_OK);
            return ESP_OK;
        }
        open_selected_candidate(handle, false); /* no callback under lock */
        if (handle->dev == nullptr || handle->device_gone) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NO_DEVICE);
            return ESP_RTL_SDR_ERR_NO_DEVICE;
        }
        set_error_unlocked(handle, ESP_OK);
        cb = handle->cfg.event_cb;
        ctx = handle->cfg.event_ctx;
        info_snap = handle->info;
        fire = (cb != nullptr);
    }
    if (fire) {
        emit_after_unlock(handle, ESP_RTL_SDR_EVT_ENUMERATED, &info_snap, cb, ctx);
        emit_after_unlock(handle, ESP_RTL_SDR_EVT_READY, nullptr, cb, ctx);
    }
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_select_device_serial(esp_rtl_sdr_handle_t handle, const char *serial)
{
    if (serial == nullptr || serial[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    esp_rtl_sdr_event_cb_t cb = nullptr;
    void *ctx = nullptr;
    bool fire = false;
    esp_rtl_sdr_device_info_t info_snap{};
    {
        HandleLock lk(handle);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        esp_err_t re = check_not_reentrant(handle);
        if (re != ESP_OK) {
            set_error_unlocked(handle, re);
            return re;
        }
        if (handle->device_gone || handle->destroying || handle->start_inflight || handle->stop_inflight ||
            handle->state == ESP_RTL_SDR_STATE_STREAMING ||
            handle->state == ESP_RTL_SDR_STATE_STOPPING ||
            handle->state == ESP_RTL_SDR_STATE_STARTING) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
            return ESP_RTL_SDR_ERR_BUSY;
        }
        rebuild_candidate_list(handle);
        size_t idx = SIZE_MAX;
        for (size_t i = 0; i < handle->candidate_count; ++i) {
            if (std::strcmp(handle->candidates[i].info.serial, serial) == 0) {
                idx = i;
                break;
            }
        }
        if (idx == SIZE_MAX) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BAD_DEVICE);
            return ESP_RTL_SDR_ERR_BAD_DEVICE;
        }
        const bool already_open = handle->dev && std::strcmp(handle->info.serial, serial) == 0;
        if (handle->dev && !already_open) {
            const esp_err_t closed = close_for_device_replacement(handle);
            if (closed != ESP_OK) {
                set_error_unlocked(handle, closed);
                return closed;
            }
        }
        std::snprintf(handle->preferred_serial, sizeof(handle->preferred_serial), "%s", serial);
        handle->preferred_device_index = idx;
        if (already_open) {
            set_error_unlocked(handle, ESP_OK);
            return ESP_OK;
        }
        open_selected_candidate(handle, false);
        if (handle->dev == nullptr || handle->device_gone) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NO_DEVICE);
            return ESP_RTL_SDR_ERR_NO_DEVICE;
        }
        set_error_unlocked(handle, ESP_OK);
        cb = handle->cfg.event_cb;
        ctx = handle->cfg.event_ctx;
        info_snap = handle->info;
        fire = (cb != nullptr);
    }
    if (fire) {
        emit_after_unlock(handle, ESP_RTL_SDR_EVT_ENUMERATED, &info_snap, cb, ctx);
        emit_after_unlock(handle, ESP_RTL_SDR_EVT_READY, nullptr, cb, ctx);
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Beyond rates — need / health / passport (0.7)                              */
/* -------------------------------------------------------------------------- */

static constexpr uint32_t kAdsbHz = 1090000000u;
static constexpr uint32_t kHfDefaultHz = 10000000u; /* WWV 10 MHz — native HF via upconverter */

static void fill_health_info(const esp_rtl_sdr_handle *h, esp_rtl_sdr_health_info_t *out)
{
    std::memset(out, 0, sizeof(*out));
    out->struct_size = sizeof(*out);
    out->usb = ESP_RTL_SDR_HEALTH_UNKNOWN;
    out->rf = ESP_RTL_SDR_HEALTH_UNKNOWN;
    out->overall = ESP_RTL_SDR_HEALTH_UNKNOWN;
    out->programmed_sps = h->sample_rate_sps != 0 ? h->sample_rate_sps.load() : h->preferred_sample_rate_sps.load();
    esp_rtl_sdr_metrics_t metrics;
    uint32_t started_ms;
    {
        RtlMetricsGuard guard(h->metrics_mux);
        metrics = h->metrics;
        started_ms = h->stream_start_ms;
    }
    out->overruns = metrics.overruns;
    out->consumer_drops = metrics.consumer_drops;
    out->sample_min = metrics.sample_min;
    out->sample_max = metrics.sample_max;
    std::snprintf(out->advice, sizeof(out->advice), "ok");

    if (h->state != ESP_RTL_SDR_STATE_STREAMING || started_ms == 0) {
        std::snprintf(out->advice, sizeof(out->advice), "not streaming");
        return;
    }

    const uint32_t up = now_ms() - started_ms;
    if (up > 0) {
        out->effective_sps =
            static_cast<uint32_t>((metrics.bytes_total * 500ull) / up);
    }
    if (out->programmed_sps > 0 && out->effective_sps > 0) {
        out->efficiency =
            static_cast<float>(out->effective_sps) / static_cast<float>(out->programmed_sps);
    }

    out->usb = ESP_RTL_SDR_HEALTH_OK;
    out->rf = ESP_RTL_SDR_HEALTH_OK;
    out->overall = ESP_RTL_SDR_HEALTH_OK;

    if (out->efficiency > 0.f && out->efficiency < 0.90f) {
        out->usb = ESP_RTL_SDR_HEALTH_USB_STARVING;
        out->overall = ESP_RTL_SDR_HEALTH_USB_STARVING;
        std::snprintf(out->advice, sizeof(out->advice),
                      "USB starving (%.0f%% eff) - lower rate or grow URBs",
                      static_cast<double>(out->efficiency * 100.f));
    } else if (metrics.consumer_drops > 0 &&
               metrics.consumer_drops >= metrics.overruns) {
        out->usb = ESP_RTL_SDR_HEALTH_APP_TOO_SLOW;
        out->overall = ESP_RTL_SDR_HEALTH_APP_TOO_SLOW;
        std::snprintf(out->advice, sizeof(out->advice),
                      "app too slow (consumer_drops=%u)",
                      static_cast<unsigned>(metrics.consumer_drops));
    }

    const int swing =
        static_cast<int>(out->sample_max) - static_cast<int>(out->sample_min);
    if (out->sample_max >= 250 && out->sample_min <= 8) {
        out->rf = ESP_RTL_SDR_HEALTH_RF_CLIPPING;
        if (out->overall == ESP_RTL_SDR_HEALTH_OK) {
            out->overall = ESP_RTL_SDR_HEALTH_RF_CLIPPING;
            std::snprintf(out->advice, sizeof(out->advice),
                          "RF clipping - reduce gain when CAP_GAIN measured");
        }
    } else if (metrics.blocks_total > 4 && swing >= 0 && swing < 16) {
        out->rf = ESP_RTL_SDR_HEALTH_RF_WEAK;
        if (out->overall == ESP_RTL_SDR_HEALTH_OK) {
            out->overall = ESP_RTL_SDR_HEALTH_RF_WEAK;
            std::snprintf(out->advice, sizeof(out->advice),
                          "RF weak swing - antenna, LO, or raise gain (when CAP_GAIN)");
        }
    }
}

esp_err_t esp_rtl_sdr_apply_need(esp_rtl_sdr_handle_t handle, esp_rtl_sdr_need_t need)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }

    uint32_t freq = 0;
    uint32_t rate = ESP_RTL_SDR_RATE_960K;
    switch (need) {
    case ESP_RTL_SDR_NEED_FM:
        freq = 0;
        rate = ESP_RTL_SDR_RATE_960K;
        break;
    case ESP_RTL_SDR_NEED_ADSB:
        freq = kAdsbHz;
        rate = ESP_RTL_SDR_RATE_2048K;
        break;
    case ESP_RTL_SDR_NEED_WX:
        freq = ESP_RTL_SDR_PRESET_NOAA_HZ;
        rate = ESP_RTL_SDR_RATE_960K;
        break;
    case ESP_RTL_SDR_NEED_HF:
        freq = kHfDefaultHz;
        rate = ESP_RTL_SDR_RATE_960K;
        break;
    case ESP_RTL_SDR_NEED_MAX_STABLE:
        rate = ESP_RTL_SDR_RATE_2048K;
        freq = 0;
        break;
    case ESP_RTL_SDR_NEED_LISTEN:
        freq = 0;
        rate = ESP_RTL_SDR_RATE_960K;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t exact = 0;
    if (!esp_rtl_sdr_quantize_sample_rate(rate, &exact)) {
        return ESP_RTL_SDR_ERR_BAD_RATE;
    }

    HandleLock lk(handle);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    esp_err_t re = check_not_reentrant(handle);
    if (re != ESP_OK) {
        set_error_unlocked(handle, re);
        return re;
    }
    if (handle->state != ESP_RTL_SDR_STATE_IDLE || handle->start_inflight ||
        handle->stop_inflight || handle->destroying || handle->uninstall_active) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
        return ESP_RTL_SDR_ERR_BUSY;
    }

    if (need == ESP_RTL_SDR_NEED_MAX_STABLE && handle->passport_valid &&
        handle->passport.best_stable_sps != 0) {
        exact = handle->passport.best_stable_sps;
    }

    if (freq != 0) {
        uint32_t q = 0;
        if (!esp_rtl_sdr_normalize_frequency(freq, &q)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BAD_FREQ);
            return ESP_RTL_SDR_ERR_BAD_FREQ;
        }
        handle->preferred_frequency_hz = q;
    }
    handle->preferred_sample_rate_sps = exact;
    handle->requested_sample_rate_sps = exact;
    handle->sample_rate_sps = exact;
    {
        RtlMetricsGuard guard(handle->metrics_mux);
        handle->metrics.sample_rate_sps = exact;
        handle->metrics.frequency_hz = handle->preferred_frequency_hz;
    }

    ESP_LOGI(TAG, "apply_need=%d freq=%u rate=%u hf=%d", static_cast<int>(need),
             static_cast<unsigned>(handle->preferred_frequency_hz),
             static_cast<unsigned>(exact),
             esp_rtl_sdr_frequency_uses_hf_upconverter(handle->preferred_frequency_hz) ? 1 : 0);
    set_error_unlocked(handle, ESP_OK);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_health(esp_rtl_sdr_handle_t handle,
                                 esp_rtl_sdr_health_info_t *out_health)
{
    if (out_health == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    fill_health_info(handle, out_health);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_rate_passport(esp_rtl_sdr_handle_t handle,
                                        esp_rtl_sdr_rate_passport_t *out_passport)
{
    if (out_passport == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    *out_passport = handle->passport;
    out_passport->valid = handle->passport_valid;
    out_passport->struct_size = sizeof(*out_passport);
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_probe_rates(esp_rtl_sdr_handle_t handle,
                                  const esp_rtl_sdr_passport_opts_t *opts,
                                  esp_rtl_sdr_rate_passport_t *out_passport)
{
    if (out_passport == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }

    esp_rtl_sdr_passport_opts_t local_opts;
    if (opts == nullptr) {
        esp_rtl_sdr_passport_opts_default(&local_opts);
    } else {
        if (opts->struct_size != sizeof(esp_rtl_sdr_passport_opts_t)) {
            return ESP_ERR_INVALID_ARG;
        }
        local_opts = *opts;
    }
    if (local_opts.dwell_ms == 0) {
        local_opts.dwell_ms = ESP_RTL_SDR_PASSPORT_DEFAULT_DWELL_MS;
    }
    if (local_opts.dwell_ms > ESP_RTL_SDR_MAX_TIMEOUT_MS) {
        local_opts.dwell_ms = ESP_RTL_SDR_MAX_TIMEOUT_MS;
    }
    if (local_opts.min_efficiency_pct == 0) {
        local_opts.min_efficiency_pct = 95;
    }

    {
        HandleLock lk(handle);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        esp_err_t re = check_not_reentrant(handle);
        if (re != ESP_OK) {
            set_error_unlocked(handle, re);
            return re;
        }
        if (handle->state == ESP_RTL_SDR_STATE_STREAMING ||
            handle->state == ESP_RTL_SDR_STATE_STOPPING) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_BUSY);
            return ESP_RTL_SDR_ERR_BUSY;
        }
        if (handle->dev == nullptr || !handle->info.present) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NO_DEVICE);
            return ESP_RTL_SDR_ERR_NO_DEVICE;
        }
    }

    uint32_t freq = local_opts.frequency_hz;
    if (freq == 0) {
        HandleLock lk(handle, kQueryLockTicks);
        if (lk.ok()) {
            freq = handle->preferred_frequency_hz != 0 ? handle->preferred_frequency_hz.load()
                                                       : ESP_RTL_SDR_PRESET_KZEL_HZ;
        } else {
            freq = ESP_RTL_SDR_PRESET_KZEL_HZ;
        }
    }
    uint32_t qfreq = 0;
    if (!esp_rtl_sdr_normalize_frequency(freq, &qfreq)) {
        return ESP_RTL_SDR_ERR_BAD_FREQ;
    }
    freq = qfreq;

    uint32_t candidates[ESP_RTL_SDR_PASSPORT_MAX_ENTRIES];
    size_t n_cand = 0;
    auto push_rate = [&](uint32_t r) {
        uint32_t exact = 0;
        if (!esp_rtl_sdr_quantize_sample_rate(r, &exact)) {
            return;
        }
        for (size_t i = 0; i < n_cand; ++i) {
            if (candidates[i] == exact) {
                return;
            }
        }
        if (n_cand < ESP_RTL_SDR_PASSPORT_MAX_ENTRIES) {
            candidates[n_cand++] = exact;
        }
    };
    {
        size_t rec_n = 0;
        (void)esp_rtl_sdr_get_supported_rates(nullptr, 0, &rec_n);
        uint32_t rec[ESP_RTL_SDR_PASSPORT_MAX_ENTRIES];
        size_t written = 0;
        if (rec_n > ESP_RTL_SDR_PASSPORT_MAX_ENTRIES) {
            rec_n = ESP_RTL_SDR_PASSPORT_MAX_ENTRIES;
        }
        (void)esp_rtl_sdr_get_supported_rates(rec, rec_n, &written);
        for (size_t i = 0; i < written && i < rec_n; ++i) {
            push_rate(rec[i]);
        }
    }
    if (!local_opts.recommended_only) {
        for (uint32_t r : kPassportExtraRates) {
            push_rate(r);
        }
    }

    std::memset(out_passport, 0, sizeof(*out_passport));
    out_passport->struct_size = sizeof(*out_passport);
    out_passport->probe_freq_hz = freq;
    out_passport->dwell_ms = local_opts.dwell_ms;
    out_passport->best_stable_sps = 0;
    out_passport->max_tried_sps = 0;

    esp_rtl_sdr_event_cb_t cb = nullptr;
    void *ctx = nullptr;
    {
        HandleLock lk(handle, kQueryLockTicks);
        if (lk.ok()) {
            cb = handle->cfg.event_cb;
            ctx = handle->cfg.event_ctx;
        }
    }

    for (size_t i = 0; i < n_cand; ++i) {
        esp_rtl_sdr_passport_entry_t entry{};
        entry.requested_sps = candidates[i];
        entry.exact_sps = candidates[i];
        entry.start_err = ESP_OK;

        esp_rtl_sdr_stream_config_t st;
        esp_rtl_sdr_stream_config_default(&st);
        st.preset = ESP_RTL_SDR_PRESET_CUSTOM_HZ;
        st.frequency_hz = freq;
        st.sample_rate_sps = candidates[i];

        esp_err_t err = esp_rtl_sdr_start(handle, &st);
        entry.start_err = err;
        if (err != ESP_OK) {
            entry.stable = false;
        } else {
            vTaskDelay(pdMS_TO_TICKS(local_opts.dwell_ms));
            esp_rtl_sdr_metrics_t m{};
            if (esp_rtl_sdr_get_metrics(handle, &m) == ESP_OK) {
                entry.effective_sps = m.effective_sps;
                entry.overruns = m.overruns;
                entry.consumer_drops = m.consumer_drops;
                entry.sample_min = m.sample_min;
                entry.sample_max = m.sample_max;
            }
            (void)esp_rtl_sdr_stop(handle, 2000);
            if (entry.exact_sps > 0 && entry.effective_sps > 0) {
                const uint32_t pct =
                    static_cast<uint32_t>((100ull * entry.effective_sps) / entry.exact_sps);
                entry.stable = pct >= local_opts.min_efficiency_pct;
            }
        }

        if (entry.exact_sps > out_passport->max_tried_sps) {
            out_passport->max_tried_sps = entry.exact_sps;
        }
        if (entry.stable && entry.exact_sps >= out_passport->best_stable_sps) {
            out_passport->best_stable_sps = entry.exact_sps;
        }
        if (out_passport->entry_count < ESP_RTL_SDR_PASSPORT_MAX_ENTRIES) {
            out_passport->entries[out_passport->entry_count++] = entry;
        }

        ESP_LOGI(TAG, "passport rate=%u eff=%u over=%u drops=%u stable=%d err=%s",
                 static_cast<unsigned>(entry.exact_sps),
                 static_cast<unsigned>(entry.effective_sps),
                 static_cast<unsigned>(entry.overruns),
                 static_cast<unsigned>(entry.consumer_drops), static_cast<int>(entry.stable),
                 esp_rtl_sdr_err_to_name(entry.start_err));

        if (cb) {
            emit_after_unlock(handle, ESP_RTL_SDR_EVT_PASSPORT_PROGRESS, &entry, cb, ctx);
        }
    }

    out_passport->valid = out_passport->entry_count > 0;
    {
        HandleLock lk(handle);
        if (lk.ok()) {
            handle->passport = *out_passport;
            handle->passport_valid = out_passport->valid;
            set_error_unlocked(handle, ESP_OK);
        }
    }
    if (cb) {
        emit_after_unlock(handle, ESP_RTL_SDR_EVT_PASSPORT_DONE, out_passport, cb, ctx);
    }
    ESP_LOGI(TAG, "passport done entries=%u best_stable=%u",
             static_cast<unsigned>(out_passport->entry_count),
             static_cast<unsigned>(out_passport->best_stable_sps));
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Phase 3 — profile gain / bias                                               */
/* -------------------------------------------------------------------------- */

/**
 * R820T2/R860 manual gain: write reg05 then reg07 directly (no V4
 * board frontend/GPIO routing -- this tuner family's board has 1 RF input,
 * not V4's 3-input triplexer, so run_band_frontend()'s GPIO/Cable-2 logic
 * does not apply here). See private/gain_r820t2.hpp and
 * docs/captures/NOTES.md for the evidence boundary.
 */
static esp_err_t apply_r820t2_gain_records(esp_rtl_sdr_handle *h, int tenth_db,
                                           int *applied_tenth)
{
    const size_t idx = r820t2_nearest_gain_index(tenth_db);
    const R820T2GainStep &st = kR820T2GainSteps[idx];

    const uint8_t reg05 = h->profile == RtlProfileId::BlogV4L
        ? measured_v4l_frontend_plan(frontend_rf_hz(h), h->bias_tee_want, st.reg05,
                                     hf_direct_route(h, frontend_rf_hz(h))).reg05
        : st.reg05;
    esp_err_t err = ESP_FAIL;
    for (int pass = 0; pass < 3; ++pass) {
        err = run_record(h, measured_v4_ir_reg_write(0x05, reg05), false);
        if (err == ESP_OK) {
            err = run_record(h, measured_v4_ir_reg_write(0x07, st.reg07), false);
        }
        if (err == ESP_OK) {
            err = run_record(h, measured_v4_ir_reg_write(0x0c, kMeasuredV4GainReg0c), false);
        }
        if (err == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "R820T2 gain EP0 pass %d failed: %s", pass, esp_rtl_sdr_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(30 + pass * 20));
    }
    if (err != ESP_OK) {
        return err;
    }
    h->tuner_reg05_low_bits = st.reg05 & 0x1f;
    h->tuner_reg07 = st.reg07;
    if (h->profile == RtlProfileId::NooelecSmartV5) h->tuner_auto_applied = false;
    if (applied_tenth != nullptr) {
        *applied_tenth = st.tenth_db;
    }
    return ESP_OK;
}

/** Apply manual gain and the current route together (caller owns bulk pause). */
static esp_err_t apply_gain_records(esp_rtl_sdr_handle *h, int tenth_db, int *applied_tenth)
{
    if (h->profile==RtlProfileId::E4000)
        return run_e4000_gain(h,tenth_db,false,applied_tenth);
    if (rtl_profile_uses_r820t2_i2c_remap(h->profile)) {
        return apply_r820t2_gain_records(h, tenth_db, applied_tenth);
    }

    const size_t idx = measured_v4_nearest_gain_index(tenth_db);
    const MeasuredV4GainStep &st = kMeasuredV4GainSteps[idx];
    const uint32_t rf_hz = frontend_rf_hz(h);
    const bool uhf = measured_v4_frontend_band(rf_hz) == MeasuredV4FrontendBand::UHF;
    const uint8_t reg0c = uhf ? kMeasuredV4TunerAgcReg0c : kMeasuredV4GainReg0c;

    esp_err_t err = ESP_FAIL;
    for (int pass = 0; pass < 3; ++pass) {
        err = run_band_frontend(h, rf_hz, st.reg05, st.reg07, reg0c);
        if (err == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "gain EP0 pass %d failed: %s", pass, esp_rtl_sdr_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(30 + pass * 20));
    }
    if (err != ESP_OK) {
        return err;
    }
    if (applied_tenth != nullptr) {
        *applied_tenth = st.tenth_db;
    }
    return ESP_OK;
}

/** Apply tuner AUTO and the current route together (caller owns bulk pause). */
static esp_err_t apply_tuner_agc_auto_records(esp_rtl_sdr_handle *h)
{
    if (h->profile==RtlProfileId::E4000)
        return run_e4000_gain(h,0,true,nullptr);
    esp_err_t err = ESP_FAIL;
    const uint32_t rf_hz = frontend_rf_hz(h);
    for (int pass = 0; pass < 3; ++pass) {
        if (h->profile == RtlProfileId::BlogV4) {
            err = run_band_frontend(h, rf_hz, kMeasuredV4TunerAgcReg05,
                                    kMeasuredV4TunerAgcReg07, kMeasuredV4TunerAgcReg0c);
        } else {
            uint8_t reg05 = h->profile == RtlProfileId::BlogV4L
                ? measured_v4l_frontend_plan(rf_hz, h->bias_tee_want, 0x03,
                                             hf_direct_route(h, rf_hz)).reg05
                : 0x88;
            uint8_t reg07 = h->profile == RtlProfileId::BlogV4L ? 0x75 : 0x78;
            if (h->profile == RtlProfileId::NooelecSmartV5) {
                reg05 = static_cast<uint8_t>(0x80 | h->tuner_reg05_low_bits);
                reg07 = h->tuner_reg07;
                r820t2_auto_gain_regs(reg05, reg07);
            }
            err = run_record(h, measured_v4_ir_reg_write(0x05, reg05), false);
            if (err == ESP_OK) err = run_record(h, measured_v4_ir_reg_write(0x07, reg07), false);
            if (err == ESP_OK) err = run_record(h, measured_v4_ir_reg_write(0x0c, 0x6b), false);
            if (err == ESP_OK) {
                h->tuner_reg05_low_bits = reg05 & 0x1f;
                h->tuner_reg07 = reg07;
            }
        }
        if (err == ESP_OK) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "tuner AGC AUTO EP0 pass %d failed: %s", pass,
                 esp_rtl_sdr_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(30 + pass * 20));
    }
    return err;
}

/** RTL2832 digital AGC demod 0x19 (caller owns bulk pause). */
static esp_err_t apply_rtl_agc_records(esp_rtl_sdr_handle *h, bool enable)
{
    const RtlControlRecord rec = measured_v4_demod_reg_write(
        kMeasuredV4RtlAgcReg, enable ? kMeasuredV4RtlAgcOn : kMeasuredV4RtlAgcOff);
    esp_err_t err = ESP_FAIL;
    for (int pass = 0; pass < 3; ++pass) {
        err = run_record(h, rec, false);
        if (err == ESP_OK && (h->profile == RtlProfileId::NooelecSmartV5 ||
                             h->profile == RtlProfileId::E4000)) {
            /* V5 2026-09-30 and XTR 2026-10-31 captures settle each write. */
            err = run_record(h, kBlogV3TunerRepeaterOn[1], false);
        }
        if (err == ESP_OK) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "RTL AGC EP0 pass %d failed: %s", pass, esp_rtl_sdr_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(20 + pass * 15));
    }
    return err;
}

/** Apply Bias-T and the current route together (caller owns bulk pause). */
static esp_err_t apply_bias_records(esp_rtl_sdr_handle *h, bool enable)
{
    if (h->profile != RtlProfileId::BlogV4) {
        const esp_err_t err = run_bias_gpio_records(h, enable);
        if (err == ESP_OK) h->bias_tee_want = enable;
        return err;
    }
    esp_err_t err = ESP_OK;
    const uint32_t rf_hz = frontend_rf_hz(h);
    for (int pass = 0; pass < 2; ++pass) {
        const bool uhf = measured_v4_frontend_band(rf_hz) == MeasuredV4FrontendBand::UHF;
        const uint8_t reg0c = (h->tuner_auto_applied || uhf) ? kMeasuredV4TunerAgcReg0c
                                                            : kMeasuredV4GainReg0c;
        h->bias_tee_want = enable;
        err = run_band_frontend(h, rf_hz, h->tuner_reg05_low_bits,
                                h->tuner_reg07, reg0c, true);
        if (err == ESP_OK) {
            /* SYS GPIO path needs a beat before IR gain or bulk resume. */
            vTaskDelay(pdMS_TO_TICKS(40));
            return ESP_OK;
        }
        ESP_LOGW(TAG, "bias EP0 pass %d failed: %s", pass, esp_rtl_sdr_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    return err;
}

/**
 * Drain bulk once, apply pending bias / tuner mode / gain / RTL AGC, resume.
 * Must not run on USB client task. Coalesces stacked pending values.
 */
static esp_err_t apply_pending_sideband_ep0(esp_rtl_sdr_handle *h)
{
    if (h == nullptr || !h->streaming || h->device_gone) return ESP_RTL_SDR_ERR_NOT_STREAMING;
    const auto epoch = h->control_mailbox.epoch();
    if (!epoch || h->start_inflight || h->stop_inflight || h->destroying || h->ep0_sideband_busy || h->retune_busy) return ESP_OK;
    if (!(h->control_mailbox.pending() & kSidebandControlMask)) return ESP_OK;
    if (h->ep0_sideband_busy.exchange(true)) return ESP_OK;
    if (!h->streaming || h->device_gone || h->destroying || h->control_mailbox.epoch() != epoch) {
        h->ep0_sideband_busy = false;
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    }
    if (h->retune_busy) { h->ep0_sideband_busy = false; return ESP_OK; }
    if (h->ep_stall_recover) { h->ep0_sideband_busy = false; return ESP_OK; }

    // Retune priority and sideband snapshot are one metadata transaction.
    const auto batch = h->control_mailbox.begin(kSidebandControlMask, epoch, kRetuneControlMask);
    if (!batch) { h->ep0_sideband_busy = false; return ESP_OK; }
    const auto live_batch = [&] {
        return h->streaming && !h->device_gone && !h->destroying && h->control_mailbox.current(batch);
    };
    if (!bulk_pause_and_drain(h)) {
        // No flag restoration: only unconsumed, unsuperseded revisions survive.
        (void)h->control_mailbox.finish(batch, 0);
        const bool gone = !h->streaming || h->device_gone || h->destroying ||
            h->control_mailbox.epoch() != epoch;
        const bool deferred = !gone && h->ep_stall_recover;
        h->ep0_sideband_busy = false;
        return gone ? ESP_RTL_SDR_ERR_NOT_STREAMING : (deferred ? ESP_OK : ESP_RTL_SDR_ERR_TIMEOUT);
    }
    if (!h->streaming || h->device_gone || h->control_mailbox.epoch() != epoch) {
        (void)h->control_mailbox.finish(batch, 0);
        h->ep0_sideband_busy = false;
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    }

    esp_err_t err = apply_captured_sideband(h, batch, batch.mask, h->frequency_hz, live_batch);

    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_USB;
    if (err == ESP_OK) {
        err = run_acquisition_fifo_reset(h);
        if (err != ESP_OK) { h->streaming = false; h->control_mailbox.close(); h->state = ESP_RTL_SDR_STATE_FAULT; }
    }
    if (!live_batch() && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    if (!acquisition_epoch(h, err == ESP_OK ? ESP_RTL_SDR_ACQ_CONTROL : ESP_RTL_SDR_ACQ_CONTROL_FAILED,
                      err == ESP_OK && h->control_configuration_certain.load()) && err == ESP_OK)
        err = ESP_RTL_SDR_ERR_FAULT;
    if (live_batch() && h->state != ESP_RTL_SDR_STATE_FAULT) {
        const esp_err_t resumed = bulk_resume(h);
        if (resumed != ESP_OK && err == ESP_OK) err = resumed;
    }
    if (!h->control_mailbox.finish(batch, batch.mask) && err == ESP_OK) err = ESP_RTL_SDR_ERR_NOT_STREAMING;
    if (err != ESP_OK) set_error_unlocked(h, err);
    h->ep0_sideband_busy = false;

    /* If newer requests arrived while busy, leave them for next delivery pass. */
    return err;
}

// Caller holds API lock. No USB or callbacks during request publication.
static esp_err_t queue_sideband_locked(esp_rtl_sdr_handle *h, rtl_control::Kind kind,
                                      int64_t value, uint32_t cancel = 0)
{
    if (h->state != ESP_RTL_SDR_STATE_STREAMING || !h->streaming ||
        h->device_gone || h->destroying || h->stop_inflight || h->uninstall_active) {
        set_error_unlocked(h, ESP_RTL_SDR_ERR_NOT_STREAMING);
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    }
    const auto epoch = h->control_mailbox.epoch();
    const auto revision = h->control_mailbox.publish(epoch, kind, value, cancel);
    const esp_err_t err = revision ? ESP_OK : ESP_RTL_SDR_ERR_NOT_STREAMING;
    set_error_unlocked(h, err);
    return err;
}

static int nominal_gain_step(RtlProfileId profile, int tenth_db)
{
    return profile == RtlProfileId::E4000
        ? e4000::kGainSteps[e4000::nearest_gain_index(tenth_db)].tenth_db
        : rtl_profile_uses_r820t2_i2c_remap(profile)
        ? kR820T2GainSteps[r820t2_nearest_gain_index(tenth_db)].tenth_db
        : kMeasuredV4GainSteps[measured_v4_nearest_gain_index(tenth_db)].tenth_db;
}

esp_err_t esp_rtl_sdr_set_tuner_gain_mode(esp_rtl_sdr_handle_t handle,
                                          esp_rtl_sdr_gain_mode_t mode)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    if (mode != ESP_RTL_SDR_GAIN_MODE_AUTO && mode != ESP_RTL_SDR_GAIN_MODE_MANUAL) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t required = mode == ESP_RTL_SDR_GAIN_MODE_AUTO
                                  ? ESP_RTL_SDR_CAP_GAIN_AUTO
                                  : ESP_RTL_SDR_CAP_GAIN;
    if ((handle->device_caps & required) == 0) {
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    if (check_not_reentrant(handle) != ESP_OK) {
        return ESP_RTL_SDR_ERR_REENTRANT;
    }

    {
        HandleLock lk(handle);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (!handle->iface_claimed || handle->dev == nullptr) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_CLAIMED);
            return ESP_RTL_SDR_ERR_NOT_CLAIMED;
        }
        const auto pending_rf = handle->control_mailbox.peek(rtl_control::Kind::Frequency);
        const uint32_t rf_hz = pending_rf.revision ? static_cast<uint32_t>(pending_rf.value) : handle->frequency_hz.load();
        if (rtl_profile_uses_v3_direct_sampling(handle->profile, rf_hz)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_UNSUPPORTED);
            return ESP_RTL_SDR_ERR_UNSUPPORTED;
        }
        if (handle->state != ESP_RTL_SDR_STATE_STREAMING || !handle->streaming ||
            handle->device_gone || handle->destroying || handle->stop_inflight || handle->uninstall_active) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_STREAMING);
            return ESP_RTL_SDR_ERR_NOT_STREAMING;
        }
        const auto control = handle->control_mailbox.view();
        const auto pending = control.mask;
        const auto last_gain = control.latest(rtl_control::Kind::Gain);
        const auto last_mode = control.latest(rtl_control::Kind::GainMode);
        // No-op detection may read applied fields only while EP0 is idle.
        if (!(pending & kGainControlMask)) {
            ControlQueryGuard query(handle);
            if (query.ok()) {
                const auto requested_mode = last_gain.revision > last_mode.revision ? ESP_RTL_SDR_GAIN_MODE_MANUAL
                    : last_mode.revision ? static_cast<esp_rtl_sdr_gain_mode_t>(last_mode.value) : handle->gain_mode;
                const bool already = mode == ESP_RTL_SDR_GAIN_MODE_AUTO
                    ? handle->tuner_auto_applied : handle->gain_mode == ESP_RTL_SDR_GAIN_MODE_MANUAL;
                if (already && requested_mode == mode && handle->control_configuration_certain) {
                    set_error_unlocked(handle, ESP_OK);
                    return ESP_OK;
                }
            }
        }
        if (mode == ESP_RTL_SDR_GAIN_MODE_AUTO)
            return queue_sideband_locked(handle, rtl_control::Kind::GainMode, mode,
                                         rtl_control::bit(rtl_control::Kind::Gain));
        if (last_gain.revision)
            return queue_sideband_locked(handle, rtl_control::Kind::Gain, last_gain.value,
                                         rtl_control::bit(rtl_control::Kind::GainMode));
        // No accepted ladder yet: let the EP0 owner restore its own shadow.
        return queue_sideband_locked(handle, rtl_control::Kind::GainMode, mode,
                                     rtl_control::bit(rtl_control::Kind::Gain));
    }
}

esp_err_t esp_rtl_sdr_get_tuner_gain_mode(esp_rtl_sdr_handle_t handle,
                                          esp_rtl_sdr_gain_mode_t *out_mode)
{
    if (out_mode == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    const auto control = handle->control_mailbox.view();
    const auto gain = control.latest(rtl_control::Kind::Gain);
    const auto mode = control.latest(rtl_control::Kind::GainMode);
    if (gain.revision || mode.revision) {
        *out_mode = gain.revision > mode.revision ? ESP_RTL_SDR_GAIN_MODE_MANUAL
            : static_cast<esp_rtl_sdr_gain_mode_t>(mode.value);
    } else {
        ControlQueryGuard query(handle);
        if (!query.ok()) return ESP_RTL_SDR_ERR_BUSY;
        *out_mode = handle->gain_mode;
    }
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_set_tuner_gain(esp_rtl_sdr_handle_t handle, int gain_tenth_db)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    if ((handle->device_caps & ESP_RTL_SDR_CAP_GAIN) == 0) {
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    if (check_not_reentrant(handle) != ESP_OK) {
        return ESP_RTL_SDR_ERR_REENTRANT;
    }

    {
        HandleLock lk(handle);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (!handle->iface_claimed || handle->dev == nullptr) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_CLAIMED);
            return ESP_RTL_SDR_ERR_NOT_CLAIMED;
        }
        const auto pending_rf = handle->control_mailbox.peek(rtl_control::Kind::Frequency);
        const uint32_t rf_hz = pending_rf.revision ? static_cast<uint32_t>(pending_rf.value) : handle->frequency_hz.load();
        if (rtl_profile_uses_v3_direct_sampling(handle->profile, rf_hz)) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_UNSUPPORTED);
            return ESP_RTL_SDR_ERR_UNSUPPORTED;
        }
        return queue_sideband_locked(handle, rtl_control::Kind::Gain,
                                     nominal_gain_step(handle->profile, gain_tenth_db),
                                     rtl_control::bit(rtl_control::Kind::GainMode));
    }
}

esp_err_t esp_rtl_sdr_get_tuner_gain(esp_rtl_sdr_handle_t handle, int *out_gain_tenth_db)
{
    if (out_gain_tenth_db == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    const auto gain = handle->control_mailbox.latest(rtl_control::Kind::Gain);
    if (gain.revision) *out_gain_tenth_db = static_cast<int>(gain.value);
    else {
        ControlQueryGuard query(handle);
        if (!query.ok()) return ESP_RTL_SDR_ERR_BUSY;
        *out_gain_tenth_db = handle->gain_tenth_db;
    }
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_tuner_gains(esp_rtl_sdr_handle_t handle, int *out_gains_tenth_db,
                                      size_t max_count, size_t *out_count)
{
    if (out_count == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    if ((handle->device_caps & ESP_RTL_SDR_CAP_GAIN) == 0) {
        *out_count = 0;
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    const bool r820 = rtl_profile_uses_r820t2_i2c_remap(handle->profile);
    const bool e4=handle->profile==RtlProfileId::E4000;
    const size_t count = e4 ? e4000::kGainStepCount : r820 ? kR820T2GainStepCount : kMeasuredV4GainStepCount;
    *out_count = count;
    if (out_gains_tenth_db == nullptr || max_count == 0) {
        return ESP_OK; /* size query */
    }
    const size_t n = (max_count < count) ? max_count : count;
    for (size_t i = 0; i < n; ++i) {
        out_gains_tenth_db[i] = e4 ? e4000::kGainSteps[i].tenth_db : r820 ? kR820T2GainSteps[i].tenth_db
                                       : kMeasuredV4GainSteps[i].tenth_db;
    }
    *out_count = n;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_tuner_bandwidths(esp_rtl_sdr_handle_t handle,
                                            uint32_t *out_hz, size_t max_count,
                                            size_t *out_count)
{
    if (out_count == nullptr) return ESP_ERR_INVALID_ARG;
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    const auto control = handle->control_mailbox.view();
    const auto pending_rf = control.peek(rtl_control::Kind::Frequency);
    const uint32_t rf_hz = pending_rf.revision ? static_cast<uint32_t>(pending_rf.value) : handle->frequency_hz.load();
    const auto pending_rate = control.peek(rtl_control::Kind::Rate);
    // The retune worker can publish a different HF route without the API lock.
    // Bind the count and values to one table, selected from one route snapshot.
    const MeasuredBandwidthList list = measured_tuner_bandwidth_list(
        handle->profile, rf_hz, hf_direct_route(handle, rf_hz));
    if ((handle->device_caps & ESP_RTL_SDR_CAP_TUNER_BANDWIDTH) == 0 ||
        !rate_uses_measured_bandwidth(static_cast<uint32_t>(pending_rate.revision ? pending_rate.value : handle->sample_rate_sps.load())) || list.count == 0) {
        *out_count = 0;
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    *out_count = list.count;
    if (out_hz == nullptr || max_count == 0) return ESP_OK;
    const size_t n = max_count < list.count ? max_count : list.count;
    for (size_t i = 0; i < n; ++i) out_hz[i] = list.values[i];
    *out_count = n;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_set_tuner_bandwidth(esp_rtl_sdr_handle_t handle, uint32_t hz)
{
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    if (!handle->streaming || !handle->iface_claimed) {
        return ESP_RTL_SDR_ERR_NOT_STREAMING;
    }
    const auto control = handle->control_mailbox.view();
    const auto pending_rf = control.peek(rtl_control::Kind::Frequency);
    const uint32_t rf_hz = pending_rf.revision ? static_cast<uint32_t>(pending_rf.value) : handle->frequency_hz.load();
    const auto pending_rate = control.peek(rtl_control::Kind::Rate);
    MeasuredTunerBandwidthPlan plan{};
    if ((handle->device_caps & ESP_RTL_SDR_CAP_TUNER_BANDWIDTH) == 0 ||
        !rate_uses_measured_bandwidth(static_cast<uint32_t>(pending_rate.revision ? pending_rate.value : handle->sample_rate_sps.load())) ||
        !measured_tuner_bandwidth_plan(handle->profile, rf_hz, hz, &plan,
                                       hf_direct_route(handle, rf_hz))) {
        set_error_unlocked(handle, ESP_RTL_SDR_ERR_UNSUPPORTED);
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    return queue_sideband_locked(handle, rtl_control::Kind::Bandwidth, hz);
}

esp_err_t esp_rtl_sdr_get_tuner_bandwidth_state(esp_rtl_sdr_handle_t handle,
                                                 uint32_t *requested_hz,
                                                 uint32_t *applied_hz)
{
    if (requested_hz == nullptr || applied_hz == nullptr) return ESP_ERR_INVALID_ARG;
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    ControlQueryGuard query(handle);
    if (!query.ok()) return ESP_RTL_SDR_ERR_BUSY;
    if (!handle->control_configuration_certain) return ESP_RTL_SDR_ERR_UNSUPPORTED;
    if ((handle->device_caps & ESP_RTL_SDR_CAP_TUNER_BANDWIDTH) == 0 ||
        !handle->bandwidth_applied_valid) return ESP_RTL_SDR_ERR_UNSUPPORTED;
    const auto width = handle->control_mailbox.peek(rtl_control::Kind::Bandwidth);
    *requested_hz = width.revision ? static_cast<uint32_t>(width.value) : handle->bandwidth_requested_hz;
    *applied_hz = handle->bandwidth_applied.requested_hz;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_set_hf_direct_min_hz(esp_rtl_sdr_handle_t handle, uint32_t min_hz)
{
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    if (min_hz != 0 && !profile_has_hf_direct_route(handle->profile))
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    if (handle->destroying || handle->start_inflight || handle->stop_inflight ||
        handle->uninstall_active || handle->device_gone ||
        (handle->state != ESP_RTL_SDR_STATE_IDLE && handle->state != ESP_RTL_SDR_STATE_STREAMING))
        return ESP_RTL_SDR_ERR_BUSY;
    const uint32_t floor_hz = kR820T2NativeMinHz;
    const uint32_t threshold = min_hz == 0 ? 0 : (min_hz < floor_hz ? floor_hz : min_hz);
    // Only the retune/start owner changes the captured hardware route.
    handle->hf_direct_requested_min_hz = threshold;
    if (handle->state == ESP_RTL_SDR_STATE_IDLE) handle->hf_direct_min_hz = threshold;
    ESP_LOGI(TAG, "HF direct route requested min=%u Hz (0 = upconverter)", static_cast<unsigned>(threshold));
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_set_offset_tuning(esp_rtl_sdr_handle_t handle, bool enabled)
{
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    const esp_err_t re = check_not_reentrant(handle);
    if (re != ESP_OK) return re;
    if (!(handle->device_caps & ESP_RTL_SDR_CAP_OFFSET_TUNING))
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    if (handle->state != ESP_RTL_SDR_STATE_IDLE) return ESP_RTL_SDR_ERR_BUSY;
    handle->e4000_offset_requested = enabled;
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_offset_tuning_state(esp_rtl_sdr_handle_t handle,
                                            esp_rtl_sdr_offset_tuning_state_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    if (!handle_ok(handle)) return ESP_RTL_SDR_ERR_STALE_HANDLE;
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) return ESP_RTL_SDR_ERR_TIMEOUT;
    if (!(handle->device_caps & ESP_RTL_SDR_CAP_OFFSET_TUNING))
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    ControlQueryGuard query(handle);
    if (!query.ok()) return ESP_RTL_SDR_ERR_BUSY;
    *out = {};
    out->requested = handle->e4000_offset_requested;
    if (handle->state == ESP_RTL_SDR_STATE_STREAMING && handle->control_configuration_certain) {
        out->applied_offset_hz = handle->e4000_offset_applied_hz;
        out->tuner_lo_hz = handle->last_lo_hz;
        out->iq_center_hz = handle->frequency_hz;
    }
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_hf_direct_min_hz(esp_rtl_sdr_handle_t handle, uint32_t *out_min_hz)
{
    if (out_min_hz == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    *out_min_hz = handle->hf_direct_requested_min_hz.load();
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_set_bias_tee(esp_rtl_sdr_handle_t handle, bool enable)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    if ((handle->device_caps & ESP_RTL_SDR_CAP_BIAS_TEE) == 0) {
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    if (check_not_reentrant(handle) != ESP_OK) {
        return ESP_RTL_SDR_ERR_REENTRANT;
    }

    {
        HandleLock lk(handle);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (!handle->iface_claimed || handle->dev == nullptr) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_CLAIMED);
            return ESP_RTL_SDR_ERR_NOT_CLAIMED;
        }
        if (enable && handle->profile == RtlProfileId::BlogV3) {
            ESP_LOGW(TAG, "BlogV3 identity may be a generic R820T2 stick: verify antenna/load safety before enabling bias-T");
        }
        return queue_sideband_locked(handle, rtl_control::Kind::Bias, enable);
    }
}

esp_err_t esp_rtl_sdr_set_rtl_agc(esp_rtl_sdr_handle_t handle, bool enable)
{
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    if ((handle->device_caps & ESP_RTL_SDR_CAP_RTL_AGC) == 0) {
        return ESP_RTL_SDR_ERR_UNSUPPORTED;
    }
    if (check_not_reentrant(handle) != ESP_OK) {
        return ESP_RTL_SDR_ERR_REENTRANT;
    }

    {
        HandleLock lk(handle);
        if (!lk.ok()) {
            return ESP_RTL_SDR_ERR_TIMEOUT;
        }
        if (!handle->iface_claimed || handle->dev == nullptr) {
            set_error_unlocked(handle, ESP_RTL_SDR_ERR_NOT_CLAIMED);
            return ESP_RTL_SDR_ERR_NOT_CLAIMED;
        }
        return queue_sideband_locked(handle, rtl_control::Kind::RtlAgc, enable);
    }
}

esp_err_t esp_rtl_sdr_get_rtl_agc(esp_rtl_sdr_handle_t handle, bool *out_enable)
{
    if (out_enable == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    const auto rtl = handle->control_mailbox.latest(rtl_control::Kind::RtlAgc);
    if (rtl.revision) *out_enable = rtl.value != 0;
    else {
        ControlQueryGuard query(handle);
        if (!query.ok()) return ESP_RTL_SDR_ERR_BUSY;
        *out_enable = handle->rtl_agc_want;
    }
    return ESP_OK;
}

esp_err_t esp_rtl_sdr_get_bias_tee(esp_rtl_sdr_handle_t handle, bool *out_enable)
{
    if (out_enable == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle_ok(handle)) {
        return ESP_RTL_SDR_ERR_STALE_HANDLE;
    }
    HandleLock lk(handle, kQueryLockTicks);
    if (!lk.ok()) {
        return ESP_RTL_SDR_ERR_TIMEOUT;
    }
    const auto bias = handle->control_mailbox.peek(rtl_control::Kind::Bias);
    if (bias.revision) *out_enable = bias.value != 0;
    else {
        ControlQueryGuard query(handle);
        if (!query.ok()) return ESP_RTL_SDR_ERR_BUSY;
        *out_enable = handle->bias_tee_want;
    }
    return ESP_OK;
}
