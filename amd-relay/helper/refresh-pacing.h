/* Pure policy: the transfer thread's real-time period follows the panel's refresh
 * period instead of a fixed 120 Hz. The framebuffer publishes NVRMFlipWaitUs, one
 * refresh period and a quarter, and republishes it on every mode switch.
 * Unknown or implausible input keeps the previous fixed 8.33 ms behaviour. */
#ifndef NV_REFRESH_PACING_H
#define NV_REFRESH_PACING_H
#include <stdint.h>
#define NVPACE_DEFAULT_PERIOD_NS 8333333ull
#define NVPACE_MIN_PERIOD_NS 2000000ull    /* 500 Hz */
#define NVPACE_MAX_PERIOD_NS 50000000ull   /* 20 Hz */
typedef struct { uint64_t periodNs, computationNs, constraintNs; } NVPacePolicy;
/* 0 when the published bound is missing or outside a plausible panel range. */
static inline uint64_t nvpace_period_ns(uint64_t flipWaitUs) {
    if (!flipWaitUs || flipWaitUs > 1000000ull) return 0;
    uint64_t ns = flipWaitUs * 800ull;   /* four fifths of the bound, in ns */
    return ns < NVPACE_MIN_PERIOD_NS || ns > NVPACE_MAX_PERIOD_NS ? 0 : ns;
}
/* Same proportions as the verified 120 Hz policy (2 ms of 8.33 ms computation,
 * 3 ms constraint), never more than those absolute values. */
static inline NVPacePolicy nvpace_policy(uint64_t periodNs) {
    if (periodNs < NVPACE_MIN_PERIOD_NS || periodNs > NVPACE_MAX_PERIOD_NS) periodNs = NVPACE_DEFAULT_PERIOD_NS;
    NVPacePolicy p = { periodNs, periodNs * 6 / 25, periodNs * 9 / 25 };
    if (periodNs >= NVPACE_DEFAULT_PERIOD_NS || p.computationNs > 2000000ull) p.computationNs = 2000000ull;
    if (periodNs >= NVPACE_DEFAULT_PERIOD_NS || p.constraintNs > 3000000ull) p.constraintNs = 3000000ull;
    return p;
}
/* Re-apply only for a real mode change, not for rounding noise. */
static inline int nvpace_changed(uint64_t appliedNs, uint64_t observedNs) {
    if (!observedNs || !appliedNs) return observedNs != appliedNs && observedNs != 0;
    uint64_t d = appliedNs > observedNs ? appliedNs - observedNs : observedNs - appliedNs;
    return d * 100 > appliedNs;
}
#endif
