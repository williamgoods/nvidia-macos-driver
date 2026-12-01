#include "snapshot-ring.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    SnapshotRing r; snapshot_init(&r);
    SnapshotTicket writing, reading, old, newest;
    assert(snapshot_begin(&r, &writing));
    assert(!snapshot_take(&r, &reading)); /* unpublished pixels invisible */
    assert(snapshot_publish(&r, writing));
    assert(snapshot_take(&r, &reading)); old = reading;
    assert(!snapshot_finish(&r, (SnapshotTicket){reading.slot, reading.sequence+1}));
    assert(!snapshot_finish(&r, (SnapshotTicket){SNAPSHOT_SLOTS, reading.sequence}));
    /* Hold a GPU read across ten thousand new frames and pending replacements. */
    for (unsigned i=0; i<10000; ++i) {
        assert(snapshot_begin(&r, &writing));
        assert(writing.slot != reading.slot);
        assert(snapshot_matches(&r, reading, SNAP_READING));
        assert(!snapshot_begin(&r, &newest));
        assert(snapshot_publish(&r, writing)); newest = writing;
        assert(!snapshot_take(&r, &old));
        assert(!snapshot_publish(&r, reading));
    }
    assert(r.dropped == 9999);
    assert(snapshot_finish(&r, reading));
    assert(!snapshot_finish(&r, reading));
    assert(snapshot_take(&r, &reading));
    assert(reading.sequence == newest.sequence); /* newest pending frame wins */
    assert(snapshot_begin(&r, &writing));
    assert(!snapshot_publish(&r, old)); /* old sequence cannot publish a reused slot */
    snapshot_close(&r);
    assert(!snapshot_drained(&r)); /* close cannot free writer/reader memory */
    assert(!snapshot_begin(&r, &old));
    assert(!snapshot_publish(&r, writing));
    assert(!snapshot_drained(&r));
    assert(snapshot_finish(&r, reading));
    assert(snapshot_drained(&r));
    snapshot_init(&r);
    assert(snapshot_begin(&r, &writing));
    assert(snapshot_publish(&r, writing));
    snapshot_close(&r);
    assert(r.dropped == 1 && snapshot_drained(&r));
    snapshot_init(&r);
    r.nextSequence=UINT64_MAX;
    assert(!snapshot_begin(&r, &writing)); /* sequence wrap fails closed */
    puts("PASS immutable reader ownership, latest-frame coalescing, stale tickets, bounded slots and close/drain");
}
