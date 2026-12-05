/*
 * Host unit tests for esp_rtl_sdr pure policy (no USB / FreeRTOS / IDF).
 * TheOrc-style: claims about rates/config/version must have automated proof.
 *
 * Build & run: tests/scripts/run_host_tests.ps1  (or .sh)
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>

#include "esp_rtl_sdr.h"
#include "measured_gain_bias_v4.hpp"
#include "reentrancy.hpp"
#include "resampler_ratio.hpp"
#include "smoke_soak_scope.h"

static int g_failed = 0;
static int g_passed = 0;

#define EXPECT_TRUE(cond)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            g_failed++;                                                        \
        } else {                                                               \
            g_passed++;                                                        \
        }                                                                      \
    } while (0)

#define EXPECT_EQ_U(a, b)                                                      \
    do {                                                                       \
        const auto _a = (a);                                                   \
        const auto _b = (b);                                                   \
        if (_a != _b) {                                                        \
            std::printf("FAIL %s:%d: %s (%u) != %s (%u)\n", __FILE__, __LINE__, \
                        #a, (unsigned)_a, #b, (unsigned)_b);                   \
            g_failed++;                                                        \
        } else {                                                               \
            g_passed++;                                                        \
        }                                                                      \
    } while (0)

#define EXPECT_EQ_I(a, b)                                                      \
    do {                                                                       \
        const auto _a = (a);                                                   \
        const auto _b = (b);                                                   \
        if (_a != _b) {                                                        \
            std::printf("FAIL %s:%d: %s (%d) != %s (%d)\n", __FILE__, __LINE__, \
                        #a, (int)_a, #b, (int)_b);                             \
            g_failed++;                                                        \
        } else {                                                               \
            g_passed++;                                                        \
        }                                                                      \
    } while (0)

#define EXPECT_STREQ(a, b)                                                     \
    do {                                                                       \
        const char *_a = (a);                                                  \
        const char *_b = (b);                                                  \
        if (_a == nullptr || _b == nullptr || std::strcmp(_a, _b) != 0) {     \
            std::printf("FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__,  \
                        _a ? _a : "(null)", _b ? _b : "(null)");               \
            g_failed++;                                                        \
        } else {                                                               \
            g_passed++;                                                        \
        }                                                                      \
    } while (0)

static void test_version(void)
{
    const char *vs = esp_rtl_sdr_get_version_string();
    EXPECT_TRUE(vs != nullptr);
    EXPECT_TRUE(vs[0] != '\0');
    EXPECT_STREQ(vs, ESP_RTL_SDR_VERSION_STRING);

    EXPECT_STREQ(vs, ESP_RTL_SDR_VERSION_STRING);
#if ESP_RTL_SDR_VERSION_IS_PRERELEASE
    EXPECT_TRUE(std::strstr(vs, "-rc") != nullptr);
#else
    char expect[32];
    std::snprintf(expect, sizeof(expect), "%u.%u.%u", ESP_RTL_SDR_VERSION_MAJOR,
                  ESP_RTL_SDR_VERSION_MINOR, ESP_RTL_SDR_VERSION_PATCH);
    EXPECT_STREQ(vs, expect);
#endif

    const uint32_t packed = esp_rtl_sdr_get_version();
    EXPECT_EQ_U((packed >> 16) & 0xff, ESP_RTL_SDR_VERSION_MAJOR);
    EXPECT_EQ_U((packed >> 8) & 0xff, ESP_RTL_SDR_VERSION_MINOR);
    EXPECT_EQ_U(packed & 0xff, ESP_RTL_SDR_VERSION_PATCH);

    EXPECT_EQ_U(ESP_RTL_SDR_VERSION_NUMBER,
                ESP_RTL_SDR_VERSION_MAJOR * 10000u + ESP_RTL_SDR_VERSION_MINOR * 100u +
                    ESP_RTL_SDR_VERSION_PATCH);
}

static void test_capabilities(void)
{
    const uint32_t c = esp_rtl_sdr_get_capabilities();
    const uint32_t need_on = ESP_RTL_SDR_CAP_STREAM | ESP_RTL_SDR_CAP_RETUNE |
                             ESP_RTL_SDR_CAP_METRICS | ESP_RTL_SDR_CAP_CUSTOM_HZ |
                             ESP_RTL_SDR_CAP_HOTPLUG | ESP_RTL_SDR_CAP_FREQ_CORRECTION |
                             ESP_RTL_SDR_CAP_MULTI_DEVICE | ESP_RTL_SDR_CAP_SYNC_READ |
                             ESP_RTL_SDR_CAP_CONTINUOUS_RATE | ESP_RTL_SDR_CAP_NEED |
                             ESP_RTL_SDR_CAP_HEALTH | ESP_RTL_SDR_CAP_PASSPORT |
                             ESP_RTL_SDR_CAP_DELIVERY_MODE;
    EXPECT_EQ_U(c & need_on, need_on);

    /* Measured Blog V4 lab 2026-08-12 — CAP_GAIN / CAP_BIAS_TEE on */
    EXPECT_TRUE((c & ESP_RTL_SDR_CAP_BIAS_TEE) != 0);
    EXPECT_TRUE((c & ESP_RTL_SDR_CAP_GAIN) != 0);
    /* 0.7.7 HF upconverter path */
    EXPECT_TRUE((c & ESP_RTL_SDR_CAP_HF_UPCONVERTER) != 0);
    /* 0.7.8 measured Tuner AUTO + RTL digital AGC */
    EXPECT_TRUE((c & ESP_RTL_SDR_CAP_GAIN_AUTO) != 0);
    EXPECT_TRUE((c & ESP_RTL_SDR_CAP_RTL_AGC) != 0);
    EXPECT_TRUE((c & ESP_RTL_SDR_CAP_DIRECT_SAMPLING) != 0);
    EXPECT_TRUE((c & ESP_RTL_SDR_CAP_IQ_ACQUIRE) == 0);
}

