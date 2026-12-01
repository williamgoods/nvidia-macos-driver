#ifndef NV_TRACE_ABI_H
#define NV_TRACE_ABI_H
#include <stdint.h>
#define NVTRACE_VERSION 1u
#define NVTRACE_READ 8u
#define NVTRACE_CONTROL 9u
#define NVTRACE_CAPACITY 32768u
#define NVTRACE_BATCH 60u
enum { NVT_PRESENT=1,NVT_ADMIT,NVT_READY_BEGIN,NVT_READY_END,NVT_MAP_BEGIN,NVT_MAP_END,
       NVT_COPY_BEGIN,NVT_COPY_END,NVT_PUBLISH,NVT_NEXT_BEGIN,NVT_LEASE,
       NVT_DONE_BEGIN,NVT_TARGET_CHECK,NVT_FLIP_BEGIN,NVT_FLIP_END,NVT_DONE_END,
       NVT_STOP,NVT_TRIGGER,NVT_CLOSE,NVT_SOURCE_CHECK };
enum { NVT_ENABLE_RESET=0,NVT_TRIGGER_CAPTURE=1,NVT_FREEZE=2,NVT_DISABLE=3 };
typedef struct {
    uint64_t id,tick,session,sequence,arg0,arg1;
    uint32_t kind,status,slot,target;
} NVTraceRecord;
typedef struct {
    uint64_t version,state,oldest,next,cursor,nextCursor,lost,triggerSequence,count;
    NVTraceRecord records[NVTRACE_BATCH];
} NVTraceBatch;
#ifdef __cplusplus
static_assert(sizeof(NVTraceRecord)==64 && sizeof(NVTraceBatch)==3912 && sizeof(NVTraceBatch)<=4096,"Trace inline wire layout");
#else
_Static_assert(sizeof(NVTraceRecord)==64 && sizeof(NVTraceBatch)==3912 && sizeof(NVTraceBatch)<=4096,"Trace inline wire layout");
#endif
#endif
