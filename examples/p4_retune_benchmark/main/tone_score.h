#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>

/* Fraction of DC-removed complex energy explained by a single tone.
 * Test witness only: not a general-purpose PLL/settling detector. */
static inline double tone_score(const uint8_t *iq, size_t pairs, double hz, double rate) {
    if (!iq || pairs < 32 || rate <= 0 || fabs(hz) >= rate/2 || fabs(hz) < rate/pairs) return 0;
    double mi=0, mq=0;
    for (size_t k=0;k<pairs;k++) { mi+=iq[2*k]; mq+=iq[2*k+1]; }
    mi/=pairs; mq/=pairs;
    double phase=-6.283185307179586*hz/rate;
    double c=cos(phase), s=sin(phase), x=1, y=0, re=0, im=0, power=0;
    for (size_t k=0;k<pairs;k++) {
        double i=iq[2*k]-mi, q=iq[2*k+1]-mq;
        re+=i*x-q*y; im+=i*y+q*x; power+=i*i+q*q;
        double nx=x*c-y*s; y=x*s+y*c; x=nx;
    }
    if (power/pairs < 4.0) return 0;
    return (re*re+im*im)/(pairs*power);
}