static void test_measured_agc_tables(void)
{
    /* Tuner AUTO trio is not a manual ladder step. */
    EXPECT_EQ_U(kMeasuredV4TunerAgcReg05, 0xe8);
    EXPECT_EQ_U(kMeasuredV4TunerAgcReg07, 0x78);
    EXPECT_EQ_U(kMeasuredV4TunerAgcReg0c, 0x6b);
    EXPECT_TRUE(kMeasuredV4TunerAgcReg0c != kMeasuredV4GainReg0c);

    bool auto_matches_manual = false;
    for (size_t i = 0; i < kMeasuredV4GainStepCount; ++i) {
        if (kMeasuredV4GainSteps[i].reg05 == kMeasuredV4TunerAgcReg05 &&
            kMeasuredV4GainSteps[i].reg07 == kMeasuredV4TunerAgcReg07) {
            auto_matches_manual = true;
        }
    }
    EXPECT_TRUE(!auto_matches_manual);

    /* 29.7 dB parked UI during capture is still on the manual ladder. */
    const size_t i297 = measured_v4_nearest_gain_index(297);
    EXPECT_EQ_I(kMeasuredV4GainSteps[i297].tenth_db, 297);
    EXPECT_EQ_U(kMeasuredV4GainSteps[i297].reg05, 0xf7);
    EXPECT_EQ_U(kMeasuredV4GainSteps[i297].reg07, 0x67);

    EXPECT_EQ_U(kMeasuredV4RtlAgcWvalue, 0x1920);
    EXPECT_EQ_U(kMeasuredV4RtlAgcWindex, 0x0010);
    EXPECT_EQ_U(kMeasuredV4RtlAgcOn, 0x25);
    EXPECT_EQ_U(kMeasuredV4RtlAgcOff, 0x05);
    EXPECT_TRUE(kMeasuredV4RtlAgcOn != kMeasuredV4RtlAgcOff);
    EXPECT_EQ_U(measured_v4_nearest_gain_index(std::numeric_limits<int>::min()), 0u);
    EXPECT_EQ_U(measured_v4_nearest_gain_index(std::numeric_limits<int>::max()),
                kMeasuredV4GainStepCount - 1);

    const RtlControlRecord ir = measured_v4_ir_reg_write(0x05, kMeasuredV4TunerAgcReg05);
    EXPECT_EQ_U(ir.value, 0x0074);
    EXPECT_EQ_U(ir.index, 0x0610);
    EXPECT_EQ_U(ir.request_type, 0x40);
    EXPECT_EQ_U(ir.length, 2);
    EXPECT_EQ_U(ir.data[0], 0x05);
    EXPECT_EQ_U(ir.data[1], 0xe8);

    const RtlControlRecord dem =
        measured_v4_demod_reg_write(kMeasuredV4RtlAgcReg, kMeasuredV4RtlAgcOn);
    EXPECT_EQ_U(dem.value, 0x1920);
    EXPECT_EQ_U(dem.index, 0x0010);
    EXPECT_EQ_U(dem.length, 1);
    EXPECT_EQ_U(dem.data[0], 0x25);
}

static void test_v4_frontend_composition(void)
{
    struct BandCase {
        uint32_t hz;
        MeasuredV4FrontendBand band;
        uint8_t r6;
        uint8_t r5;
    };
    constexpr BandCase cases[] = {
        {1120000u, MeasuredV4FrontendBand::HF, 0x38, 0xa3},
        {10000000u, MeasuredV4FrontendBand::HF, 0x38, 0xa3},
        {28799999u, MeasuredV4FrontendBand::HF, 0x38, 0xa3},
        {28800000u, MeasuredV4FrontendBand::HF, 0x38, 0xa3},
        {28800001u, MeasuredV4FrontendBand::VHF, 0x30, 0xe3},
        {100000000u, MeasuredV4FrontendBand::VHF, 0x30, 0xe3},
        {249999999u, MeasuredV4FrontendBand::VHF, 0x30, 0xe3},
        {250000000u, MeasuredV4FrontendBand::UHF, 0x30, 0x83},
        {1090000000u, MeasuredV4FrontendBand::UHF, 0x30, 0x83},
    };
    for (const BandCase &c : cases) {
        const auto p = measured_v4_frontend_plan(c.hz, false, 0x03);
        EXPECT_EQ_U((int)p.band, (int)c.band);
        EXPECT_EQ_U(p.reg06, c.r6);
        EXPECT_EQ_U(p.reg05, c.r5);
        EXPECT_EQ_U(p.gpd, 0x06);
        EXPECT_EQ_U(p.gpoe, 0x39);
    }

    for (const uint32_t hz : {1120000u, 100000000u, 1090000000u}) {
        const bool hf = measured_v4_frontend_band(hz) == MeasuredV4FrontendBand::HF;
        const auto off = measured_v4_frontend_plan(hz, false, 0xf7);
        const auto on = measured_v4_frontend_plan(hz, true, 0xf7);
        EXPECT_EQ_U(off.gpo, hf ? 0x18 : 0x38);
        EXPECT_EQ_U(on.gpo, hf ? 0x19 : 0x39);
        EXPECT_EQ_U(off.gpo ^ on.gpo, 0x01);
        EXPECT_EQ_U(off.reg05 & 0x1f, 0x17);
        EXPECT_EQ_U(on.reg05, off.reg05);
    }

    EXPECT_EQ_U(measured_v4_frontend_plan(1120000u, false, 0xf7).reg05, 0xb7);
    EXPECT_EQ_U(measured_v4_frontend_plan(100000000u, false, 0xf7).reg05, 0xf7);
    EXPECT_EQ_U(measured_v4_frontend_plan(1090000000u, false, 0xf7).reg05, 0x97);
    EXPECT_EQ_U(measured_v4_frontend_plan(1120000u, false, kMeasuredV4TunerAgcReg05)
                    .reg05,
                0xa8);
    EXPECT_EQ_U(measured_v4_frontend_plan(100000000u, false, kMeasuredV4TunerAgcReg05)
                    .reg05,
                0xe8);
    EXPECT_EQ_U(measured_v4_frontend_plan(1090000000u, false, kMeasuredV4TunerAgcReg05)
                    .reg05,
                0x88);

    /* OFF -> ON -> OFF changes only GPIO0, including while HF owns GPIO5. */
    const auto bias_off = measured_v4_frontend_plan(1120000u, false, 0xf0);
    const auto bias_on = measured_v4_frontend_plan(1120000u, true, bias_off.reg05_low_bits);
    const auto bias_off_again =
        measured_v4_frontend_plan(1120000u, false, bias_on.reg05_low_bits);
    EXPECT_EQ_U(bias_off.gpo, 0x18);
    EXPECT_EQ_U(bias_on.gpo, 0x19);
    EXPECT_EQ_U(bias_off_again.gpo, bias_off.gpo);
    EXPECT_EQ_U(bias_off_again.reg05, bias_off.reg05);

    /* VHF -> HF -> VHF and HF -> UHF -> HF preserve gain and Bias-T. */
    const auto vhf = measured_v4_frontend_plan(100000000u, true, 0xf7);
    const auto hf_from_vhf =
        measured_v4_frontend_plan(1120000u, true, vhf.reg05_low_bits);
    const auto vhf_return =
        measured_v4_frontend_plan(100000000u, true, hf_from_vhf.reg05_low_bits);
    const auto uhf_from_hf =
        measured_v4_frontend_plan(1090000000u, true, hf_from_vhf.reg05_low_bits);
    const auto hf_from_uhf =
        measured_v4_frontend_plan(1120000u, true, uhf_from_hf.reg05_low_bits);
    EXPECT_EQ_U(vhf.reg05, vhf_return.reg05);
    EXPECT_EQ_U(hf_from_vhf.reg05, hf_from_uhf.reg05);
    EXPECT_EQ_U(vhf.gpo ^ hf_from_vhf.gpo, 0x20);
    EXPECT_EQ_U(uhf_from_hf.gpo ^ hf_from_uhf.gpo, 0x20);
    EXPECT_EQ_U(vhf.gpo & 0x01, hf_from_uhf.gpo & 0x01);
    EXPECT_EQ_U(uhf_from_hf.gpo & 0x01, hf_from_uhf.gpo & 0x01);

    /* HF manual gain changes and manual -> AUTO retain the HF input mask. */
    const auto hf_manual_low = measured_v4_frontend_plan(1120000u, false, 0xf0);
    const auto hf_manual_high = measured_v4_frontend_plan(1120000u, false, 0xf7);
    const auto hf_auto =
        measured_v4_frontend_plan(1120000u, false, kMeasuredV4TunerAgcReg05);
    EXPECT_EQ_U(hf_manual_low.reg05, 0xb0);
    EXPECT_EQ_U(hf_manual_high.reg05, 0xb7);
    EXPECT_EQ_U(hf_auto.reg05, 0xa8);

    /* At 28.8 MHz Cable-2 remains selected, but no LO offset is added. */
    EXPECT_TRUE(!esp_rtl_sdr_frequency_uses_hf_upconverter(28800000u));
    EXPECT_EQ_U(esp_rtl_sdr_tuner_frequency_hz(28800000u), 28800000u);
}

