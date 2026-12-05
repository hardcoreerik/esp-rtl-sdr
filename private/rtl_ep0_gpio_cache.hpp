#pragma once
#include <cstdint>

namespace rtl_ep0 {
// Experimental shadow of one complete V4L GPIO triplet, never a readback.
// All accesses in the firmware are under ctrl_mutex.
class V4LGpioCache {
    const void *device_ = nullptr;
    uint8_t gpd_ = 0, gpoe_ = 0, gpo_ = 0;
public:
    void invalidate() { device_ = nullptr; }
    bool matches(const void *device, uint8_t gpd, uint8_t gpoe, uint8_t gpo) const {
        return device && device_ == device && gpd_ == gpd && gpoe_ == gpoe && gpo_ == gpo;
    }
    void remember(const void *device, uint8_t gpd, uint8_t gpoe, uint8_t gpo) {
        device_=device; gpd_=gpd; gpoe_=gpoe; gpo_=gpo;
    }
};

// Only the explicitly identified V4L retune traffic is allowed to preserve
// the GPIO shadow. Any other request, including another GPIO write, clears it.
inline bool keeps_v4l_gpio(uint8_t bm, uint8_t request, uint16_t value,
                           uint16_t index, const uint8_t *data, uint16_t len) {
    if (request != 0) return false;
    if (value == 0x0034 && ((bm == 0x40 && index == 0x0610) ||
                            (bm == 0xc0 && index == 0x0600))) return true;
    if (value == 0x0120 && bm == 0x40 && index == 0x0011 &&
        len == 1 && data && data[0] == 0x18) return true;
    if (value == 0x0120 && bm == 0xc0 && index == 0x000a && len == 1) return true;
    return value == 0x2148 && bm == 0x40 && index == 0x0110 &&
           len == 2 && data && ((data[0] == 0x10 && data[1] == 0x02) ||
                                (data[0] == 0 && data[1] == 0));
}
}
