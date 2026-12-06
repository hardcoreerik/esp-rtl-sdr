#include "rtl_control_mailbox.hpp"
#include "rtl_control_idf_lock.hpp"
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <atomic>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x); std::abort(); } } while (0)
using namespace rtl_control;
using Box = Mailbox<IdfLock>;
constexpr auto F=Kind::Frequency, R=Kind::Rate, G=Kind::Gain;
constexpr auto mask=bit(F)|bit(R);
int main() {
    Box b;
    auto epoch=b.open(); CHECK(epoch);
    CHECK(b.publish(epoch,F,100)); CHECK(b.publish(epoch,R,960000));
    CHECK(b.publish(epoch,F,200)); // arrived during natural drain
    auto s=b.begin(mask,epoch);
    CHECK(s.get(F).value==200 && s.get(R).value==960000 && !s.get(G).revision);
    CHECK(b.publish(epoch,F,200)); // equal-valued successor during execution
    CHECK(b.publish(epoch,R,240000));
    CHECK(b.finish(s,mask)); // terminal failure or success of old request
    CHECK(b.pending()==mask && b.peek(F).value==200 && b.peek(R).value==240000);
    auto next=b.begin(mask,epoch); CHECK(next.get(F).revision!=s.get(F).revision);
    CHECK(b.finish(next,0)); // timeout retry preserves both
    CHECK(b.pending()==mask);
    auto stale=b.begin(mask,epoch); b.close();
    CHECK(!b.peek(F).revision && !b.publish(epoch,F,300));
    auto fresh=b.open(); CHECK(fresh!=epoch && b.publish(fresh,F,400));
    CHECK(!b.begin(mask,epoch) && !b.finish(stale,mask));
    CHECK(b.peek(F).value==400);
    CHECK(b.finish(b.begin(mask,fresh),mask));
    CHECK(!b.pending() && !b.peek(F).revision);
    std::atomic<bool> done{false};
    std::thread producer([&]{ for(int i=1;i<=20000;++i) CHECK(b.publish(fresh,F,i)); done=true; });
    int64_t last=0;
    while (!done || b.pending()) { auto batch=b.begin(mask,fresh); if (!batch) { std::this_thread::yield(); continue; } CHECK(batch.get(F).value>last); last=batch.get(F).value; CHECK(b.finish(batch,mask)); }
    producer.join(); CHECK(last==20000);
    std::puts("retune mailbox: post-drain snapshot, equal-value revision, rate/frequency overlap, retry, stale epoch, concurrent publication PASS");
}