static void test_callback_reentry_is_task_local(void)
{
    const void *delivery = reinterpret_cast<const void *>(0x1000);
    const void *app = reinterpret_cast<const void *>(0x2000);

    EXPECT_TRUE(!esp_rtl_sdr_caller_is_event_callback(0, delivery, app));
    EXPECT_TRUE(!esp_rtl_sdr_caller_is_event_callback(1, nullptr, app));
    EXPECT_TRUE(!esp_rtl_sdr_caller_is_event_callback(1, delivery, nullptr));
    /* Delivery task emitting: app task is NOT reentrant. */
    EXPECT_TRUE(!esp_rtl_sdr_caller_is_event_callback(1, delivery, app));
    /* Callback task calling a setter: IS reentrant. */
    EXPECT_TRUE(esp_rtl_sdr_caller_is_event_callback(1, delivery, delivery));
    EXPECT_TRUE(esp_rtl_sdr_caller_is_event_callback(2, app, app));
}

static void test_rate_windows(void)
{
    /* Named + continuous */
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_250K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_256K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_960K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_1024K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_1800K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_2048K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_2400K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_2560K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_3200K));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(1536000));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(1200000));
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(3400000));
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(3600000));

    /* Window edges (low min is 225001 — not 225000; ratio field / desktop parity) */
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_LOW_MIN_HZ));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_LOW_MAX_HZ));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_HIGH_MIN_HZ));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_HIGH_MAX_HZ));
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(225001));

    /* Rejects */
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(0));
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(225000)); /* desktop + ratio mask */
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_LOW_MIN_HZ - 1));
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_LOW_MAX_HZ + 1)); /* gap */
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(500000));
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_HIGH_MIN_HZ - 1));
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(ESP_RTL_SDR_RATE_HIGH_MAX_HZ + 1));
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(4000000));

    uint32_t exact = 0;
    EXPECT_TRUE(esp_rtl_sdr_quantize_sample_rate(2048000, &exact));
    EXPECT_EQ_U(exact, 2048000u);
    EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(exact));

    /* Idempotent: quantize(exact) stays exact (or very close re-quantizable) */
    uint32_t exact2 = 0;
    EXPECT_TRUE(esp_rtl_sdr_quantize_sample_rate(exact, &exact2));
    EXPECT_EQ_U(exact2, exact);

    /* Re-quantize request maps to same exact */
    uint32_t again = 0;
    EXPECT_TRUE(esp_rtl_sdr_quantize_sample_rate(2048000, &again));
    EXPECT_EQ_U(again, exact);

    /* Low band must round-trip. Dividing the masked 28-bit field without
     * mirroring bit 27 into bit 28 reported 250000 Hz as 562500 Hz (#24). */
    const uint32_t low_exact_rates[] = {
        225001u, 240000u, 250000u, 256000u, 262144u, 288000u, 300000u,
    };
    for (uint32_t req : low_exact_rates) {
        uint32_t got = 0;
        EXPECT_TRUE(esp_rtl_sdr_quantize_sample_rate(req, &got));
        EXPECT_EQ_U(got, req);
        uint32_t again_low = 0;
        EXPECT_TRUE(esp_rtl_sdr_quantize_sample_rate(got, &again_low));
        EXPECT_EQ_U(again_low, req);
        const uint32_t reg = resampler_ratio_register(got);
        const uint32_t realized = resampler_realized_ratio(reg);
        const uint32_t from_reg = static_cast<uint32_t>(
            (static_cast<uint64_t>(ESP_RTL_SDR_XTAL_HZ) << 22) / realized);
        EXPECT_EQ_U(from_reg, req);
        EXPECT_TRUE((reg & 0x10000000u) == 0u);
        EXPECT_EQ_U(resampler_ratio_register(req), reg);
    }
    EXPECT_EQ_U(resampler_ratio_register(250000u), 0x0cccccccu);
    EXPECT_EQ_U(resampler_realized_ratio(0x0cccccccu), 0x1cccccccu);

    /* 900000 Hz stores the same field as 300000 Hz once bit 27 is mirrored. */
    EXPECT_EQ_U(resampler_ratio_register(900000u), 0x08000000u);
    EXPECT_EQ_U(resampler_realized_ratio(0x08000000u), 0x18000000u);
    EXPECT_TRUE(!esp_rtl_sdr_is_rate_supported(900000u));
    EXPECT_TRUE(!esp_rtl_sdr_quantize_sample_rate(900000u, &exact));
    uint32_t high_edge = 0;
    EXPECT_TRUE(esp_rtl_sdr_quantize_sample_rate(900001u, &high_edge));
    EXPECT_EQ_U(high_edge, 900001u);

    const uint32_t high_exact_rates[] = {
        960000u, 1024000u, 2048000u, 2400000u, 2560000u, 3200000u,
    };
    for (uint32_t req : high_exact_rates) {
        uint32_t got = 0;
        EXPECT_TRUE(esp_rtl_sdr_quantize_sample_rate(req, &got));
        EXPECT_EQ_U(got, req);
        const uint32_t reg = resampler_ratio_register(got);
        EXPECT_EQ_U(resampler_realized_ratio(reg), reg);
    }

    EXPECT_TRUE(!esp_rtl_sdr_quantize_sample_rate(500000, &exact));
    EXPECT_TRUE(!esp_rtl_sdr_quantize_sample_rate(2048000, nullptr));
    EXPECT_TRUE(!esp_rtl_sdr_quantize_sample_rate(0, &exact));

    /* XTAL constant used by formula */
    EXPECT_EQ_U(ESP_RTL_SDR_XTAL_HZ, 28800000u);
}

