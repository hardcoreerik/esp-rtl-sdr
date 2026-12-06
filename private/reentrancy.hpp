#pragma once

#include <cstdint>

/**
 * True only when *this caller* is inside the handle's event callback.
 * A handle-wide depth counter is not enough: the delivery task can be in
 * emit() while an application task calls set_tuner_gain_mode().
 */
inline bool esp_rtl_sdr_caller_is_event_callback(uint32_t callback_depth,
                                                 const void *callback_task,
                                                 const void *self_task)
{
    return callback_depth > 0 && callback_task != nullptr && self_task != nullptr &&
           callback_task == self_task;
}

// Intrusive callback frames live on their invoking task's stack. The caller
// protects every operation with the same short SMP critical section.
// Never hold that critical section across user code.
struct RtlCallbackRegistry {
    struct Frame { const void *task; Frame *next = nullptr; };
    Frame *head = nullptr;
    bool contains(const void *task) const {
        for (auto *f = head; f; f = f->next) if (task && f->task == task) return true;
        return false;
    }
    bool empty() const { return head == nullptr; }
    void enter(Frame &f) { f.next = head; head = &f; }
    void leave(Frame &f) {
        Frame **p = &head;
        while (*p && *p != &f) p = &(*p)->next;
        if (*p) *p = f.next;
    }
};
