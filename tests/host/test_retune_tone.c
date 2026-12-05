#include "../../examples/p4_retune_benchmark/main/tone_score.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    uint8_t iq[1024];
    const size_t n=sizeof(iq)/2;
    for(size_t k=0;k<n;k++) {
        double p=6.283185307179586*50000*k/240000;
        iq[2*k]=(uint8_t)(140+40*cos(p));
        iq[2*k+1]=(uint8_t)(115+40*sin(p));
    }
    assert(tone_score(iq,n,50000,240000)>0.98);
    assert(tone_score(iq,n,37500,240000)<0.01);
    assert(tone_score(iq,n,-50000,240000)<0.01);
    assert(tone_score(iq,n,0,240000)==0);
    assert(tone_score(iq,n,120000,240000)==0);
    for(size_t k=0;k<sizeof(iq);k++) iq[k]=128;
    assert(tone_score(iq,n,50000,240000)==0);
    puts("tone witness synthetic tests passed");
    return 0;
}