static void test_recommended_rates(void)
{
    size_t n = 0;
    EXPECT_EQ_I(esp_rtl_sdr_get_supported_rates(nullptr, 0, &n), ESP_OK);
    EXPECT_TRUE(n >= 8);
    EXPECT_TRUE(n <= 16);

    uint32_t rates[16];
    size_t written = 0;
    EXPECT_EQ_I(esp_rtl_sdr_get_supported_rates(rates, n, &written), ESP_OK);
    EXPECT_EQ_U(written, n);

    bool has_960 = false, has_2048 = false, has_2560 = false;
    uint32_t prev = 0;
    for (size_t i = 0; i < written; ++i) {
        EXPECT_TRUE(esp_rtl_sdr_is_rate_supported(rates[i]));
        if (i > 0) {
            EXPECT_TRUE(rates[i] >= prev); /* non-decreasing list */
        }
        prev = rates[i];
        if (rates[i] == ESP_RTL_SDR_RATE_960K) {
            has_960 = true;
        }
        if (rates[i] == ESP_RTL_SDR_RATE_2048K) {
            has_2048 = true;
        }
        if (rates[i] == ESP_RTL_SDR_RATE_2560K) {
            has_2560 = true;
        }
    }
    EXPECT_TRUE(has_960);
    EXPECT_TRUE(has_2048);
    EXPECT_TRUE(has_2560);

    /* Truncated buffer: INVALID_SIZE but still reports total */
    size_t total = 0;
    uint32_t one = 0;
    EXPECT_EQ_I(esp_rtl_sdr_get_supported_rates(&one, 1, &total), ESP_ERR_INVALID_SIZE);
    EXPECT_EQ_U(total, n);
    EXPECT_EQ_U(one, rates[0]);

    EXPECT_EQ_I(esp_rtl_sdr_get_supported_rates(nullptr, 1, &n), ESP_ERR_INVALID_ARG);
    EXPECT_EQ_I(esp_rtl_sdr_get_supported_rates(rates, 1, nullptr), ESP_ERR_INVALID_ARG);
}

