#ifndef NV_SNAPSHOT_RING_H
#define NV_SNAPSHOT_RING_H
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <string.h>
#endif

/* Caller must serialize every state transition. Pixel work happens outside that
 * lock, only in the slot owned by the returned ticket. No pointer is a ticket.
 * This offscreen prototype has no authority over real scanout allocations. */
#define SNAPSHOT_SLOTS 3u
enum SnapshotState { SNAP_FREE, SNAP_WRITING, SNAP_READY, SNAP_READING };
typedef struct { unsigned slot; uint64_t sequence; } SnapshotTicket;
typedef struct {
    enum SnapshotState state[SNAPSHOT_SLOTS];
    uint64_t sequence[SNAPSHOT_SLOTS], nextSequence, dropped;
    int closing;
} SnapshotRing;
static inline void snapshot_init(SnapshotRing *r) { memset(r, 0, sizeof(*r)); }
static inline int snapshot_matches(const SnapshotRing *r, SnapshotTicket t, enum SnapshotState s) {
    return t.slot < SNAPSHOT_SLOTS && t.sequence && r->sequence[t.slot] == t.sequence && r->state[t.slot] == s;
}
static inline int snapshot_begin(SnapshotRing *r, SnapshotTicket *t) {
    if (r->closing || !t || r->nextSequence == UINT64_MAX) return 0;
    unsigned slot = SNAPSHOT_SLOTS;
    for (unsigned i = 0; i < SNAPSHOT_SLOTS; ++i) {
        if (r->state[i] == SNAP_WRITING) return 0; /* one producer */
        if (r->state[i] == SNAP_FREE) slot = i;
    }
    if (slot == SNAPSHOT_SLOTS) {
        for (unsigned i = 0; i < SNAPSHOT_SLOTS; ++i)
            if (r->state[i] == SNAP_READY && (slot == SNAPSHOT_SLOTS || r->sequence[i] < r->sequence[slot])) slot = i;
    }
    if (slot == SNAPSHOT_SLOTS) return 0;
    if (r->state[slot] == SNAP_READY) ++r->dropped;
    r->state[slot] = SNAP_WRITING;
    r->sequence[slot] = ++r->nextSequence;
    *t = (SnapshotTicket){slot, r->sequence[slot]};
    return 1;
}
static inline int snapshot_publish(SnapshotRing *r, SnapshotTicket t) {
    if (!snapshot_matches(r, t, SNAP_WRITING)) return 0;
    if (r->closing) { r->state[t.slot] = SNAP_FREE; return 0; }
    /* Coalesce pending work only; never change the active GPU reader's bytes. */
    for (unsigned i = 0; i < SNAPSHOT_SLOTS; ++i) if (r->state[i] == SNAP_READY) {
        r->state[i] = SNAP_FREE; ++r->dropped;
    }
    r->state[t.slot] = SNAP_READY;
    return 1;
}
static inline int snapshot_take(SnapshotRing *r, SnapshotTicket *t) {
    if (r->closing || !t) return 0;
    unsigned slot = SNAPSHOT_SLOTS;
    for (unsigned i = 0; i < SNAPSHOT_SLOTS; ++i) {
        if (r->state[i] == SNAP_READING) return 0; /* one consumer */
        if (r->state[i] == SNAP_READY && (slot == SNAPSHOT_SLOTS || r->sequence[i] > r->sequence[slot])) slot = i;
    }
    if (slot == SNAPSHOT_SLOTS) return 0;
    r->state[slot] = SNAP_READING;
    *t = (SnapshotTicket){slot, r->sequence[slot]};
    return 1;
}
static inline int snapshot_finish(SnapshotRing *r, SnapshotTicket t) {
    if (!snapshot_matches(r, t, SNAP_READING)) return 0;
    r->state[t.slot] = SNAP_FREE;
    return 1;
}
static inline void snapshot_close(SnapshotRing *r) {
    r->closing = 1;
    for (unsigned i = 0; i < SNAPSHOT_SLOTS; ++i) if (r->state[i] == SNAP_READY) {
        r->state[i] = SNAP_FREE; ++r->dropped;
    }
}
static inline int snapshot_drained(const SnapshotRing *r) {
    for (unsigned i = 0; i < SNAPSHOT_SLOTS; ++i) if (r->state[i] != SNAP_FREE) return 0;
    return 1;
}
#endif
