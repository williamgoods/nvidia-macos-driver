#include "trace-ring.h"
static NVTraceRing gNvTrace;
static uint64_t gNvTraceTransaction;
static int gNvTraceVersion=NVTRACE_VERSION;
SYSCTL_INT(_debug,OID_AUTO,nvaccel_trace_version,CTLFLAG_RD|CTLFLAG_LOCKED,&gNvTraceVersion,0,"Local diagnostic trace version");
static void nvTraceEvent(unsigned kind,uint64_t session,uint64_t sequence,uint64_t a=0,uint64_t b=0,
                         unsigned status=0,unsigned slot=UINT32_MAX,unsigned target=UINT32_MAX) {
    if(!__atomic_load_n(&gNvTrace.enabled,__ATOMIC_RELAXED))return;
    NVTraceRecord record={0};record.tick=mach_absolute_time();record.session=session;record.sequence=sequence;
    record.arg0=a;record.arg1=b;record.kind=kind;record.status=status;record.slot=slot;record.target=target;
    nvt_write(&gNvTrace,record);
}
static void nvTraceSlow(uint64_t started,uint64_t session,uint64_t sequence) {
    if(!__atomic_load_n(&gNvTrace.enabled,__ATOMIC_RELAXED))return;
    uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-started,&ns);
    if(ns>8333333) {
        nvTraceEvent(NVT_TRIGGER,session,sequence,ns);
        nvt_control(&gNvTrace,NVT_TRIGGER_CAPTURE,sequence);
    }
}
/* Called only behind existing root/current-task checks in externalMethod. */
static IOReturn nvTraceMethod(unsigned selector,IOExternalMethodArguments *args) {
    if(selector==NVTRACE_CONTROL) {
        if(args->scalarInputCount!=3 || args->scalarInput[0]>NVT_DISABLE ||
           args->structureInputSize || args->structureOutputSize || args->scalarOutputCount)return kIOReturnBadArgument;
        nvTraceEvent(NVT_TRIGGER,args->scalarInput[1],args->scalarInput[2],args->scalarInput[0]);
        return nvt_control(&gNvTrace,(unsigned)args->scalarInput[0],args->scalarInput[2]) ? kIOReturnSuccess : kIOReturnBusy;
    }
    if(args->scalarInputCount!=1 || args->structureInputSize || args->scalarOutputCount ||
       !args->structureOutput || args->structureOutputSize!=sizeof(NVTraceBatch))return kIOReturnBadArgument;
    return nvt_read(&gNvTrace,args->scalarInput[0],(NVTraceBatch *)args->structureOutput) ? kIOReturnSuccess : kIOReturnBusy;
}
