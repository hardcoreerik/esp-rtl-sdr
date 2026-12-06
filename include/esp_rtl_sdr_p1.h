#pragma once
#include "esp_rtl_sdr.h"
#include "esp_rtl_sdr_ep0_trace.h"
#ifdef __cplusplus
extern "C" {
#endif
// Experimental benchmark interface; requires CONFIG_ESP_RTL_SDR_P1.
typedef struct {
    uint64_t attempts;
    uint32_t kept, programs, submissions, waits, plan_hits, plans_bytes, handle_bytes;
    uint32_t sequence, completed, result;
    int64_t waiter_us;
} rtl_p1_stats_t;
esp_err_t rtl_p1_configure(esp_rtl_sdr_handle_t h,bool engine,bool trace);
esp_err_t rtl_p1_prepare(esp_rtl_sdr_handle_t h,unsigned slot,uint32_t rf_hz);
esp_err_t rtl_p1_execute(esp_rtl_sdr_handle_t h,unsigned slot);
esp_err_t rtl_p1_stats(esp_rtl_sdr_handle_t h,rtl_p1_stats_t *out,bool clear);
esp_err_t rtl_p1_trace(esp_rtl_sdr_handle_t h,uint64_t ordinal,rtl_ep0_trace_t *out);
#ifdef __cplusplus
}
#endif
