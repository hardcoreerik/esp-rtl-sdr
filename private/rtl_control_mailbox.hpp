#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <mutex>
#include <type_traits>

namespace rtl_control {
enum class Kind : unsigned { Frequency, Rate, Gain, GainMode, Bias, RtlAgc, Bandwidth, Ppm, Count };
constexpr unsigned count = static_cast<unsigned>(Kind::Count);
constexpr uint32_t bit(Kind k) { return uint32_t{1} << static_cast<unsigned>(k); }
constexpr uint32_t all = (uint32_t{1} << count) - 1;

// Lock must implement lock()/unlock(); target adapter must use a short SMP
// critical section. No USB, callbacks, allocation or waits inside this lock.
// A lifecycle owner must separately quiesce hardware before reopening admission.
template<class Lock, class Counter = uint64_t>
class Mailbox {
    static_assert(std::is_unsigned<Counter>::value, "unsigned identity required");
public:
    struct Request { int64_t value{}; Counter revision{}; };
    struct Batch {
        Counter epoch{}, ticket{};
        uint32_t mask{};
        std::array<Request, count> requests{};
        explicit operator bool() const { return ticket != 0; }
        Request get(Kind k) const {
            const auto i = static_cast<unsigned>(k);
            return i < count && (mask & bit(k)) ? requests[i] : Request{};
        }
    };
    struct View {
        Counter epoch{};
        uint32_t mask{};
        std::array<Request, count> requests{};
        Request latest(Kind k) const {
            const auto i = static_cast<unsigned>(k);
            return epoch && i < count ? requests[i] : Request{};
        }
        Request peek(Kind k) const {
            return (static_cast<unsigned>(k) < count && (mask & bit(k))) ? latest(k) : Request{};
        }
    };
    // Epoch and revisions share a monotonic identity source. Exhaustion fails
    // closed rather than allowing an ABA collision (practically unreachable at 64 bits).
    Counter open() { return open_if([] { return true; }); }
    // The predicate must read only short, nonblocking lifecycle metadata.
    // Publish the epoch under the same lock used for fault invalidation.
    template<class Predicate>
    Counter open_if(Predicate admitted) {
        std::lock_guard<Lock> guard(lock_);
        if (epoch_ != 0 || !admitted()) return 0;
        epoch_ = next();
        return epoch_;
    }
    void close() {
        std::lock_guard<Lock> guard(lock_);
        invalidate();
    }
    Counter epoch() {
        std::lock_guard<Lock> guard(lock_);
        return epoch_;
    }
    Counter publish(Counter epoch, Kind k, int64_t value, uint32_t cancel = 0) {
        std::lock_guard<Lock> guard(lock_);
        const auto i = static_cast<unsigned>(k);
        if (!epoch || epoch != epoch_ || i >= count) return 0;
        const auto revision = next();
        if (!revision) return 0;
        // Cross-control supersession must be an explicit producer policy.
        pending_ &= ~(cancel & all);
        requests_[i] = {value, revision};
        pending_ |= bit(k);
        return revision;
    }
    View view() {
        std::lock_guard<Lock> guard(lock_);
        return {epoch_, pending_, requests_};
    }
    bool current(const Batch& batch) {
        std::lock_guard<Lock> guard(lock_);
        return batch.ticket && batch.epoch == epoch_ && batch.ticket == active_;
    }
    uint32_t pending() {
        std::lock_guard<Lock> guard(lock_);
        return pending_;
    }
    Request peek(Kind k) {
        std::lock_guard<Lock> guard(lock_);
        const auto i = static_cast<unsigned>(k);
        return i < count && (pending_ & bit(k)) ? requests_[i] : Request{};
    }
    // Last accepted value, including terminal or superseded requests, within
    // this admission epoch. Intended for requested-value getters, not readback.
    Request latest(Kind k) {
        std::lock_guard<Lock> guard(lock_);
        const auto i = static_cast<unsigned>(k);
        return epoch_ && i < count ? requests_[i] : Request{};
    }
    // Check priority and capture under the same lock: a sideband worker must
    // not snapshot controls for a future RF route while a retune is pending.
    Batch begin(uint32_t mask = all, Counter expected_epoch = 0, uint32_t blocked = 0) {
        std::lock_guard<Lock> guard(lock_);
        mask &= pending_;
        if (!epoch_ || (expected_epoch && expected_epoch != epoch_) || active_ || !mask || (pending_ & blocked)) return {};
        const auto ticket = next();
        if (!ticket) return {};
        active_ = ticket;
        active_mask_ = mask;
        active_requests_ = requests_;
        return {epoch_, ticket, mask, active_requests_};
    }
    // consumed includes terminal success OR terminal failure. Unconsumed
    // requests remain pending for retry, unless superseded by a newer request.
    // A finish does not itself certify hardware configuration or resume IQ.
    bool finish(const Batch& batch, uint32_t consumed) {
        std::lock_guard<Lock> guard(lock_);
        if (!batch.ticket || batch.epoch != epoch_ || batch.ticket != active_) return false;
        consumed &= active_mask_;
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t mask = uint32_t{1} << i;
            if ((consumed & pending_ & mask) && requests_[i].revision == active_requests_[i].revision)
                pending_ &= ~mask;
        }
        active_ = 0;
        active_mask_ = 0;
        return true;
    }
private:
    void invalidate() {
        epoch_ = active_ = 0; pending_ = active_mask_ = 0;
        requests_ = {};
    }
    Counter next() {
        if (serial_ == std::numeric_limits<Counter>::max()) { invalidate(); return 0; }
        return ++serial_;
    }
    Lock lock_{};
    Counter serial_{}, epoch_{}, active_{};
    uint32_t pending_{}, active_mask_{};
    std::array<Request, count> requests_{}, active_requests_{};
};
} // namespace rtl_control
