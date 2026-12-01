/* Pure policy for keeping the helper's private prebound output targets bound.
 *
 * Observed cause (906 kernel event ring, reason 952): after roughly 200 ms without
 * frames the accelerator family unwires a private target. Its VRAM is parked, so
 * the kernel's prebound check correctly refuses the next completion and the helper
 * used to exit. The plugin's ordinary blocking surface-dirty publication restores
 * that same parked backing under the family lock and marks the GPU copy current.
 *
 * Nothing here weakens a kernel check. The helper only re-issues, for a target it
 * has just completely rewritten, the publication it already performs at start. */
#ifndef NV_PARK_REFRESH_H
#define NV_PARK_REFRESH_H
#include <stdint.h>
#define NVPARK_MAX_TARGETS 8u
#define NVPARK_IDLE_GAP_SECONDS 0.05
#define NVPARK_RECOVERY_SPACING_SECONDS 1.0
typedef struct {
    uint32_t targets, pending;
    double lastLease, lastRecovery;
    uint64_t idleMarks, refreshes, restored, refreshFailures, recoveries, recoveryRefusals;
} NVParkState;
static inline void nvpark_init(NVParkState *s, uint32_t targets) {
    *s = (NVParkState){0};
    s->targets = targets <= NVPARK_MAX_TARGETS ? targets : 0;
}
/* Call once for every accepted lease. A gap marks every target, because the family
 * may have unwired any of them. Returns 1 when this target must be republished
 * after its GPU write completes and before its completion is sent. */
static inline int nvpark_lease(NVParkState *s, double now, uint32_t target) {
    if (target >= s->targets) return 0;
    if (s->lastLease > 0 && now - s->lastLease >= NVPARK_IDLE_GAP_SECONDS) {
        s->pending = (1u << s->targets) - 1u; ++s->idleMarks;
    }
    if (now > s->lastLease) s->lastLease = now;
    return (int)((s->pending >> target) & 1u);
}
/* A failed publication keeps the mark, so the target is retried at its next lease. */
static inline void nvpark_refreshed(NVParkState *s, uint32_t target, int succeeded, int restoredParked) {
    if (target >= s->targets) return;
    if (!succeeded) { ++s->refreshFailures; return; }
    s->pending &= ~(1u << target); ++s->refreshes;
    if (restoredParked) ++s->restored;
}
/* Recovery after a refused completion is allowed only when the kernel reported its
 * own completed-lease error for a transfer the helper considered good, the kernel
 * has already stopped the pipeline, and the previous recovery is not recent. A
 * second refusal inside the spacing window ends the helper exactly as before. */
static inline int nvpark_may_recover(NVParkState *s, double now, int kernelCompletedLeaseError,
                                     int helperStatusGood, int kernelStopped) {
    if (!kernelCompletedLeaseError || !helperStatusGood || !kernelStopped ||
        (s->lastRecovery > 0 && !(now - s->lastRecovery >= NVPARK_RECOVERY_SPACING_SECONDS))) {
        ++s->recoveryRefusals; return 0;
    }
    s->lastRecovery = now; return 1;
}
static inline void nvpark_recovered(NVParkState *s) { s->pending = 0; ++s->recoveries; }
#endif
