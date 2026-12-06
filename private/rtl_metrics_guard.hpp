#pragma once

// Lock must provide lock()/unlock(). Target adapter uses a short SMP
// critical section; host fixtures use a mutex. No USB, queues, callbacks,
// sample copies, waits or logging while held.
template<class Lock> class RtlMetricsGuard {
    Lock &lock_;
public:
    explicit RtlMetricsGuard(Lock &lock):lock_(lock){lock_.lock();}
    ~RtlMetricsGuard(){lock_.unlock();}
    RtlMetricsGuard(const RtlMetricsGuard&)=delete;
    RtlMetricsGuard& operator=(const RtlMetricsGuard&)=delete;
};