static void test_frequency(void)
{
    uint32_t q = 0;
    EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(96123456, &q));
    EXPECT_EQ_U(q, 96123456);

    /* Already quantized */
    EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(100000000, &q));
    EXPECT_EQ_U(q, 100000000);

    /* Range edges — experimental V4 LF span plus exact-Hz requests. */
    EXPECT_EQ_U(ESP_RTL_SDR_FREQ_MIN_HZ, 24000u);
    EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(ESP_RTL_SDR_FREQ_MIN_HZ, &q));
    EXPECT_EQ_U(q, ESP_RTL_SDR_FREQ_MIN_HZ);
    EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(ESP_RTL_SDR_FREQ_MAX_HZ, &q));
    EXPECT_EQ_U(q, ESP_RTL_SDR_FREQ_MAX_HZ);
    EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(5000000u, &q));
    EXPECT_EQ_U(q, 5000000u);
    EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(15105000u, &q));
    EXPECT_EQ_U(q, 15105000u);

    EXPECT_TRUE(!esp_rtl_sdr_normalize_frequency(ESP_RTL_SDR_FREQ_MIN_HZ - 1, &q));
    EXPECT_TRUE(!esp_rtl_sdr_normalize_frequency(ESP_RTL_SDR_FREQ_MAX_HZ + 1, &q));
    EXPECT_TRUE(!esp_rtl_sdr_normalize_frequency(1000, &q));
    EXPECT_TRUE(!esp_rtl_sdr_normalize_frequency(2000000000u, &q));
    EXPECT_TRUE(!esp_rtl_sdr_normalize_frequency(100000000, nullptr));

    /* HF upconverter map (public +28.8 MHz) */
    EXPECT_TRUE(esp_rtl_sdr_frequency_uses_hf_upconverter(10000000u));
    EXPECT_TRUE(esp_rtl_sdr_frequency_uses_hf_upconverter(28799999u));
    EXPECT_TRUE(!esp_rtl_sdr_frequency_uses_hf_upconverter(28800000u));
    EXPECT_TRUE(!esp_rtl_sdr_frequency_uses_hf_upconverter(100000000u));
    EXPECT_EQ_U(esp_rtl_sdr_tuner_frequency_hz(10000000u), 38800000u);
    EXPECT_EQ_U(esp_rtl_sdr_tuner_frequency_hz(5000000u), 33800000u);
    EXPECT_EQ_U(esp_rtl_sdr_tuner_frequency_hz(100000000u), 100000000u);

    /* Exact-Hz requests are preserved. */
    EXPECT_EQ_U(ESP_RTL_SDR_FREQ_QUANT_HZ, 1u);
    EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(100000999, &q));
    EXPECT_EQ_U(q, 100000999);
    for (const uint32_t exact_hz : {135600u, 147300u, 472500u, 1000123u}) {
        EXPECT_TRUE(esp_rtl_sdr_normalize_frequency(exact_hz, &q));
        EXPECT_EQ_U(q, exact_hz);
    }

    uint32_t preset = 0;
    EXPECT_EQ_I(esp_rtl_sdr_preset_frequency_hz(ESP_RTL_SDR_PRESET_KZEL_96_1, &preset),
                ESP_OK);
    EXPECT_EQ_U(preset, ESP_RTL_SDR_PRESET_KZEL_HZ);
    EXPECT_EQ_I(esp_rtl_sdr_preset_frequency_hz(ESP_RTL_SDR_PRESET_NOAA_162_4, &preset),
                ESP_OK);
    EXPECT_EQ_U(preset, ESP_RTL_SDR_PRESET_NOAA_HZ);
    EXPECT_EQ_I(esp_rtl_sdr_preset_frequency_hz(ESP_RTL_SDR_PRESET_CUSTOM_HZ, &preset),
                ESP_ERR_INVALID_ARG);
    EXPECT_EQ_I(esp_rtl_sdr_preset_frequency_hz(ESP_RTL_SDR_PRESET_KZEL_96_1, nullptr),
                ESP_ERR_INVALID_ARG);
}

static void test_config_validate(void)
{
    esp_rtl_sdr_config_t cfg;
    esp_rtl_sdr_config_default(&cfg);
    EXPECT_EQ_U(cfg.struct_size, sizeof(cfg));
    EXPECT_EQ_U(cfg.transfer_bytes, ESP_RTL_SDR_DEFAULT_XFER_BYTES);
    EXPECT_EQ_U(cfg.transfer_count, ESP_RTL_SDR_DEFAULT_XFER_COUNT);
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);

    EXPECT_EQ_U(cfg.retune_drain_grace_ms, 0);
    EXPECT_EQ_U(cfg.ep0_experiment_flags, 0);
    cfg.ep0_experiment_flags = ESP_RTL_SDR_EP0_EXPERIMENT_V4L_GPIO_REUSE;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.ep0_experiment_flags = 2;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);
    cfg.ep0_experiment_flags = 0;
    cfg.retune_drain_grace_ms = 5;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.retune_drain_grace_ms = 800;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.retune_drain_grace_ms = 801;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);
    cfg.struct_size = offsetof(esp_rtl_sdr_config_t, retune_drain_grace_ms);
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.struct_size = 1;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    /* Append-only ABI: exact sizeof still OK (min..sizeof). */
    esp_rtl_sdr_config_default(&cfg);
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.struct_size = sizeof(cfg) + 1;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.transfer_bytes = 1000; /* not multiple of 512 */
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.transfer_bytes = 511;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.transfer_bytes = ESP_RTL_SDR_MIN_XFER_BYTES;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);

    esp_rtl_sdr_config_default(&cfg);
    cfg.transfer_count = 1;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.transfer_count = ESP_RTL_SDR_MAX_XFER_COUNT;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);

    esp_rtl_sdr_config_default(&cfg);
    cfg.transfer_count = ESP_RTL_SDR_MAX_XFER_COUNT + 1;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.control_timeout_ms = 0;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.control_timeout_ms = ESP_RTL_SDR_MAX_TIMEOUT_MS + 1;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.usb_task_core_id = 2;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.usb_task_core_id = 0;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.usb_task_core_id = 1;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.usb_task_core_id = 0xFF;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);

    esp_rtl_sdr_config_default(&cfg);
    EXPECT_EQ_U((unsigned)cfg.delivery_mode, (unsigned)ESP_RTL_SDR_DELIVERY_BOTH);
    EXPECT_EQ_U(cfg.pull_ring_bytes, 0);
    cfg.delivery_mode = ESP_RTL_SDR_DELIVERY_CALLBACK;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.delivery_mode = ESP_RTL_SDR_DELIVERY_READ;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.delivery_mode = static_cast<esp_rtl_sdr_delivery_mode_t>(99);
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    esp_rtl_sdr_config_default(&cfg);
    cfg.pull_ring_bytes = 4096;
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_OK);
    cfg.pull_ring_bytes = 1001; /* odd */
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);
    cfg.pull_ring_bytes = 512; /* too small */
    EXPECT_EQ_I(esp_rtl_sdr_config_validate(&cfg), ESP_ERR_INVALID_ARG);

    /* Old struct_size: trailing delivery fields default to BOTH / 0 */
    esp_rtl_sdr_config_default(&cfg);
    cfg.delivery_mode = ESP_RTL_SDR_DELIVERY_READ;
    cfg.pull_ring_bytes = 8192;
    {
        esp_rtl_sdr_config_t old = cfg;
        old.struct_size =
            offsetof(esp_rtl_sdr_config_t, usb_task_core_id) + sizeof(uint8_t);
        EXPECT_EQ_I(esp_rtl_sdr_config_validate(&old), ESP_OK);
    }

    EXPECT_EQ_I(esp_rtl_sdr_config_validate(nullptr), ESP_ERR_INVALID_ARG);
    esp_rtl_sdr_config_default(nullptr); /* no crash */

    esp_rtl_sdr_stream_config_t st;
    esp_rtl_sdr_stream_config_default(&st);
    EXPECT_EQ_U(st.struct_size, sizeof(st));
    EXPECT_EQ_U(st.sample_rate_sps, ESP_RTL_SDR_RATE_960K);
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_OK);

    st.sample_rate_sps = 12345;
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_RTL_SDR_ERR_BAD_RATE);

    st.sample_rate_sps = 0; /* allowed — filled at start */
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_OK);

    st.preset = ESP_RTL_SDR_PRESET_CUSTOM_HZ;
    st.frequency_hz = 1000;
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_RTL_SDR_ERR_BAD_FREQ);

    st.frequency_hz = 147300;
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_OK);

    st.frequency_hz = 100000000;
    st.sample_rate_sps = ESP_RTL_SDR_RATE_2048K;
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_OK);

    st.max_bytes = 3; /* odd */
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_ERR_INVALID_ARG);

    st.max_bytes = 2;
    st.timeout_ms = ESP_RTL_SDR_MAX_TIMEOUT_MS + 1;
    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(&st), ESP_ERR_INVALID_ARG);

    EXPECT_EQ_I(esp_rtl_sdr_stream_config_validate(nullptr), ESP_ERR_INVALID_ARG);
    esp_rtl_sdr_stream_config_default(nullptr);
}

