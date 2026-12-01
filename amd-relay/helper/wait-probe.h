#ifndef NV_WAIT_PROBE_H
#define NV_WAIT_PROBE_H
#include <stdint.h>
#define NVWAIT_EVENTS 8u
typedef struct {
    uint64_t beginNs,endNs,caller;
    uint32_t kind,requestedUs;
    int32_t result,error;
} NVWaitEvent;
typedef struct {
    uint64_t session,sequence,beginNs,endNs,yieldCount,sleepCount,yieldNs,sleepNs,maxYieldNs,maxSleepNs;
    uint32_t version,count,dropped,policySleeps;
    NVWaitEvent events[NVWAIT_EVENTS];
} NVWaitStats;
#ifdef __cplusplus
extern "C" {
#endif
void nvwait_begin(uint64_t session,uint64_t sequence);
void nvwait_end(NVWaitStats *out);
uint32_t nvwait_version(void);
void nvwait_set_short_policy(uintptr_t exactCaller,int enabled);
#ifdef __cplusplus
}
#endif
#endif
