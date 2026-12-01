/* ASan/UBSan policy checks; no GPU, kernel or system state. */
#include "park-refresh.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
int main(void) {
    NVParkState s; nvpark_init(&s, 3);
    /* Steady 120 Hz rotation never republishes. */
    double t = 10.0;
    for (unsigned i = 0; i < 1000; ++i, t += 1.0 / 120) assert(!nvpark_lease(&s, t, i % 3));
    assert(!s.idleMarks && !s.pending);
    /* The observed 198 ms and 220 ms gaps mark all targets; each is republished once. */
    t += 0.198;
    assert(nvpark_lease(&s, t, 1) && s.pending == 7u && s.idleMarks == 1);
    nvpark_refreshed(&s, 1, 1, 1); assert(s.pending == 5u && s.restored == 1 && s.refreshes == 1);
    t += 1.0 / 120; assert(nvpark_lease(&s, t, 2)); nvpark_refreshed(&s, 2, 1, 0);
    t += 1.0 / 120; assert(!nvpark_lease(&s, t, 1));            /* already republished */
    t += 1.0 / 120; assert(nvpark_lease(&s, t, 0));
    nvpark_refreshed(&s, 0, 0, 0);                               /* failure keeps the mark */
    assert(s.pending == 1u && s.refreshFailures == 1);
    t += 1.0 / 120; assert(nvpark_lease(&s, t, 0)); nvpark_refreshed(&s, 0, 1, 0);
    assert(!s.pending && s.refreshes == 3 && s.restored == 1);
    /* Just under the threshold is not a gap; the threshold itself is. */
    t += 0.049; assert(!nvpark_lease(&s, t, 0) && s.idleMarks == 1);
    t += 0.051; assert(nvpark_lease(&s, t, 0) && s.idleMarks == 2);
    /* Low frame rate content republishes every frame, which is cheap at that rate. */
    for (unsigned i = 0; i < 9; ++i) { t += 0.1; assert(nvpark_lease(&s, t, i % 3)); nvpark_refreshed(&s, i % 3, 1, 0); }
    /* Invalid slots, backwards or non-finite clocks never mark or index out of range. */
    uint32_t pending = s.pending; uint64_t marks = s.idleMarks;
    assert(!nvpark_lease(&s, t + 5, 3) && !nvpark_lease(&s, t + 5, UINT32_MAX));
    nvpark_refreshed(&s, 7, 1, 1);
    assert(s.pending == pending && s.idleMarks == marks);
    s.pending = 0; double held = s.lastLease;
    assert(!nvpark_lease(&s, t - 100, 0) && s.lastLease == held);
    assert(!nvpark_lease(&s, NAN, 0) && s.lastLease == held && s.idleMarks == marks);
    NVParkState big; nvpark_init(&big, 9); assert(!big.targets && !nvpark_lease(&big, 1, 0));
    NVParkState first; nvpark_init(&first, 3);
    assert(!nvpark_lease(&first, 500.0, 0));                     /* first lease follows start-up publication */
    /* Recovery admission. */
    NVParkState r; nvpark_init(&r, 3);
    assert(!nvpark_may_recover(&r, 5, 0, 1, 1));                 /* stale/bad-argument reply: lease state unknown */
    assert(!nvpark_may_recover(&r, 5, 1, 0, 1));                 /* helper itself reported a bad frame */
    assert(!nvpark_may_recover(&r, 5, 1, 1, 0));                 /* kernel did not stop: unexpected state */
    assert(r.recoveryRefusals == 3 && r.lastRecovery == 0);
    assert(nvpark_may_recover(&r, 5, 1, 1, 1));
    r.pending = 7; nvpark_recovered(&r); assert(!r.pending && r.recoveries == 1);
    assert(!nvpark_may_recover(&r, 5.5, 1, 1, 1));               /* repeated refusal: exit as before */
    assert(!nvpark_may_recover(&r, NAN, 1, 1, 1));
    assert(nvpark_may_recover(&r, 6.0, 1, 1, 1));
    puts("PASS park-refresh policy");
    return 0;
}
