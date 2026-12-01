#include "nv_pipeline_abi.h"
#include "snapshot-ring.h"
#include "nv_iop_relay_abi.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { WORDS=4096, PRODUCED=4000 };
static SnapshotRing ring;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready=PTHREAD_COND_INITIALIZER;
static uint64_t snapshots[SNAPSHOT_SLOTS][WORDS];
static int done;
static unsigned consumed;
static uint64_t last;
static void *producer(void *unused) {
    (void)unused;
    uint64_t *original=malloc(WORDS*sizeof(*original));assert(original);
    for(unsigned frame=1;frame<=PRODUCED;++frame) {
        SnapshotTicket ticket;
        pthread_mutex_lock(&lock);assert(snapshot_begin(&ring,&ticket));pthread_mutex_unlock(&lock);
        for(unsigned j=0;j<WORDS;++j)original[j]=ticket.sequence^j;
        /* Models the kernel-owned synchronous snapshot before present returns. */
        memcpy(snapshots[ticket.slot],original,WORDS*sizeof(*original));
        memset(original,0xa5,WORDS*sizeof(*original)); /* upstream overwrites immediately */
        pthread_mutex_lock(&lock);assert(snapshot_publish(&ring,ticket));
        pthread_cond_signal(&ready);pthread_mutex_unlock(&lock);
    }
    free(original);pthread_mutex_lock(&lock);done=1;pthread_cond_signal(&ready);pthread_mutex_unlock(&lock);
    return NULL;
}
static void *consumer(void *unused) {
    (void)unused;
    for(;;) {
        SnapshotTicket ticket;
        pthread_mutex_lock(&lock);
        while(!snapshot_take(&ring,&ticket)) {
            if(done) { pthread_mutex_unlock(&lock);return NULL; }
            pthread_cond_wait(&ready,&lock);
        }
        pthread_mutex_unlock(&lock);
        if(ticket.sequence%7==0)usleep(1000); /* keep a reader live during replacement */
        for(unsigned j=0;j<WORDS;++j)assert(snapshots[ticket.slot][j]==(ticket.sequence^j));
        assert(ticket.sequence>last);last=ticket.sequence;++consumed;
        pthread_mutex_lock(&lock);assert(snapshot_finish(&ring,ticket));pthread_mutex_unlock(&lock);
    }
}
int main(void) {
    NVPipeOutput packet={7,UINT64_C(0x100000003),16384,1,2,64,64,256,0x42475241u,1,0};
    assert(nvpipe_reply_matches(&packet,packet.session,packet.sequence,1,2));
    assert(!nvpipe_reply_matches(&packet,8,packet.sequence,1,2));
    assert(!nvpipe_reply_matches(&packet,7,3,1,2));
    assert(!nvpipe_reply_matches(&packet,7,packet.sequence,2,2));
    assert(!nvpipe_reply_matches(&packet,7,packet.sequence,1,0));
    assert(!nvpipe_reply_matches(&packet,7,packet.sequence,1,UINT64_MAX));
    assert(!nvpipe_reply_matches(NULL,7,packet.sequence,1,2));
    assert(sizeof(NVRelayConfig)==40 && sizeof(NVRelayFrame)==48); /* rollback ABI unchanged */
    snapshot_init(&ring);pthread_t p,c;
    assert(!pthread_create(&c,NULL,consumer,NULL));assert(!pthread_create(&p,NULL,producer,NULL));
    pthread_join(p,NULL);pthread_join(c,NULL);
    assert(last==PRODUCED && consumed+ring.dropped==PRODUCED && snapshot_drained(&ring));
    /* A dead helper leaves its active GPU lease quarantined through close. */
    SnapshotTicket ticket;assert(snapshot_begin(&ring,&ticket));assert(snapshot_publish(&ring,ticket));
    assert(snapshot_take(&ring,&ticket));snapshot_close(&ring);
    assert(!snapshot_drained(&ring));assert(!snapshot_begin(&ring,&ticket));
    assert(snapshot_finish(&ring,ticket));assert(snapshot_drained(&ring));
    printf("PASS ABI/session/stale replies, %u concurrent immutable snapshots (%u consumed), latest frame, close quarantine\n",PRODUCED,consumed);
}
