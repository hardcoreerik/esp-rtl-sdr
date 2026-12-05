#pragma once

// All methods require the same short attachment identity critical section.
// No USB calls, waits, or logging inside that section. Pointer identity
// is only meaningful for a retained SDK open; never dereference here.
namespace rtl_probe {
template<class Handle> struct Attachment {
    Handle active{}, temporary{};
    bool opening=false, early_gone=false, temporary_gone=false;
    bool begin() {
        if (opening || temporary) return false;
        opening=true; early_gone=false; temporary_gone=false;
        return true;
    }
    void opened(Handle h) {
        temporary=h;
        temporary_gone=bool(h) && early_gone;
        opening=false; early_gone=false;
    }
    // Return true only for the active attachment. Unknown event during
    // open conservatively invalidates the probe before its pointer is known.
    bool gone(Handle h) {
        if (!h) return false;
        if (h==active) return true;
        if (h==temporary) temporary_gone=true;
        else if (opening) early_gone=true;
        return false;
    }
    bool usable(Handle h) const {
        return h && temporary==h && !temporary_gone;
    }
    bool promote(Handle h) {
        if (active || !usable(h)) return false;
        active=h; temporary={}; temporary_gone=false;
        return true;
    }
    void end_temporary() { temporary={}; temporary_gone=false; opening=false; early_gone=false; }
    void closed_active() { active={}; }
};
}
