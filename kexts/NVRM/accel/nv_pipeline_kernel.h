/* Included by the isolated ABI-2 bridge fork after NVRelayClient is defined.
 * CPU snapshot work finishes in present before the original source is released.
 * No helper, AMD GPU or NVIDIA GPU ever reads that original source asynchronously. */
#include "nv_pipeline_abi.h"
#include "snapshot-ring.h"
static SnapshotRing gPipeRing;
static IOBufferMemoryDescriptor *gPipeSnapshots[NVPIPE_SLOTS];
static NVRelayConfig gPipeGeometry;
static IOService *gPipeFramebuffer;
static uint64_t gPipeSessionCounter, gPipeSession;
static bool gPipeConfigured, gPipeSnapshotBusy, gPipeOutputBusy, gPipeCommitting;
static NVPipeOutput gPipeOutput;
static SnapshotTicket gPipeOutputTicket;
static SInt64 gPipeSnapshotsDone, gPipeCoalesced, gPipeSnapshotNs, gPipeSnapshotMaxNs;
static SInt64 gPipeOutputsDone, gPipeOutputsRejected, gPipeStaleReplies, gPipeQuarantined;
#define PIPE_COUNTER(name,var) SYSCTL_QUAD(_debug,OID_AUTO,name,CTLFLAG_RD|CTLFLAG_LOCKED,&var,"Owned snapshot pipeline counter")
PIPE_COUNTER(nvaccel_pipe_snapshots,gPipeSnapshotsDone);
PIPE_COUNTER(nvaccel_pipe_coalesced,gPipeCoalesced);
PIPE_COUNTER(nvaccel_pipe_snapshot_ns,gPipeSnapshotNs);
PIPE_COUNTER(nvaccel_pipe_snapshot_max_ns,gPipeSnapshotMaxNs);
PIPE_COUNTER(nvaccel_pipe_outputs,gPipeOutputsDone);
PIPE_COUNTER(nvaccel_pipe_rejected,gPipeOutputsRejected);
PIPE_COUNTER(nvaccel_pipe_stale_replies,gPipeStaleReplies);
PIPE_COUNTER(nvaccel_pipe_quarantined,gPipeQuarantined);
#undef PIPE_COUNTER
static void nvPipeInstallSysctl(void) {
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_snapshots);
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_coalesced);
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_snapshot_ns);
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_snapshot_max_ns);
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_outputs);
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_rejected);
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_stale_replies);
    sysctl_register_oid(&sysctl__debug_nvaccel_pipe_quarantined);
}
/* Caller holds gRelayLock for all ring/session/lease fields. */
static bool nvPipeBusy(void) { return gPipeSnapshotBusy || gPipeOutputBusy || gPipeCommitting; }
static void nvPipeStopLocked(void) {
    nvTraceEvent(NVT_STOP,gPipeSession,gPipeRing.nextSequence,(unsigned)gRelayMode);
    uint64_t before=gPipeRing.dropped;
    snapshot_close(&gPipeRing);
    OSAddAtomic64((SInt64)(gPipeRing.dropped-before),&gPipeCoalesced);
    IOLockWakeup(gRelayLock,&gPipeRing,false);
}
static void nvPipeResetLocked(void) {
    uint64_t sequence=gPipeRing.nextSequence;
    snapshot_init(&gPipeRing); gPipeRing.nextSequence=sequence;
}
static void nvPipeDrop(void) {
    for(unsigned i=0;i<NVPIPE_SLOTS;++i) if(gPipeSnapshots[i]) {
        gPipeSnapshots[i]->complete(); gPipeSnapshots[i]->release(); gPipeSnapshots[i]=nullptr;
    }
    gPipeConfigured=false; gPipeSession=0; gPipeGeometry={};
    if(gPipeFramebuffer) { gPipeFramebuffer->release();gPipeFramebuffer=nullptr; }
}
static IOReturn nvPipeMemory(NVRelayClient *client,UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) {
    if(type<NVPIPE_MAP_BASE || type>=NVPIPE_MAP_BASE+NVPIPE_SLOTS)return kIOReturnBadArgument;
    IOLock *lock=nvRelayLock();if(!lock)return kIOReturnNoMemory;
    IOLockLock(lock);
    IOMemoryDescriptor *md=gRelayClient==client && gPipeConfigured ? gPipeSnapshots[type-NVPIPE_MAP_BASE] : nullptr;
    if(md)md->retain();
    IOLockUnlock(lock);
    if(!md)return kIOReturnNotReady;
    *options=0;*memory=md;return kIOReturnSuccess;
}
static IOReturn nvPipeConfigure(NVRelayClient *client,IOExternalMethodArguments *args) {
    if(args->scalarInputCount || args->structureInputSize || !args->structureOutput ||
       args->structureOutputSize!=sizeof(NVPipeConfig))return kIOReturnBadArgument;
    IOLockLock(gRelayLock);
    bool permitted=gRelayClient==client && !gRelayMode && !gRelayBusy && !nvPipeBusy() && !gRelayClosing;
    IOLockUnlock(gRelayLock);
    if(!permitted)return kIOReturnBusy;
    NVRelayConfig geometry={};
    if(!nvRelayConfig(client->owner,&geometry) || !gRelayPrebound || !client->owner->fFB)return kIOReturnUnsupported;
    if(!gPipeConfigured) {
        if(gPipeSessionCounter==UINT64_MAX)return kIOReturnNoResources;
        IOBufferMemoryDescriptor *buffers[NVPIPE_SLOTS]={};
        for(unsigned i=0;i<NVPIPE_SLOTS;++i) {
            buffers[i]=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
                kIODirectionInOut|kIOMemoryKernelUserShared,geometry.bytes,4096);
            if(!buffers[i] || !buffers[i]->getBytesNoCopy() || buffers[i]->prepare()!=kIOReturnSuccess) {
                for(unsigned j=0;j<=i;++j)if(buffers[j]) {
                    if(j<i)buffers[j]->complete(); buffers[j]->release();
                }
                return kIOReturnNoMemory;
            }
            bzero(buffers[i]->getBytesNoCopy(),geometry.bytes);
        }
        IOLockLock(gRelayLock);
        gPipeGeometry=geometry; gPipeSession=++gPipeSessionCounter;
        gPipeFramebuffer=client->owner->fFB;gPipeFramebuffer->retain();
        for(unsigned i=0;i<NVPIPE_SLOTS;++i)gPipeSnapshots[i]=buffers[i];
        snapshot_init(&gPipeRing); gPipeConfigured=true;
        IOLockUnlock(gRelayLock);
    }
    if(geometry.bytes!=gPipeGeometry.bytes || geometry.width!=gPipeGeometry.width ||
       geometry.height!=gPipeGeometry.height || geometry.pitch!=gPipeGeometry.pitch)return kIOReturnUnsupported;
    NVPipeConfig out={NVPIPE_ABI,NVPIPE_SLOTS,1u,0,gPipeSession,geometry.bytes};
    memcpy(args->structureOutput,&out,sizeof(out)); return kIOReturnSuccess;
}
static bool nvPipeGeometryMatches(const NVRelayConfig *cfg) {
    return cfg && cfg->width==gPipeGeometry.width && cfg->height==gPipeGeometry.height &&
        cfg->pitch==gPipeGeometry.pitch && cfg->bytes==gPipeGeometry.bytes && cfg->format==gPipeGeometry.format;
}
static IOReturn nvPipeNext(NVRelayClient *client,IOExternalMethodArguments *args) {
    if(args->scalarInputCount!=2 || args->scalarInput[1]>1000 || args->structureInputSize ||
       !args->structureOutput || args->structureOutputSize!=sizeof(NVPipeOutput))return kIOReturnBadArgument;
    nvTraceEvent(NVT_NEXT_BEGIN,args->scalarInput[0],0);
    uint64_t deadline=0;clock_interval_to_deadline((uint32_t)args->scalarInput[1],kMillisecondScale,&deadline);
    IOLockLock(gRelayLock);
    if(!gPipeConfigured || args->scalarInput[0]!=gPipeSession) { IOLockUnlock(gRelayLock);return kIOReturnNotOpen; }
    SnapshotTicket ticket={};
    while(gRelayClient==client && (gRelayMode==NVPIPE_CAPTURE || gRelayMode==NVPIPE_DISPLAY) &&
          (gPipeOutputBusy || !snapshot_take(&gPipeRing,&ticket)) && mach_absolute_time()<deadline)
        IOLockSleepDeadline(gRelayLock,&gPipeRing,deadline,THREAD_UNINT);
    IOReturn result=kIOReturnTimeout;
    if(gRelayClient!=client || gRelayClosing)result=kIOReturnNotOpen;
    else if(gRelayMode!=NVPIPE_CAPTURE && gRelayMode!=NVPIPE_DISPLAY)result=kIOReturnNotReady;
    else if(ticket.sequence) {
        unsigned excluded=0;
        for(unsigned i=0;i<NVRELAY_TARGETS;++i)if(gRelayTargets[i].surface==gIopFlipFront[0] ||
            gRelayTargets[i].surface==gIopFlipPrev[0])excluded|=1u<<i;
        unsigned target=nvrelay_target_slot(gRelayNextTarget++,excluded);
        if(target==UINT32_MAX) { snapshot_finish(&gPipeRing,ticket); result=kIOReturnBusy; }
        else {
            gPipeOutput={gPipeSession,ticket.sequence,gPipeGeometry.bytes,ticket.slot,target,
                gPipeGeometry.width,gPipeGeometry.height,gPipeGeometry.pitch,gPipeGeometry.format,
                (uint32_t)(gRelayMode==NVPIPE_DISPLAY),0};
            gPipeOutputTicket=ticket;gPipeOutputBusy=true;
            nvTraceEvent(NVT_LEASE,gPipeSession,ticket.sequence,0,0,0,ticket.slot,target);
            memcpy(args->structureOutput,&gPipeOutput,sizeof(gPipeOutput));result=kIOReturnSuccess;
        }
    }
    if(result!=kIOReturnSuccess)nvTraceEvent(NVT_LEASE,gPipeSession,0,0,0,(unsigned)result);
    IOLockUnlock(gRelayLock);return result;
}
static IOReturn nvPipeDone(NVRelayClient *client,IOExternalMethodArguments *args) {
    if(args->scalarInputCount!=5 || args->structureInputSize || args->scalarInput[4]>1)return kIOReturnBadArgument;
    nvTraceEvent(NVT_DONE_BEGIN,args->scalarInput[0],args->scalarInput[1]);
    uint64_t traceStarted=mach_absolute_time();
    IOLockLock(gRelayLock);
    bool valid=gRelayClient==client && gPipeOutputBusy && nvpipe_reply_matches(&gPipeOutput,
        args->scalarInput[0],args->scalarInput[1],args->scalarInput[2],args->scalarInput[3]);
    if(!valid) { OSAddAtomic64(1,&gPipeStaleReplies);IOLockUnlock(gRelayLock);return kIOReturnNotReady; }
    bool display=gPipeOutput.displaying && gRelayMode==NVPIPE_DISPLAY && !gRelayClosing;
    NVRelayTarget *target=&gRelayTargets[gPipeOutput.targetSlot];
    bool excluded=target->surface==gIopFlipFront[0] || target->surface==gIopFlipPrev[0];
    uint64_t required=gPipeOutput.bytes;
    /* The action lock holds teardown/re-registration off until commit finishes.
     * Capture can run concurrently; it never writes this private VRAM target. */
    __atomic_store_n(&gPipeCommitting,display,__ATOMIC_RELEASE);
    IOLockUnlock(gRelayLock);
    unsigned status=(unsigned)args->scalarInput[4];
    nvTraceEvent(NVT_TARGET_CHECK,args->scalarInput[0],args->scalarInput[1],excluded?1024:0,0,status);
    if(!status && (excluded || !nvRelayTargetCurrent(target,required))) {
        status=1;OSAddAtomic64(1,&gRelayPreboundRejected);
    } else if(!status)OSAddAtomic64(1,&gRelayPreboundCompleted);
    if(!status && display) {
        NVRelayConfig current={};
        if(!nvRelayConfig(client->owner,&current) || !nvPipeGeometryMatches(&current) ||
           !gPipeFramebuffer || client->owner->fFB!=gPipeFramebuffer)status=1;
        else {
            SInt64 before=__atomic_load_n(&gCntIopFlip,__ATOMIC_RELAXED);
            nvTraceEvent(NVT_FLIP_BEGIN,args->scalarInput[0],args->scalarInput[1]);
            if(!nvAccelIopFlip(gPipeFramebuffer,0,target->surface,nullptr,true))status=1;
            else if(__atomic_load_n(&gCntIopFlip,__ATOMIC_RELAXED)>before)OSAddAtomic64(1,&gRelayFlips);
            nvTraceEvent(NVT_FLIP_END,args->scalarInput[0],args->scalarInput[1],0,0,status);
        }
    }
    IOLockLock(gRelayLock);
    bool finished=snapshot_finish(&gPipeRing,gPipeOutputTicket);
    gPipeOutputBusy=false;__atomic_store_n(&gPipeCommitting,false,__ATOMIC_RELEASE);gPipeOutput={};
    if(status || !finished) {
        OSAddAtomic64(1,&gPipeOutputsRejected);OSAddAtomic64(1,&gRelayFailures);
        gRelayMode=0;nvPipeStopLocked();
    } else { OSAddAtomic64(1,&gPipeOutputsDone);OSAddAtomic64(1,&gRelayCompleted); }
    IOLockWakeup(gRelayLock,&gPipeRing,false);IOLockUnlock(gRelayLock);
    nvTraceEvent(NVT_DONE_END,args->scalarInput[0],args->scalarInput[1],0,0,status || !finished);
    nvTraceSlow(traceStarted,args->scalarInput[0],args->scalarInput[1]);
    return status || !finished ? kIOReturnError : kIOReturnSuccess;
}
static bool nvPipePresent(NVDisplayPipe *pipe,NVAccel *a,IOService *fb,unsigned head,IOSurface *surface) {
    uint64_t txn=__atomic_add_fetch(&gNvTraceTransaction,1,__ATOMIC_RELAXED);
    nvTraceEvent(NVT_PRESENT,0,txn);
    IOLock *lock=nvRelayLock();if(!lock)return false;
    IOLockLock(lock);
    int mode=gRelayMode;
    if(mode!=NVPIPE_CAPTURE && mode!=NVPIPE_DISPLAY) {
        bool keep=gPipeCommitting;IOLockUnlock(lock);return keep;
    }
    bool permitted=gRelayClient && !gRelayClosing && gPipeConfigured && !head &&
        gNvHeadsPiped==1u && !gCntSurfMarks && pipe && a && fb && surface &&
        gRelayClient->owner==a && fb==gPipeFramebuffer;
    if(!permitted) { IOLockUnlock(lock);return false; }
    if(gPipeSnapshotBusy) { OSAddAtomic64(1,&gRelayBusyDrops);IOLockUnlock(lock);return true; }
    SnapshotTicket ticket={};
    uint64_t dropped=gPipeRing.dropped;
    if(!snapshot_begin(&gPipeRing,&ticket)) { IOLockUnlock(lock);return mode==NVPIPE_DISPLAY; }
    OSAddAtomic64((SInt64)(gPipeRing.dropped-dropped),&gPipeCoalesced);
    gPipeSnapshotBusy=true;
    uint64_t traceSession=gPipeSession;
    nvTraceEvent(NVT_ADMIT,traceSession,ticket.sequence,txn,0,0,ticket.slot);
    IOLockUnlock(lock);
    uint64_t started=mach_absolute_time();
    NVRelayConfig current={};
    bool success=nvRelayConfig(a,&current) && nvPipeGeometryMatches(&current) &&
        surface->getWidth()==current.width && surface->getHeight()==current.height &&
        surface->getBytesPerRow()==current.pitch && surface->getPixelFormat()==current.format;
    if(success) {
        nvTraceEvent(NVT_READY_BEGIN,traceSession,ticket.sequence);
        nvSurfWaitReady(surface->getSurfaceID());
        nvTraceEvent(NVT_READY_END,traceSession,ticket.sequence);
        success=nvAccelSurfCopyReady(surface,head);
        nvTraceEvent(NVT_SOURCE_CHECK,traceSession,ticket.sequence,0,0,!success);
    }
    if(success) {
        nvTraceEvent(NVT_MAP_BEGIN,traceSession,ticket.sequence);
        IOMemoryDescriptor *md=surface->getMemoryDescriptor();
        const void *src=md ? pipe->iopMapSurface(surface->getSurfaceID(),md,current.bytes) : nullptr;
        void *dst=gPipeSnapshots[ticket.slot]->getBytesNoCopy();
        success=src && dst;
        nvTraceEvent(NVT_MAP_END,traceSession,ticket.sequence,0,0,!success);
        if(success) {
            /* Kernel bcopy cannot outlive this call. No source lease is ever
             * transferred to the helper, including on helper crash or timeout. */
            nvTraceEvent(NVT_COPY_BEGIN,traceSession,ticket.sequence,current.bytes);
            bcopy(src,dst,current.bytes);
            nvTraceEvent(NVT_COPY_END,traceSession,ticket.sequence);
        }
    }
    uint64_t elapsed=0;absolutetime_to_nanoseconds(mach_absolute_time()-started,&elapsed);
    OSAddAtomic64((SInt64)elapsed,&gPipeSnapshotNs);
    IOLockLock(lock);
    if(elapsed>(uint64_t)gPipeSnapshotMaxNs)gPipeSnapshotMaxNs=(SInt64)elapsed;
    bool active=success && gRelayClient && !gRelayClosing && gRelayMode==mode;
    if(!active) { gRelayMode=0;nvPipeStopLocked(); }
    dropped=gPipeRing.dropped;
    bool published=snapshot_publish(&gPipeRing,ticket);
    OSAddAtomic64((SInt64)(gPipeRing.dropped-dropped),&gPipeCoalesced);
    nvTraceEvent(NVT_PUBLISH,traceSession,ticket.sequence,gPipeRing.dropped-dropped,elapsed,!published,ticket.slot);
    gPipeSnapshotBusy=false;
    if(published) { OSAddAtomic64(1,&gPipeSnapshotsDone);OSAddAtomic64(1,&gRelayRequests); }
    bool keep=gPipeCommitting;
    IOLockWakeup(lock,&gPipeRing,false);IOLockUnlock(lock);
    nvTraceSlow(started,traceSession,ticket.sequence);
    return (published && mode==NVPIPE_DISPLAY) || keep;
}
