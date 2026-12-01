#include "wait-probe.h"
#include <errno.h>
#include <sched.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
/* This dylib is a dependency of the diagnostic helper only. There is no global
 * loader setting. Dyld leaves replacee calls made inside the interposer image
 * bound to the original implementation; native tests verify this and dlopen. */
static __thread NVWaitStats state;
static __thread int active;
static uintptr_t shortCaller;
static int shortPolicy;
void nvwait_set_short_policy(uintptr_t exactCaller,int enabled) {
    shortCaller=exactCaller;shortPolicy=enabled && exactCaller!=0;
}
uint32_t nvwait_version(void) { return 1; }
void nvwait_begin(uint64_t session,uint64_t sequence) {
    active=0;memset(&state,0,sizeof(state));state.version=1;state.session=session;state.sequence=sequence;
    state.beginNs=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);active=1;
}
void nvwait_end(NVWaitStats *out) {
    active=0;state.endNs=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);if(out)*out=state;
}
static void record(unsigned kind,unsigned requested,int result,int error,uint64_t before,uint64_t after,uintptr_t caller) {
    uint64_t elapsed=after>=before ? after-before : 0;
    if(kind==1) { ++state.yieldCount;state.yieldNs+=elapsed;if(elapsed>state.maxYieldNs)state.maxYieldNs=elapsed; }
    else { ++state.sleepCount;state.sleepNs+=elapsed;if(elapsed>state.maxSleepNs)state.maxSleepNs=elapsed; }
    if(elapsed<200000)return; /* Aggregate all calls; retain only >200 us events. */
    NVWaitEvent value={before,after,caller,kind,requested,result,error};
    if(state.count<NVWAIT_EVENTS)state.events[state.count++]=value;
    else {
        ++state.dropped;unsigned smallest=0;
        for(unsigned i=1;i<NVWAIT_EVENTS;++i)if(state.events[i].endNs-state.events[i].beginNs<state.events[smallest].endNs-state.events[smallest].beginNs)smallest=i;
        if(elapsed>state.events[smallest].endNs-state.events[smallest].beginNs)state.events[smallest]=value;
    }
}
static int probe_yield(void) {
    if(!active)return sched_yield();
    uintptr_t caller=(uintptr_t)__builtin_return_address(0);
    int incoming=errno;uint64_t before=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);errno=incoming;
    if(shortPolicy && caller==shortCaller) {
        /* Only the pinned NVK backoff site in an active submitFinish scope.
         * A signal may end the sleep early; the real NVK semaphore/fence loop
         * still decides completion and handles its original timeout/error. */
        int slept=usleep(50);int sleepError=errno;
        uint64_t after=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        ++state.policySleeps;record(3,50,slept,sleepError,before,after,caller);
        errno=incoming;return 0; /* This backoff call ignores sched_yield's return. */
    }
    int result=sched_yield();int saved=errno;
    uint64_t after=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    record(1,0,result,saved,before,after,caller);errno=saved;return result;
}
static int probe_usleep(useconds_t requested) {
    if(!active)return usleep(requested);
    int incoming=errno;uint64_t before=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);errno=incoming;
    int result=usleep(requested);int saved=errno;
    uint64_t after=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    record(2,requested,result,saved,before,after,(uintptr_t)__builtin_return_address(0));errno=saved;return result;
}
#define INTERPOSE(replacement,original) \
__attribute__((used)) static struct { const void *newfn;const void *oldfn; } \
interpose_##original __attribute__((section("__DATA,__interpose")))={(const void *)&replacement,(const void *)&original}
INTERPOSE(probe_yield,sched_yield);
INTERPOSE(probe_usleep,usleep);
