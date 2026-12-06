#pragma once
#include "rtl_control.hpp"
#include "rtl_usb_guard.hpp"

namespace rtl_ep0 {
// Only capture-derived vendor records, with an optional one-byte read predicate.
struct Operation {
    RtlControlRecord record{};
    uint8_t mask{}, expected{};
};
struct Program {
    static constexpr unsigned capacity = 24;
    Operation ops[capacity]{};
    unsigned count{};
    bool append(const RtlControlRecord &r, uint8_t mask=0, uint8_t expected=0) {
        if (count>=capacity || r.length>sizeof(r.data) ||
            (r.request_type!=0x40 && r.request_type!=0xc0) ||
            (mask && (!rtl_usb::is_in(r.request_type) || !r.length)) || (expected & ~mask)) return false;
        ops[count++]={r,mask,expected};
        return true;
    }
};
enum class Result { Running, Success, Invalid, Stale, Deadline, Timeout, Submit, Usb, Stall, Verify };
enum class Action { Wait, Submit, Finish };
enum class Completion { Ok, Stall, Failed };

// One dispatcher owns the cursor. Transport retirement is tracked separately.
struct Cursor {
    Result result=Result::Invalid;
    unsigned count{}, index{}, attempt{};
    bool pending{};
    int64_t deadline{}, due{}, transfer_deadline{};
    bool start(const Program &p, int64_t end) {
        *this={};
        if (!p.count || p.count>Program::capacity || end<=0) return false;
        count=p.count; deadline=end; result=Result::Running;
        return true;
    }
    Action next(int64_t now, bool identity_current) {
        if (result==Result::Running) {
            if (!identity_current) result=Result::Stale;
            else if (now>=deadline) result=Result::Deadline;
            else if (pending && now>=transfer_deadline) result=Result::Timeout;
        }
        if (result==Result::Stall && identity_current && now<due && now<deadline) return Action::Wait;
        if (result!=Result::Running) return Action::Finish;
        return pending || now<due ? Action::Wait : Action::Submit;
    }
    void submitted(int64_t now, int64_t timeout) {
        ++attempt; pending=true; transfer_deadline=now+timeout;
    }
    void completed(const Program &p,int64_t now,Completion status,const uint8_t *data,unsigned bytes) {
        if (!pending || result!=Result::Running) return;
        pending=false;
        if (status==Completion::Stall) {
            due=now+(attempt==1 ? 25000 : 50000);
            if (attempt>=3) result=Result::Stall;
            return;
        }
        if (status!=Completion::Ok) { result=Result::Usb; return; }
        const auto &op=p.ops[index];
        if (op.mask && (!bytes || !data || (data[0]&op.mask)!=op.expected)) {
            result=Result::Verify; return;
        }
        attempt=0;
        if (++index==count) result=Result::Success;
    }
};
}
