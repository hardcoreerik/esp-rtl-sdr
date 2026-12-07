#pragma once
#include "../include/esp_rtl_sdr_ep0_trace.h"
#include <cstddef>

namespace rtl_ep0 {
template<std::size_t Capacity> struct Trace {
    rtl_ep0_trace_t rows[Capacity]{};
    uint64_t total{};
    std::size_t size() const { return total < Capacity ? static_cast<std::size_t>(total) : Capacity; }
    const rtl_ep0_trace_t &at(std::size_t i) const { return rows[(total-size()+i)%Capacity]; }
    void append(const rtl_ep0_trace_t &row) { rows[total++%Capacity]=row; }
    void clear() { total=0; }
};
}
