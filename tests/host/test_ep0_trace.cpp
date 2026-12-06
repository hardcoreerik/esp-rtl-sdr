#include "../../private/rtl_ep0_trace.hpp"
#include <cassert>
int main() {
    rtl_ep0::Trace<2> ring{};
    rtl_ep0_trace_t row{};
    for (unsigned i=1; i<=3; ++i) {
        row.sequence=i;
        ring.append(row);
    }
    assert(ring.total==3 && ring.size()==2);
    assert(ring.at(0).sequence==2 && ring.at(1).sequence==3);
    ring.clear();
    assert(!ring.total && !ring.size());
}
