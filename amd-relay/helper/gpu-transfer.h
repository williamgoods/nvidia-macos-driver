/* Included after relay-runtime.h; one consumer owns the diagnostic state.
 * No print/allocation/file writes in this wrapper. Existing plugin already
 * records GPU query timestamps; calibration is explicitly accounted for. */
#include "gpu-interval.h"
#include "wait-probe.h"
static void (*gRefreshClock)(void);
static void (*gFenceWaitStats)(uint64_t *,uint64_t *);
static double gRefreshAt;
typedef struct {
    nvmtl_gpu_interval raw;
    double refreshMs,deviceMs;
    int durationValid;
    NVWaitStats waits;
    double fenceWaitMs;
    uint64_t fenceCount;
    int fenceStatsValid;
} RelayGpuTrace;
static int diagnosticTransfer(TransferAPI *a,nvk_queue *q,nvk_buffer *src,nvk_buffer *dst,
                              size_t bytes,TransferTiming *timing,RelayGpuTrace *trace,uint64_t session,uint64_t sequence) {
    memset(trace,0,sizeof(*trace));
    double refreshStart=nowSeconds();
    if(gRefreshClock && (!gRefreshAt || refreshStart-gRefreshAt>=1)) {
        gRefreshClock();gRefreshAt=nowSeconds();
        trace->refreshMs=(gRefreshAt-refreshStart)*1000;
    }
    nvk_cmdbuf command={0};
    double cpuStart=threadCpuSeconds(),start=nowSeconds();
    int result=a->begin(q,&command);double begun=nowSeconds();if(result)return result;
    result=a->copy(&command,src,0,dst,0,bytes);double encoded=nowSeconds();if(result)return result;
    result=a->submitBegin(&command,a->inflight,"amd-desktop-display-transfer");double submitted=nowSeconds();
    uint64_t nsBefore=0,countBefore=0,nsAfter=0,countAfter=0;
    if(gFenceWaitStats)gFenceWaitStats(&nsBefore,&countBefore);
    nvwait_begin(session,sequence);
    if(!result)result=a->submitFinish(a->inflight);
    double finished=nowSeconds();
    nvwait_end(&trace->waits);
    if(gFenceWaitStats) {
        gFenceWaitStats(&nsAfter,&countAfter);
        trace->fenceCount=countAfter-countBefore;
        trace->fenceStatsValid=countAfter==countBefore+1 && nsAfter>=nsBefore;
        if(trace->fenceStatsValid)trace->fenceWaitMs=(double)(nsAfter-nsBefore)/1e6;
    }
    if(timing) {
        timing->beginMs=(begun-start)*1000;timing->encodeMs=(encoded-begun)*1000;
        timing->submitMs=(finished-encoded)*1000;timing->cpuMs=(threadCpuSeconds()-cpuStart)*1000;
        timing->submitBeginMs=(submitted-encoded)*1000;timing->submitFinishMs=(finished-submitted)*1000;
    }
    trace->raw=command.timing; /* retire returns query pool, preserves timing value */
    trace->durationValid=!result && trace->raw.valid && trace->raw.clock.valid &&
        relay_gpu_duration(trace->raw.start_tick,trace->raw.end_tick,
                           trace->raw.clock.valid_bits,trace->raw.clock.period_ns,&trace->deviceMs);
    return result;
}
