#include "../../private/rtl_ep0_program.hpp"
#include <cassert>
#include <cstdio>

int main() {
    rtl_ep0::Program p{};
    RtlControlRecord write{0x34,0x610,0x40,2,{0x10,0x24}};
    RtlControlRecord read{0x34,0x600,0xc0,1,{}};
    assert(p.append(write) && p.append(read, 0x40, 0x40));
    rtl_ep0::Cursor c{};
    assert(c.start(p, 1000));
    assert(c.next(1,true)==rtl_ep0::Action::Submit);
    c.submitted(1,200);
    c.completed(p,2,rtl_ep0::Completion::Ok,nullptr,0);
    assert(c.index==1 && c.next(3,true)==rtl_ep0::Action::Submit);
    uint8_t data=0x40;
    c.submitted(3,200);
    c.completed(p,4,rtl_ep0::Completion::Ok,&data,1);
    assert(c.result==rtl_ep0::Result::Success && c.index==2);
    // Inject one failure at every cursor position; a late callback cannot advance it.
    for(unsigned i=0;i<p.count;++i) {
        c.start(p,1000);
        for(unsigned k=0;k<=i;++k) {
            c.submitted(1,100);
            c.completed(p,2,k==i ? rtl_ep0::Completion::Failed : rtl_ep0::Completion::Ok,nullptr,0);
        }
        c.completed(p,3,rtl_ep0::Completion::Ok,&data,1);
        assert(c.index==i && c.result==rtl_ep0::Result::Usb);
    }
    c.start(p,1000); c.submitted(2,100);
    assert(c.next(102,true)==rtl_ep0::Action::Finish && c.result==rtl_ep0::Result::Timeout);
    c.completed(p,103,rtl_ep0::Completion::Ok,nullptr,0); assert(c.index==0);
    c.start(p,1000); assert(c.next(1,false)==rtl_ep0::Action::Finish && c.result==rtl_ep0::Result::Stale);
    c.start(p,1000); assert(c.next(1000,true)==rtl_ep0::Action::Finish && c.result==rtl_ep0::Result::Deadline);
    c.start(p,1000000);
    int64_t t=1;
    for(int retry=0;retry<3;++retry) {
        assert(c.next(t,true)==rtl_ep0::Action::Submit);
        c.submitted(t,100);
        c.completed(p,t+1,rtl_ep0::Completion::Stall,nullptr,0);
        t+=1+(retry==0 ? 25000 : 50000);
        if(retry<2) assert(c.next(t-1,true)==rtl_ep0::Action::Wait);
    }
    assert(c.result==rtl_ep0::Result::Stall && !c.index);
    c.start(p,1000); c.submitted(1,100); c.completed(p,2,rtl_ep0::Completion::Ok,nullptr,0);
    c.submitted(3,100); c.completed(p,4,rtl_ep0::Completion::Ok,nullptr,0);
    assert(c.result==rtl_ep0::Result::Verify && c.index==1);
    assert(!p.append(write,1,1));
    for(unsigned i=p.count;i<p.capacity;++i) assert(p.append(write));
    assert(!p.append(read));
    printf("program=%zu cursor=%zu record=%zu bytes\n",sizeof(p),sizeof(c),sizeof(write));
}
