#pragma once
#include <atomic>
#include <cstdint>
#include "esp_rtl_sdr.h"

namespace rtl_progress {
// Millisecond timestamps are modulo 2^32; all watchdog intervals are much
// shorter than half that range. A separate count denotes observed activity.
struct Stamp {
    std::atomic<uint32_t> ms{0}, count{0};
    void reset(uint32_t now) { ms=now; count=0; }
    void mark(uint32_t now) {
        ms.store(now,std::memory_order_release);
        count.fetch_add(1,std::memory_order_release);
    }
    uint32_t age(uint32_t now,uint32_t anchor) const {
        const uint32_t since_arm=now-anchor;
        const uint32_t since_mark=now-ms.load(std::memory_order_acquire);
        // A concurrently newer timestamp may be a few ticks ahead of now.
        if (since_mark > 0x7fffffffu) return 0;
        return since_mark<since_arm?since_mark:since_arm;
    }
};
struct Tracker {
    Stamp submit,completion,iq,pull,callback,successful_completion;
    std::atomic<uint32_t> failed_completion{0},canceled_completion{0},timeout_completion{0},failed_submit{0},retirement{0};
    std::atomic<uint32_t> recovery_resume{0},recovery_failure{0};
    std::atomic<esp_rtl_sdr_transport_fault_t> transport_fault{ESP_RTL_SDR_TRANSPORT_FAULT_NONE};
    std::atomic<esp_err_t> transport_error{ESP_OK};
    void note_fault(esp_rtl_sdr_transport_fault_t why, esp_err_t error) {
        transport_error.store(error,std::memory_order_relaxed);
        transport_fault.store(why,std::memory_order_release);
    }
    std::atomic<uint32_t> arm_ms{0},budget_ms{0},last_poll_ms{0};
    std::atomic<esp_rtl_sdr_progress_state_t> status{ESP_RTL_SDR_PROGRESS_IDLE};
    std::atomic<esp_rtl_sdr_progress_fault_t> fault{ESP_RTL_SDR_PROGRESS_FAULT_NONE};
    void reset(uint32_t now) {
        submit.reset(now);completion.reset(now);iq.reset(now);pull.reset(now);callback.reset(now);
        successful_completion.reset(now);
        failed_completion=0;canceled_completion=0;timeout_completion=0;failed_submit=0;retirement=0;
        recovery_resume=0;recovery_failure=0;note_fault(ESP_RTL_SDR_TRANSPORT_FAULT_NONE,ESP_OK);
        arm_ms=now;budget_ms=0;last_poll_ms=now;status=ESP_RTL_SDR_PROGRESS_IDLE;
        fault=ESP_RTL_SDR_PROGRESS_FAULT_NONE;
    }
    void arm(uint32_t now){arm_ms.store(now,std::memory_order_release);}
};
// Conservative four full pools plus 500 ms scheduling allowance, 2 s floor.
// 64-bit intermediate prevents overflow for large supported transfer pools.
inline uint32_t budget(uint32_t bytes,uint32_t count,uint32_t rate){
    if (!rate||!bytes||!count) return 0;
    const uint64_t denominator=uint64_t(rate)*2;
    const uint64_t duration=(uint64_t(bytes)*count*4000+denominator-1)/denominator+500;
    return duration<2000?2000u:duration>0x3fffffffu?0x3fffffffu:static_cast<uint32_t>(duration);
}
inline esp_rtl_sdr_progress_fault_t fault_for(uint32_t limit,uint32_t completion_age,uint32_t iq_age,uint32_t live){
    if(!limit) return ESP_RTL_SDR_PROGRESS_FAULT_NONE;
    if(!live) return ESP_RTL_SDR_PROGRESS_FAULT_NO_URBS;
    if(completion_age>=limit) return ESP_RTL_SDR_PROGRESS_FAULT_NO_COMPLETION;
    if(iq_age>=limit) return ESP_RTL_SDR_PROGRESS_FAULT_NO_IQ;
    return ESP_RTL_SDR_PROGRESS_FAULT_NONE;
}
}