static void test_names(void)
{
    EXPECT_STREQ(esp_rtl_sdr_state_to_name(ESP_RTL_SDR_STATE_UNINSTALLED), "UNINSTALLED");
    EXPECT_STREQ(esp_rtl_sdr_state_to_name(ESP_RTL_SDR_STATE_IDLE), "IDLE");
    EXPECT_STREQ(esp_rtl_sdr_state_to_name(ESP_RTL_SDR_STATE_STREAMING), "STREAMING");
    EXPECT_STREQ(esp_rtl_sdr_state_to_name(ESP_RTL_SDR_STATE_STOPPING), "STOPPING");
    EXPECT_STREQ(esp_rtl_sdr_state_to_name(ESP_RTL_SDR_STATE_FAULT), "FAULT");
    EXPECT_STREQ(esp_rtl_sdr_state_to_name(ESP_RTL_SDR_STATE_STARTING), "STARTING");
    EXPECT_STREQ(esp_rtl_sdr_state_to_name(static_cast<esp_rtl_sdr_state_t>(99)), "UNKNOWN");

    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_OK), "ESP_OK");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_ERR_INVALID_ARG), "ESP_ERR_INVALID_ARG");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_NO_DEVICE), "ESP_RTL_SDR_ERR_NO_DEVICE");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_BAD_RATE), "ESP_RTL_SDR_ERR_BAD_RATE");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_BAD_FREQ), "ESP_RTL_SDR_ERR_BAD_FREQ");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_BUSY), "ESP_RTL_SDR_ERR_BUSY");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_UNSUPPORTED),
                 "ESP_RTL_SDR_ERR_UNSUPPORTED");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_BAD_DEVICE),
                 "ESP_RTL_SDR_ERR_BAD_DEVICE");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_NOT_V4),
                 "ESP_RTL_SDR_ERR_UNSUPPORTED_DEVICE");
    EXPECT_STREQ(esp_rtl_sdr_err_to_name(ESP_RTL_SDR_ERR_UNSUPPORTED_DEVICE),
                 "ESP_RTL_SDR_ERR_UNSUPPORTED_DEVICE");

    /* Never null */
    EXPECT_TRUE(esp_rtl_sdr_err_to_name(static_cast<esp_err_t>(-99999)) != nullptr);
}

static void test_passport_opts(void)
{
    esp_rtl_sdr_passport_opts_t o;
    esp_rtl_sdr_passport_opts_default(&o);
    EXPECT_EQ_U(o.struct_size, sizeof(o));
    EXPECT_EQ_U(o.dwell_ms, ESP_RTL_SDR_PASSPORT_DEFAULT_DWELL_MS);
    EXPECT_EQ_U(o.min_efficiency_pct, 95u);
    EXPECT_TRUE(o.recommended_only);
    EXPECT_EQ_U(o.frequency_hz, 0u);
    EXPECT_TRUE(ESP_RTL_SDR_PASSPORT_MAX_ENTRIES >= 8);
    esp_rtl_sdr_passport_opts_default(nullptr); /* no crash */
}

static void test_delivery_mode_helpers(void)
{
    EXPECT_TRUE(esp_rtl_sdr_delivery_mode_uses_callback_iq(ESP_RTL_SDR_DELIVERY_BOTH));
    EXPECT_TRUE(esp_rtl_sdr_delivery_mode_uses_read(ESP_RTL_SDR_DELIVERY_BOTH));
    EXPECT_TRUE(esp_rtl_sdr_delivery_mode_uses_callback_iq(ESP_RTL_SDR_DELIVERY_CALLBACK));
    EXPECT_TRUE(!esp_rtl_sdr_delivery_mode_uses_read(ESP_RTL_SDR_DELIVERY_CALLBACK));
    EXPECT_TRUE(!esp_rtl_sdr_delivery_mode_uses_callback_iq(ESP_RTL_SDR_DELIVERY_READ));
    EXPECT_TRUE(esp_rtl_sdr_delivery_mode_uses_read(ESP_RTL_SDR_DELIVERY_READ));
}

