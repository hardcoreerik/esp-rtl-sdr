#include "rtl_control_mailbox.hpp"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <mutex>
#include <random>
#include <thread>
#include <cstdlib>

// Keep checks active in release builds.
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)
using namespace rtl_control;
using Box = Mailbox<std::mutex>;
constexpr auto F = Kind::Frequency;
constexpr auto R = Kind::Rate;
constexpr auto G = Kind::Gain;
constexpr auto M = Kind::GainMode;
constexpr auto B = Kind::Bias;
constexpr auto A = Kind::RtlAgc;
constexpr auto W = Kind::Bandwidth;
static void deterministic() {
    Box b;
    CHECK(!b.publish(0,F,1));
    const auto e = b.open(); CHECK(e && !b.open());
    const auto a = b.publish(e,F,100); CHECK(a);
    auto before = b.publish(e,F,101); CHECK(before != a);
    auto first = b.begin(); CHECK(first && first.requests[0].revision == before);
    CHECK(!b.begin());
    auto same = b.publish(e,F,101); CHECK(same != before);
    CHECK(b.finish(first,all)); CHECK(b.pending() == bit(F));
    auto second = b.begin(); CHECK(second.requests[0].revision == same);
    CHECK(!b.finish(first,all));
    CHECK(b.publish(e,R,960000)); CHECK(b.finish(second,0)); // retry
    auto mixed = b.begin(); CHECK(mixed.mask == (bit(F)|bit(R)));
    CHECK(b.publish(e,W,240000)); CHECK(b.finish(mixed,all)); CHECK(b.pending() == bit(W));
    CHECK(b.publish(e,G,200)); CHECK(b.publish(e,M,1,bit(G)));
    CHECK(!(b.pending() & bit(G))); CHECK(b.publish(e,G,250,bit(M)));
    CHECK(!(b.pending() & bit(M)));
    CHECK(b.publish(e,B,1)); CHECK(b.publish(e,A,1));
    auto stale = b.begin(); CHECK(stale.mask == (bit(W)|bit(G)|bit(B)|bit(A)));
    b.close(); CHECK(!b.pending()); CHECK(!b.publish(e,F,111));
    auto e2 = b.open(); CHECK(e2 && e2 != e); CHECK(b.publish(e2,F,222));
    CHECK(!b.finish(stale,all)); CHECK(b.pending() == bit(F));
    Mailbox<std::mutex,uint8_t> tiny;
    auto te = tiny.open(); CHECK(te);
    for (unsigned i=0;i<254;++i) CHECK(tiny.publish(te,F,i));
    CHECK(!tiny.publish(te,F,0)); CHECK(!tiny.epoch()); CHECK(!tiny.open()); CHECK(!tiny.pending());
}
static void randomized() {
    constexpr unsigned seed = 0x504f2026, n = 100000;
    std::mt19937 rng(seed); Box b; auto e = b.open();
    std::array<uint64_t,count> model{}; Box::Batch active{};
    for (unsigned op=0;op<n;++op) {
        const unsigned i=rng()%count; const auto k=static_cast<Kind>(i);
        switch(rng()%6) {
        case 0: case 1: case 2: model[i]=b.publish(e,k,rng()%5); CHECK(model[i]); break;
        case 3: if (!active) {
            active=b.begin(); uint32_t expected=0;
            for(unsigned j=0;j<count;++j) if(model[j]) { expected|=uint32_t{1}<<j; CHECK(active.requests[j].revision==model[j]); }
            CHECK(active.mask==expected);
        } else CHECK(!b.begin()); break;
        case 4: if(active) {
            const uint32_t consumed=rng()&all;
            for(unsigned j=0;j<count;++j) if ((active.mask & consumed & (uint32_t{1}<<j)) && model[j]==active.requests[j].revision) model[j]=0;
            CHECK(b.finish(active,consumed)); CHECK(!b.finish(active,consumed)); active={};
        } break;
        case 5: { auto old=active; auto old_epoch=e; b.close(); model={}; active={}; e=b.open(); CHECK(e && e!=old_epoch); CHECK(!b.publish(old_epoch,F,0)); CHECK(!b.finish(old,all)); break; }
        }
        uint32_t expected=0; for(unsigned j=0;j<count;++j) if(model[j]) expected|=uint32_t{1}<<j;
        CHECK(b.pending()==expected);
    }
    std::printf("seed=0x%08x simulated_operations=%u invariant_violations=0\n",seed,n);
}
static void concurrent() {
    Box b; auto e=b.open(); std::atomic<unsigned> done{0};
    auto producer=[&](Kind k) { for(int i=1;i<=20000;++i) CHECK(b.publish(e,k,i)); ++done; };
    std::thread p(producer,F), q(producer,R);
    int64_t last_f=0,last_r=0;
    while(done.load()!=2 || b.pending()) {
        auto s=b.begin(); if(!s) { std::this_thread::yield(); continue; }
        if(s.mask&bit(F)) { CHECK(s.requests[0].value>last_f); last_f=s.requests[0].value; }
        if(s.mask&bit(R)) { CHECK(s.requests[1].value>last_r); last_r=s.requests[1].value; }
        CHECK(b.finish(s,all));
    }
    p.join(); q.join(); CHECK(last_f==20000 && last_r==20000);
    std::puts("concurrent_publications=40000 final_values_preserved=2");
}
int main() {
    deterministic(); randomized(); concurrent();
    std::printf("mailbox_host_bytes=%zu deterministic=PASS\n",sizeof(Box));
}
