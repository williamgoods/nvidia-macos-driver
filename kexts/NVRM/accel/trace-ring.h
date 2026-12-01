#ifndef NV_TRACE_RING_H
#define NV_TRACE_RING_H
#include "trace-abi.h"
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <string.h>
#endif
/* No wait, allocation, print, or lock acquisition in the producer. A competing
 * writer/export drops its event and counts it. Reader copies under the same
 * try-lock, so wraparound can never race with record copying. */
typedef struct {
    unsigned lock,enabled;
    uint64_t next,lost,triggerSequence,post;
    unsigned triggered,frozen;
    NVTraceRecord records[NVTRACE_CAPACITY];
} NVTraceRing;
static inline int nvt_lock(NVTraceRing *r) {
    unsigned expected=0;
    return __atomic_compare_exchange_n(&r->lock,&expected,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);
}
static inline void nvt_unlock(NVTraceRing *r) { __atomic_store_n(&r->lock,0,__ATOMIC_RELEASE); }
static inline int nvt_control(NVTraceRing *r,unsigned command,uint64_t sequence) {
    if(command>NVT_DISABLE || !nvt_lock(r))return 0;
    if(command==NVT_ENABLE_RESET) {
        r->next=1;__atomic_store_n(&r->lost,0,__ATOMIC_RELAXED);
        r->triggerSequence=0;r->post=0;r->triggered=r->frozen=0;
        __atomic_store_n(&r->enabled,1,__ATOMIC_RELEASE);
    } else if(command==NVT_TRIGGER_CAPTURE && !r->triggered && !r->frozen) {
        r->triggered=1;r->triggerSequence=sequence;r->post=512;
    } else if(command==NVT_FREEZE)r->frozen=1;
    else if(command==NVT_DISABLE)__atomic_store_n(&r->enabled,0,__ATOMIC_RELEASE);
    nvt_unlock(r);return 1;
}
static inline void nvt_write(NVTraceRing *r,NVTraceRecord record) {
    if(!__atomic_load_n(&r->enabled,__ATOMIC_ACQUIRE))return;
    if(!nvt_lock(r)) { __atomic_fetch_add(&r->lost,1,__ATOMIC_RELAXED);return; }
    if(!r->frozen) {
        record.id=r->next++;
        r->records[(record.id-1)%NVTRACE_CAPACITY]=record;
        if(r->triggered && r->post && !--r->post)r->frozen=1;
    }
    nvt_unlock(r);
}
static inline int nvt_read(NVTraceRing *r,uint64_t cursor,NVTraceBatch *out) {
    if(!out || !nvt_lock(r))return 0;
    uint64_t oldest=r->next>NVTRACE_CAPACITY ? r->next-NVTRACE_CAPACITY : 1;
    uint64_t from=cursor<oldest ? oldest : cursor;
    if(from>r->next)from=r->next;
    memset(out,0,sizeof(*out));out->version=NVTRACE_VERSION;
    out->state=(__atomic_load_n(&r->enabled,__ATOMIC_RELAXED)?1u:0u)|(r->triggered?2u:0u)|(r->frozen?4u:0u);
    out->oldest=oldest;out->next=r->next;out->cursor=cursor;
    out->lost=__atomic_load_n(&r->lost,__ATOMIC_RELAXED);out->triggerSequence=r->triggerSequence;
    while(from<r->next && out->count<NVTRACE_BATCH)out->records[out->count++]=r->records[(from++-1)%NVTRACE_CAPACITY];
    out->nextCursor=from;nvt_unlock(r);return 1;
}
#endif