static void test_usb_identity_constants(void)
{
    EXPECT_EQ_U(ESP_RTL_SDR_USB_VID, 0x0BDAu);
    EXPECT_EQ_U(ESP_RTL_SDR_USB_PID, 0x2838u);
    EXPECT_TRUE(ESP_RTL_SDR_PPM_MIN < 0);
    EXPECT_EQ_I(ESP_RTL_SDR_PPM_MIN, -200);
    EXPECT_EQ_I(ESP_RTL_SDR_PPM_MAX, 200);
    EXPECT_EQ_U(ESP_RTL_SDR_DEFAULT_XFER_BYTES % 512u, 0u);
    EXPECT_TRUE(ESP_RTL_SDR_MIN_XFER_COUNT >= 2);
    EXPECT_TRUE(ESP_RTL_SDR_MAX_XFER_COUNT >= ESP_RTL_SDR_MIN_XFER_COUNT);
}

static void test_error_base_unique(void)
{
    /* Distinct component codes (spot-check) */
    EXPECT_TRUE(ESP_RTL_SDR_ERR_NO_DEVICE != ESP_RTL_SDR_ERR_BUSY);
    EXPECT_TRUE(ESP_RTL_SDR_ERR_BAD_RATE != ESP_RTL_SDR_ERR_BAD_FREQ);
    EXPECT_TRUE(ESP_RTL_SDR_ERR_UNSUPPORTED != ESP_RTL_SDR_ERR_STALE_HANDLE);
    EXPECT_EQ_I(ESP_RTL_SDR_ERR_UNSUPPORTED_DEVICE, ESP_RTL_SDR_ERR_NOT_V4);
}

static void test_metrics_window_health(void)
{
    const uint32_t window_ms = 8000;
    const uint32_t sps = 960000;
    const uint64_t eight_sec_cu8 = (uint64_t)sps * 2ull * (window_ms / 1000u);

    esp_rtl_sdr_metrics_t before;
    esp_rtl_sdr_metrics_t after;
    esp_rtl_sdr_metrics_window_t win;
    esp_rtl_sdr_health_info_t health;
    smoke_soak_scope_t scope;

    /* v0.7.11 6x16k artifact: 507904 pre-soak drops must not fail a clean drain. */
    std::memset(&before, 0, sizeof(before));
    std::memset(&after, 0, sizeof(after));
    before.consumer_drops = 507904;
    before.bytes_total = 400000;
    after.consumer_drops = 507904;
    after.overruns = 0;
    after.bytes_total = before.bytes_total + eight_sec_cu8;

    EXPECT_EQ_I(esp_rtl_sdr_metrics_delta(&before, &after, window_ms, sps, &win), ESP_OK);
    EXPECT_EQ_U(win.delta_consumer_drops, 0u);
    EXPECT_EQ_U(win.delta_overruns, 0u);
    EXPECT_TRUE(win.delta_bytes == eight_sec_cu8);
    EXPECT_EQ_U(win.effective_sps, sps);
    EXPECT_EQ_I(esp_rtl_sdr_health_from_window(&before, &after, window_ms, sps, &health),
                ESP_OK);
    EXPECT_EQ_I((int)health.overall, (int)ESP_RTL_SDR_HEALTH_OK);
    EXPECT_EQ_I((int)health.usb, (int)ESP_RTL_SDR_HEALTH_OK);
    EXPECT_EQ_I((int)health.rf, (int)ESP_RTL_SDR_HEALTH_UNKNOWN);
    EXPECT_EQ_U(health.consumer_drops, 0u);
    EXPECT_STREQ(health.advice, "ok");

    std::memset(&scope, 0, sizeof(scope));
    smoke_soak_scope_from_metrics(&before, &after, window_ms, sps, &scope);
    EXPECT_EQ_U(scope.delta_consumer_drops, 0u);
    EXPECT_EQ_U(scope.scoped_sps, sps);
    EXPECT_EQ_I(scope.eff_pct, 100);
    EXPECT_STREQ(scope.advice, "ok");
    EXPECT_TRUE(scope.pass);

    /* v0.7.11 3x32k artifact: 593920 cumulative drops, zero delta. */
    before.consumer_drops = 593920;
    after.consumer_drops = 593920;
    EXPECT_EQ_I(esp_rtl_sdr_metrics_delta(&before, &after, window_ms, sps, &win), ESP_OK);
    EXPECT_EQ_U(win.delta_consumer_drops, 0u);
    EXPECT_EQ_I(esp_rtl_sdr_health_from_window(&before, &after, window_ms, sps, &health),
                ESP_OK);
    EXPECT_EQ_I((int)health.overall, (int)ESP_RTL_SDR_HEALTH_OK);
    smoke_soak_scope_from_metrics(&before, &after, window_ms, sps, &scope);
    EXPECT_EQ_U(scope.delta_consumer_drops, 0u);
    EXPECT_TRUE(scope.pass);

    /* Genuine scoped drops stay visible. */
    after.consumer_drops = 593920 + 16384;
    EXPECT_EQ_I(esp_rtl_sdr_metrics_delta(&before, &after, window_ms, sps, &win), ESP_OK);
    EXPECT_EQ_U(win.delta_consumer_drops, 16384u);
    EXPECT_EQ_I(esp_rtl_sdr_health_from_window(&before, &after, window_ms, sps, &health),
                ESP_OK);
    EXPECT_EQ_I((int)health.overall, (int)ESP_RTL_SDR_HEALTH_APP_TOO_SLOW);
    EXPECT_EQ_I((int)health.usb, (int)ESP_RTL_SDR_HEALTH_APP_TOO_SLOW);
    EXPECT_STREQ(health.advice, "APP_TOO_SLOW");
    smoke_soak_scope_from_metrics(&before, &after, window_ms, sps, &scope);
    EXPECT_EQ_U(scope.delta_consumer_drops, 16384u);
    EXPECT_STREQ(scope.advice, "APP_TOO_SLOW");
    EXPECT_TRUE(!scope.pass);

    /* Scoped overruns: public health stays OK; soak adapter still fails pass. */
    after.consumer_drops = before.consumer_drops;
    after.overruns = 3;
    EXPECT_EQ_I(esp_rtl_sdr_metrics_delta(&before, &after, window_ms, sps, &win), ESP_OK);
    EXPECT_EQ_U(win.delta_overruns, 3u);
    EXPECT_EQ_I(esp_rtl_sdr_health_from_window(&before, &after, window_ms, sps, &health),
                ESP_OK);
    EXPECT_EQ_U(health.overruns, 3u);
    EXPECT_EQ_I((int)health.overall, (int)ESP_RTL_SDR_HEALTH_OK);
    smoke_soak_scope_from_metrics(&before, &after, window_ms, sps, &scope);
    EXPECT_EQ_U(scope.delta_overruns, 3u);
    EXPECT_TRUE(!scope.pass);

    /* 90% of programmed CU8 in 8 s meets the efficiency bar. */
    after.overruns = 0;
    after.bytes_total = before.bytes_total + (eight_sec_cu8 * 90ull) / 100ull;
    EXPECT_EQ_I(esp_rtl_sdr_health_from_window(&before, &after, window_ms, sps, &health),
                ESP_OK);
    EXPECT_EQ_I((int)health.overall, (int)ESP_RTL_SDR_HEALTH_OK);
    smoke_soak_scope_from_metrics(&before, &after, window_ms, sps, &scope);
    EXPECT_EQ_I(scope.eff_pct, 90);
    EXPECT_STREQ(scope.advice, "ok");
    EXPECT_TRUE(scope.pass);

    /* 89% of programmed CU8 in 8 s is USB_STARVING. */
    after.bytes_total = before.bytes_total + (eight_sec_cu8 * 89ull) / 100ull;
    EXPECT_EQ_I(esp_rtl_sdr_metrics_delta(&before, &after, window_ms, sps, &win), ESP_OK);
    EXPECT_EQ_I(esp_rtl_sdr_health_from_window(&before, &after, window_ms, sps, &health),
                ESP_OK);
    EXPECT_EQ_I((int)health.overall, (int)ESP_RTL_SDR_HEALTH_USB_STARVING);
    EXPECT_STREQ(health.advice, "USB_STARVING");
    smoke_soak_scope_from_metrics(&before, &after, window_ms, sps, &scope);
    EXPECT_EQ_I(scope.eff_pct, 89);
    EXPECT_STREQ(scope.advice, "USB_STARVING");
    EXPECT_TRUE(!scope.pass);

    /* No IQ in the window fails even if advice tokens are unused. */
    after.bytes_total = before.bytes_total;
    smoke_soak_scope_from_metrics(&before, &after, window_ms, sps, &scope);
    EXPECT_TRUE(scope.delta_bytes == 0);
    EXPECT_TRUE(!scope.pass);

    EXPECT_EQ_I(esp_rtl_sdr_metrics_delta(nullptr, &after, window_ms, sps, &win),
                ESP_ERR_INVALID_ARG);
    EXPECT_EQ_I(esp_rtl_sdr_health_from_window(nullptr, &after, window_ms, sps, &health),
                ESP_ERR_INVALID_ARG);
    smoke_soak_scope_from_metrics(nullptr, &after, window_ms, sps, &scope);
    EXPECT_STREQ(scope.advice, "invalid");
    EXPECT_TRUE(!scope.pass);
}

