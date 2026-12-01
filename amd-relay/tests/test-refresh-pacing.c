/* ASan/UBSan policy checks; no display, kernel or scheduler state. */
#include "refresh-pacing.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    /* Values the framebuffer actually published on this machine. */
    assert(nvpace_period_ns(10416) == 8332800ull);   /* 120 Hz */
    assert(nvpace_period_ns(7575) == 6060000ull);    /* 165 Hz */
    assert(nvpace_period_ns(8680) == 6944000ull);    /* 144 Hz */
    assert(nvpace_period_ns(20833) == 16666400ull);  /* 60 Hz */
    /* Missing or implausible bounds fall back. */
    assert(!nvpace_period_ns(0) && !nvpace_period_ns(1000000));
    assert(!nvpace_period_ns(1000001) && !nvpace_period_ns(UINT64_MAX) && !nvpace_period_ns(2499) && !nvpace_period_ns(62501));
    assert(nvpace_period_ns(2500) == NVPACE_MIN_PERIOD_NS && nvpace_period_ns(62500) == NVPACE_MAX_PERIOD_NS);
    NVPacePolicy d = nvpace_policy(0);
    assert(d.periodNs == 8333333ull && d.computationNs == 2000000ull && d.constraintNs == 3000000ull);
    NVPacePolicy bad = nvpace_policy(UINT64_MAX);
    assert(bad.periodNs == d.periodNs && bad.computationNs == d.computationNs && bad.constraintNs == d.constraintNs);
    /* 120 Hz and slower keep the verified absolute budget. */
    NVPacePolicy p120 = nvpace_policy(8332800ull), p60 = nvpace_policy(16666400ull);
    assert(p120.periodNs == 8332800ull && p120.computationNs == 1999872ull && p120.constraintNs == 2999808ull);
    assert(p60.computationNs == 2000000ull && p60.constraintNs == 3000000ull);
    /* Faster panels scale down; computation < constraint < period always. */
    NVPacePolicy p165 = nvpace_policy(6060000ull);
    assert(p165.periodNs == 6060000ull && p165.computationNs == 1454400ull && p165.constraintNs == 2181600ull);
    for (uint64_t us = 2500; us <= 62500; us += 7) {
        NVPacePolicy p = nvpace_policy(nvpace_period_ns(us));
        assert(p.computationNs && p.computationNs < p.constraintNs && p.constraintNs < p.periodNs);
        assert(p.computationNs <= 2000000ull && p.constraintNs <= 3000000ull && p.periodNs <= UINT32_MAX);
    }
    /* Change detection: a mode switch re-applies, rounding noise and unknown readings do not. */
    assert(nvpace_changed(8332800ull, 6060000ull) && nvpace_changed(6060000ull, 8332800ull));
    assert(!nvpace_changed(8332800ull, 8333333ull) && !nvpace_changed(6060000ull, 6060000ull));
    assert(!nvpace_changed(6060000ull, 0) && !nvpace_changed(0, 0) && nvpace_changed(0, 6060000ull));
    puts("PASS refresh-pacing policy");
    return 0;
}
