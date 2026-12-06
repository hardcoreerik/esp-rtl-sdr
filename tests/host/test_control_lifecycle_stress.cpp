#include "rtl_control_mailbox.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); std::abort(); } } while (0)
using namespace rtl_control;
using Box = Mailbox<std::mutex>;
constexpr auto F = Kind::Frequency, R = Kind::Rate, G = Kind::Gain, M = Kind::GainMode;
constexpr auto B = Kind::Bias, A = Kind::RtlAgc, W = Kind::Bandwidth;
constexpr uint32_t retune_mask = bit(F) | bit(R);

static void lifecycle() {
    Box b;
    std::atomic<bool> live{true};
    auto e = b.open_if([&] { return live.load(); });
    CHECK(e && b.publish(e, F, 100));
    auto old = b.begin(); CHECK(b.current(old));
    // Fault/detach has made its observation before startup could reopen.
    live = false; b.close();
    CHECK(!b.current(old) && !b.finish(old, all) && !b.publish(e, F, 101));
    CHECK(!b.open_if([&] { return live.load(); }));
    CHECK(!b.view().epoch && !b.view().mask && !b.view().latest(F).revision);
    live = true;
    auto fresh = b.open_if([&] { return live.load(); });
    CHECK(fresh && fresh != e && b.publish(fresh, F, 100));
    CHECK(!b.finish(old, all) && !b.begin(all, e));
    auto view = b.view(); CHECK(view.epoch == fresh && view.peek(F).value == 100);
    auto next = b.begin(); CHECK(b.current(next));
    CHECK(b.finish(next, all) && !b.current(next));
    CHECK(!b.view().peek(F).revision && b.view().latest(F).revision);
    // Compound view remains coherent when a later request supersedes it.
    CHECK(b.publish(fresh, G, 100, bit(M)));
    auto captured = b.view();
    CHECK(b.publish(fresh, M, 1, bit(G)));
    CHECK(captured.peek(G).value == 100 && !captured.peek(M).revision);
    CHECK(!b.view().peek(G).revision && b.view().peek(M).value == 1);
    CHECK(b.publish(fresh, R, 960000));
    CHECK(!b.begin(all & ~retune_mask, fresh, retune_mask));
    CHECK(b.finish(b.begin(retune_mask, fresh), retune_mask));
    CHECK(b.begin(all & ~retune_mask, fresh, retune_mask));
    std::puts("lifecycle admission, stale ownership, coherent view, priority: PASS");
}

static void stress(uint32_t seed) {
    constexpr uint32_t operations = 1000000;
    std::mt19937 rng(seed);
    Box b;
    uint64_t epoch = b.open(), previous_epoch = 0;
    Box::Batch active{}, stale{};
    std::array<Box::Request, count> latest{};
    uint32_t pending = 0, transitions = 0, publications = 0, batches = 0;
    for (uint32_t op = 0; op < operations; ++op) {
        const auto k = static_cast<Kind>(rng() % count);
        const auto i = static_cast<unsigned>(k);
        const auto choice = rng() % 64;
        if (choice < 32) {
            const int64_t value = rng() % 17; // deliberately repeat identical values
            const uint32_t cancel = k == G ? bit(M) : k == M ? bit(G) : 0;
            const auto revision = b.publish(epoch, k, value, cancel);
            CHECK(revision && revision > latest[i].revision);
            latest[i] = {value, revision};
            pending = (pending & ~cancel) | bit(k);
            ++publications;
        } else if (choice < 45) {
            const uint32_t requested = rng() & all, blocked = (rng() % 2) ? retune_mask : 0;
            const auto batch = b.begin(requested, epoch, blocked);
            const uint32_t want = active || (pending & blocked) ? 0 : pending & requested;
            CHECK(batch.mask == want && static_cast<bool>(batch) == (want != 0));
            if (batch) {
                active = batch; ++batches;
                for (unsigned j = 0; j < count; ++j) if (want & (uint32_t{1} << j)) {
                    const auto req = active.get(static_cast<Kind>(j));
                    CHECK(req.value == latest[j].value && req.revision == latest[j].revision);
                }
            }
        } else if (choice < 58) {
            if (active) {
                const uint32_t consumed = rng() & all;
                CHECK(b.current(active) && b.finish(active, consumed));
                for (unsigned j = 0; j < count; ++j) {
                    const auto m = uint32_t{1} << j;
                    if ((active.mask & pending & consumed & m) && latest[j].revision == active.requests[j].revision) pending &= ~m;
                }
                stale = active; active = {};
                CHECK(!b.current(stale) && !b.finish(stale, all));
            }
        } else if (choice < 61) {
            previous_epoch = epoch; if (active) stale = active;
            b.close(); pending = 0; latest = {}; active = {};
            CHECK(!b.open_if([] { return false; }));
            CHECK(!b.publish(previous_epoch, k, 1));
            epoch = b.open_if([] { return true; }); CHECK(epoch && epoch != previous_epoch);
            ++transitions;
        } else {
            CHECK(!b.current(stale) && !b.finish(stale, all));
            if (previous_epoch) CHECK(!b.publish(previous_epoch, k, 1) && !b.begin(all, previous_epoch));
        }
        const auto v = b.view();
        CHECK(v.epoch == epoch && v.mask == pending && b.current(active) == static_cast<bool>(active));
        for (unsigned j = 0; j < count; ++j) {
            const auto kind = static_cast<Kind>(j);
            const auto accepted = v.latest(kind), queued = v.peek(kind);
            CHECK(accepted.revision == latest[j].revision && accepted.value == latest[j].value);
            CHECK(queued.revision == ((pending & bit(kind)) ? latest[j].revision : 0));
        }
    }
    CHECK(transitions >= 10000);
    std::printf("seed=0x%08x operations=%u publications=%u batches=%u lifecycle_transitions=%u invariant_violations=0\n", seed, operations, publications, batches, transitions);
}

static void concurrent() {
    Box b; const auto epoch = b.open();
    constexpr unsigned per_producer = 20000, producers = count;
    const std::array<Kind, producers> kinds{F, R, G, M, B, A, W, Kind::Ppm};
    std::atomic<unsigned> done{0};
    std::array<std::thread, producers> workers;
    for (unsigned i = 0; i < producers; ++i) workers[i] = std::thread([&, i] {
        for (unsigned v = 1; v <= per_producer; ++v) CHECK(b.publish(epoch, kinds[i], v));
        ++done;
    });
    std::array<int64_t, count> last{};
    while (done.load() != producers || b.pending()) {
        auto batch = b.begin();
        if (!batch) { std::this_thread::yield(); continue; }
        CHECK(b.current(batch));
        for (auto k : kinds) if (batch.mask & bit(k)) {
            auto &v = last.at(static_cast<unsigned>(k));
            CHECK(batch.get(k).value > v); v = batch.get(k).value;
        }
        CHECK(b.finish(batch, all));
    }
    for (auto &worker : workers) worker.join();
    for (auto k : kinds) CHECK(last.at(static_cast<unsigned>(k)) == per_producer);
    std::printf("concurrent_publications=%u final_values_preserved=%u mailbox_host_bytes=%zu\n", producers * per_producer, producers, sizeof(Box));
}
int main() {
    lifecycle();
    for (uint32_t seed : {0x504f2027u, 0x504f2028u, 0x504f2029u}) stress(seed);
    concurrent();
}
