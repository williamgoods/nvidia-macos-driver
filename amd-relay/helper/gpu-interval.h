#ifndef RELAY_GPU_INTERVAL_H
#define RELAY_GPU_INTERVAL_H
#include <math.h>
#include <stdint.h>
/* GPU wrap-safe duration only. No host-clock projection or clamping: the
 * existing plugin's interval_seconds clamps projections to host bounds, which
 * must not be used to infer a queue delay or a late CPU wakeup. */
static inline int relay_gpu_duration(uint64_t start, uint64_t end, unsigned bits,
                                     double period_ns, double *ms) {
    if (!ms || !bits || bits>64 || !isfinite(period_ns) || period_ns<=0)return 0;
    uint64_t mask=bits==64 ? UINT64_MAX : (UINT64_C(1)<<bits)-1;
    uint64_t delta=(end-start)&mask;
    if(delta>mask/2)return 0; /* Ambiguous/backward or > half wrap period. */
    double value=(double)delta*period_ns/1e6;
    if(!isfinite(value))return 0;
    *ms=value;return 1;
}
#endif
