#pragma once
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace rtl_control {
// Task-context metadata only. No USB operations, logging, allocation,
// semaphore waits or user callbacks while held. Never acquire API lock here.
class IdfLock {
public:
    void lock() { portENTER_CRITICAL(&mux_); }
    void unlock() { portEXIT_CRITICAL(&mux_); }
private:
    portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
};
} // namespace rtl_control
