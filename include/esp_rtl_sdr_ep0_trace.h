#pragma once
#include <stdint.h>

/* Monotonic ESP timer microseconds. Zero means the event was not observed. */
typedef struct {
    int64_t prepare, submit, submitted, callback, retire, dispatch;
    uint32_t sequence;
    int32_t result, usb_status;
    uint16_t value, index, length, operation;
    uint8_t type, request, attempt, payload[8];
} rtl_ep0_trace_t;