static std::string slurp_repo_file(const char *rel)
{
    std::string here(__FILE__);
    const auto slash = here.find_last_of("/\\");
    const std::string host_dir =
        (slash == std::string::npos) ? std::string(".") : here.substr(0, slash);
    const std::string path = host_dir + "/../../" + rel;
    std::ifstream in(path.c_str());
    if (!in) {
        return std::string();
    }
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

static void test_smoke_urb_image_isolation(void)
{
    const std::string cmake = slurp_repo_file("examples/p4_serial_smoke/CMakeLists.txt");
    EXPECT_TRUE(cmake.find("SDKCONFIG") != std::string::npos);
    EXPECT_TRUE(cmake.find("CMAKE_BINARY_DIR") != std::string::npos);

    const std::string base_defaults =
        slurp_repo_file("examples/p4_serial_smoke/sdkconfig.defaults");
    EXPECT_TRUE(!base_defaults.empty());
    EXPECT_TRUE(base_defaults.find("CONFIG_ESP_RTL_SDR_SMOKE_URB_3X32K") ==
                std::string::npos);

    const std::string overlay =
        slurp_repo_file("examples/p4_serial_smoke/sdkconfig.defaults.urb_3x32k");
    EXPECT_TRUE(overlay.find("CONFIG_ESP_RTL_SDR_SMOKE_URB_3X32K=y") !=
                std::string::npos);

    const std::string readme = slurp_repo_file("examples/p4_serial_smoke/README.md");
    EXPECT_TRUE(readme.find("build-6x16k") != std::string::npos);
    EXPECT_TRUE(readme.find("build-3x32k") != std::string::npos);
    EXPECT_TRUE(readme.find("-D SDKCONFIG=build-6x16k/sdkconfig") != std::string::npos);
    EXPECT_TRUE(readme.find("-D SDKCONFIG=build-3x32k/sdkconfig") != std::string::npos);
    EXPECT_TRUE(readme.find("CONFIG_ESP_RTL_SDR_SMOKE_URB_3X32K") != std::string::npos);
}

static void test_usb_fault_guard_latch_contract(void)
{
    const std::string source = slurp_repo_file("src/esp_rtl_sdr.cpp");
    EXPECT_TRUE(source.find(
        "else if (s_usb_fault_guard.panic_count < kUsbFaultGuardPanicThreshold)") !=
                std::string::npos);
}

int main(void)
{
    std::printf("esp_rtl_sdr host policy tests (%s)\n", esp_rtl_sdr_get_version_string());
    test_version();
    test_capabilities();
    test_measured_agc_tables();
    test_v4_frontend_composition();
    test_callback_reentry_is_task_local();
    test_delivery_mode_helpers();
    test_rate_windows();
    test_recommended_rates();
    test_frequency();
    test_config_validate();
    test_names();
    test_passport_opts();
    test_usb_identity_constants();
    test_error_base_unique();
    test_metrics_window_health();
    test_smoke_urb_image_isolation();
    test_usb_fault_guard_latch_contract();
    std::printf("RESULT passed=%d failed=%d\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
