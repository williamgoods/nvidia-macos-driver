/* Kernel-owned CPU snapshots -> independent NVIDIA copy/presentation.
 * No asynchronous GPU ever reads the WindowServer source in this revision. */
#include "relay-runtime.h"
#include "nv_pipeline_abi.h"
#include "pipeline-build-pin.h"
#include "gpu-transfer.h"
#include "trace-abi.h"
#include "park-refresh.h"
#include "refresh-pacing.h"

static kern_return_t traceControl(io_connect_t connection,unsigned command,uint64_t session,uint64_t sequence) {
    uint64_t input[]={command,session,sequence};
    return IOConnectCallScalarMethod(connection,NVTRACE_CONTROL,input,3,NULL,NULL);
}
static NSDictionary *readKernelTrace(io_connect_t connection) {
    kern_return_t frozen=traceControl(connection,NVT_FREEZE,0,0);
    for(unsigned retry=0;frozen==kIOReturnBusy && retry<100;++retry) {
        usleep(1000);frozen=traceControl(connection,NVT_FREEZE,0,0);
    }
    NSMutableArray *records=[NSMutableArray array];NVTraceBatch batch={0};
    uint64_t cursor=0;double deadline=nowSeconds()+3;kern_return_t result=KERN_SUCCESS;
    do {
        size_t bytes=sizeof(batch);memset(&batch,0,sizeof(batch));
        result=IOConnectCallMethod(connection,NVTRACE_READ,&cursor,1,NULL,0,NULL,NULL,&batch,&bytes);
        if(result==kIOReturnBusy) { usleep(1000);continue; }
        if(result || bytes!=sizeof(batch) || batch.version!=NVTRACE_VERSION || batch.count>NVTRACE_BATCH ||
           batch.nextCursor<cursor || batch.nextCursor>batch.next) { result=kIOReturnBadArgument;break; }
        for(unsigned i=0;i<batch.count;++i) {
            NVTraceRecord *r=&batch.records[i];
            [records addObject:@{@"id":@(r->id),@"tick":@(r->tick),@"session":@(r->session),
                @"sequence":@(r->sequence),@"arg0":@(r->arg0),@"arg1":@(r->arg1),
                @"kind":@(r->kind),@"status":@(r->status),@"snapshotSlot":@(r->slot),@"targetSlot":@(r->target)}];
        }
        cursor=batch.nextCursor;
        if(cursor==batch.next)break;
    } while(nowSeconds()<deadline);
    mach_timebase_info_data_t tb={0};mach_timebase_info(&tb);
    return @{@"version":@(batch.version),@"state":@(batch.state),@"lost":@(batch.lost),
        @"oldest":@(batch.oldest),@"next":@(batch.next),@"triggerSequence":@(batch.triggerSequence),
        @"freezeResult":@(frozen),@"readResult":@(result),@"complete":@(!frozen && !result && (batch.state&4u) && cursor==batch.next && batch.version==NVTRACE_VERSION),
        @"timebaseNumer":@(tb.numer),@"timebaseDenom":@(tb.denom),@"records":records};
}

static BOOL fileMatches(const char *path,const char *expected) {
    NSData *d=[NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]];
    if(!d || d.length>UINT32_MAX)return NO;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];CC_SHA256(d.bytes,(CC_LONG)d.length,digest);
    char hex[65];for(unsigned i=0;i<sizeof(digest);++i)snprintf(hex+i*2,3,"%02x",digest[i]);
    return !strcmp(hex,expected);
}
static kern_return_t pipelineMode(io_connect_t connection,unsigned value) {
    /* A display transaction may be inside its synchronous snapshot. Wait only
     * at mode transitions; normal output consumption never waits on that copy. */
    double deadline=nowSeconds()+2;
    kern_return_t result;
    do {
        result=mode(connection,value);
        if(result!=kIOReturnBusy)return result;
        usleep(1000);
    } while(!stopRequested() && nowSeconds()<deadline);
    return result;
}
/* The NVIDIA framebuffer republishes this bound on every mode switch. */
static uint64_t displayPeriodNs(void) {
    io_service_t fb=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("NVRMNVDAFramebuffer"));
    if(!fb)return 0;
    uint64_t bound=0;
    CFTypeRef value=IORegistryEntryCreateCFProperty(fb,CFSTR("NVRMFlipWaitUs"),kCFAllocatorDefault,0);
    if(value && CFGetTypeID(value)==CFNumberGetTypeID()) {
        long long number=0;
        if(CFNumberGetValue((CFNumberRef)value,kCFNumberLongLongType,&number) && number>0)bound=(uint64_t)number;
    }
    if(value)CFRelease(value);
    IOObjectRelease(fb);
    return nvpace_period_ns(bound);
}
static kern_return_t pacedScheduling(uint64_t periodNs) {
    NVPacePolicy pace=nvpace_policy(periodNs);
    mach_timebase_info_data_t tb={0};mach_timebase_info(&tb);
    thread_time_constraint_policy_data_t p={
        (uint32_t)(pace.periodNs*tb.denom/tb.numer),
        (uint32_t)(pace.computationNs*tb.denom/tb.numer),
        (uint32_t)(pace.constraintNs*tb.denom/tb.numer),TRUE};
    thread_t self=mach_thread_self();
    kern_return_t result=thread_policy_set(self,THREAD_TIME_CONSTRAINT_POLICY,(thread_policy_t)&p,THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    mach_port_deallocate(mach_task_self(),self);return result;
}
static int64_t unparkedCount(void) {
    int64_t value=-1;size_t n=sizeof(value);
    return sysctlbyname("debug.nvaccel_vm_unparked",&value,&n,NULL,0) ? -1 : value;
}
static void parkLog(const char *text,unsigned long long a,unsigned long long b) {
    time_t now=time(NULL);struct tm local;char stamp[32]="";
    if(localtime_r(&now,&local))strftime(stamp,sizeof(stamp),"%Y-%m-%d %H:%M:%S",&local);
    fprintf(stderr,"%s park-refresh: %s (%llu, %llu)\n",stamp,text,a,b);
}
/* The plugin's normal blocking publication: under the family lock the kernel makes
 * the same retained allocation active again (never a new one) and marks the GPU
 * copy current. Only called for a target whose GPU write has completed. */
static BOOL republishTarget(TransferAPI *api,uint64_t surfaceID,NVParkState *park,unsigned slot) {
    int64_t before=unparkedCount();
    int result=api->dirty((uint32_t)surfaceID,0);
    int64_t after=unparkedCount();
    BOOL restored=!result && before>=0 && after>before;
    nvpark_refreshed(park,slot,!result,restored);
    if(result)parkLog("publication refused for target; kernel check decides",slot,(unsigned)result);
    else if(restored)parkLog("restored parked target before completion",slot,(unsigned long long)(after-before));
    return !result;
}
/* After the kernel refused a completion it has already finished that lease and
 * stopped the pipeline. Republish all targets, register the same surfaces again
 * (the kernel repeats every binding check) and resume the previous mode. */
static BOOL recoverRefusedOutput(io_connect_t connection,TransferAPI *api,uint64_t *ids,NVParkState *park,unsigned resumeMode) {
    for(unsigned i=0;i<NVRELAY_TARGETS;++i)if(!republishTarget(api,ids[i],park,i))return NO;
    double deadline=nowSeconds()+0.5;kern_return_t kr;
    do {
        kr=IOConnectCallScalarMethod(connection,NVRELAY_TARGET_IDS,ids,NVRELAY_TARGETS,NULL,NULL);
        if(kr!=kIOReturnBusy)break;
        usleep(500);
    } while(!stopRequested() && nowSeconds()<deadline);
    if(kr || pipelineMode(connection,resumeMode))return NO;
    nvpark_recovered(park);
    return YES;
}
typedef struct { mach_vm_address_t address; mach_vm_size_t length; nvk_buffer buffer; } OwnedSnapshot;
typedef struct {
    uint64_t sequence; unsigned snapshot,target,displaying;
    double received,gpuMs,commitMs,nextEntered,transferEntered,transferEnded,doneEntered,doneReturned;
    TransferTiming timing; RelayGpuTrace device;
} PipeTrace;

int main(int argc,char **argv) { @autoreleasepool {
    if(geteuid()!=0 || argc!=3) { fprintf(stderr,"Expected root, duration 0 or 5–120 seconds, report path.\n");return 2; }
    char *end=NULL;errno=0;double duration=strtod(argv[1],&end);
    if(errno || end==argv[1] || *end || !isfinite(duration) || (duration!=0 && (duration<5 || duration>120)))return 2;
    BOOL continuous=duration==0;
    BOOL shortWaitRequested=getenv("NVWAIT_SHORT_SLEEP") && !strcmp(getenv("NVWAIT_SHORT_SLEEP"),"1");
    BOOL shortWaitActive=NO;
    if(!pluginMatches() || !fileMatches("/Library/Extensions/NVAccel.kext/Contents/MacOS/NVAccel",NVPIPE_KERNEL_SHA256)) {
        fprintf(stderr,"Pinned plugin/kernel mismatch; no relay configuration changed.\n");return 3;
    }
    if(!prepareStopSignals())return 3;
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("NVAccel"));
    io_connect_t connection=IO_OBJECT_NULL;
    kern_return_t kr=service ? IOServiceOpen(service,mach_task_self(),NVRELAY_CLIENT_TYPE,&connection) : kIOReturnNotFound;
    if(service)IOObjectRelease(service);
    if(kr) { fprintf(stderr,"Cannot open exclusive root frame bridge: 0x%x\n",kr);return 4; }
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE,0);
    OwnedSnapshot snapshots[NVPIPE_SLOTS]={0};
    IOSurfaceRef targets[NVRELAY_TARGETS]={0};
    nvk_buffer targetBuffers[NVRELAY_TARGETS]={0};
    NSMutableArray *textures=[NSMutableArray array];
    TransferAPI api={0};nvk_queue queue={0};nvk_buffer readback={0};
    NVRelayConfig geometry={0};NVPipeConfig cfg={0};
    BOOL queueReady=NO,displaying=NO,succeeded=NO,leaseActive=NO,uncertainGpu=NO;
    BOOL traceEnabled=NO,traceTriggered=NO;NSDictionary *kernelTrace=@{};
    NVPipeOutput packet={0};
    NVParkState park;nvpark_init(&park,NVRELAY_TARGETS);uint64_t ids[NVRELAY_TARGETS]={0};
    uint64_t pacedPeriodNs=0,pacingChanges=0,pacingFailures=0;double pacingCheckedAt=0;
    unsigned verified=0,frames=0;double start=nowSeconds(),displayStart=0;
    double gpuSum=0,gpuMax=0,lastPacketAt=0,idleAt=0;int64_t idleFrames=0;
    int priorLatch=-1,latchResult=ENOTSUP,restoreLatchResult=0;
    BOOL latchChanged=NO,realtimeAttempted=NO; kern_return_t realtimeResult=KERN_NOT_SUPPORTED;
    BOOL realtime=getenv("NYXT_RELAY_REALTIME") && !strcmp(getenv("NYXT_RELAY_REALTIME"),"1");
    BOOL defer=getenv("NYXT_RELAY_DEFER_LATCH") && !strcmp(getenv("NYXT_RELAY_DEFER_LATCH"),"1");
    NSString *failure=nil,*boost=@"not_initialized";
    PipeTrace *trace=continuous ? NULL : calloc(20000,sizeof(*trace));unsigned traceCount=0;
    do {
        size_t size=sizeof(geometry);
        kr=IOConnectCallStructMethod(connection,NVRELAY_CONFIG,NULL,0,&geometry,&size);
        if(kr || geometry.abi!=NVRELAY_ABI || !(geometry.flags&NVPIPE_CAPABILITY) || !(geometry.flags&1) ||
           geometry.targets!=NVRELAY_TARGETS || !nvrelay_geometry_valid(geometry.width,geometry.height,geometry.pitch,geometry.bytes)) {
            failure=@"Loaded kernel lacks compatible owned-snapshot pipeline";break;
        }
        size=sizeof(cfg);kr=IOConnectCallStructMethod(connection,NVPIPE_CONFIG,NULL,0,&cfg,&size);
        if(kr || cfg.abi!=NVPIPE_ABI || cfg.slots!=NVPIPE_SLOTS || cfg.bytes!=geometry.bytes || !cfg.session) {
            failure=@"Cannot configure bounded kernel snapshots";break;
        }
        if(traceControl(connection,NVT_ENABLE_RESET,cfg.session,0)) { failure=@"Kernel diagnostic recorder unavailable";break; }
        traceEnabled=YES;
        id<MTLDevice> nv=nil;
        for(id<MTLDevice> d in MTLCopyAllDevices())if([d.name containsString:@"NVIDIA"])nv=d;
        if(!nv) { failure=@"NVIDIA transfer device unavailable";break; }
        void *driver=dlopen("/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",RTLD_NOW|RTLD_LOCAL|RTLD_NOLOAD);
        if(!driver || !loadAPI(driver,&api) || api.queueCreate(&queue)) { failure=@"Transfer backend unavailable";break; }
        queueReady=YES;
        gRefreshClock=dlsym(driver,"nvmtl_vk_clock_refresh");
        gFenceWaitStats=dlsym(driver,"nvmtl_vk_submit_wait_stats");
        if(!gFenceWaitStats || nvwait_version()!=1) { failure=@"Wait diagnostic interfaces unavailable";break; }
        if(shortWaitRequested) {
            const char *backend="/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib";
            if(!fileMatches(backend,"90913f3c71aebe0648bdc6c69932bd4baf64a436edb528ac2c8f87fa568d0ff2")) {
                failure=@"Pinned NVK wait call site changed";break;
            }
            void *nvk=dlopen(backend,RTLD_NOW|RTLD_LOCAL|RTLD_NOLOAD);
            void *entry=nvk ? dlsym(nvk,"vkGetInstanceProcAddr") : NULL;
            if(!entry && nvk)entry=dlsym(nvk,"vk_icdGetInstanceProcAddr");
            Dl_info image={0};
            if(!entry || !dladdr(entry,&image) || !image.dli_fname || strcmp(image.dli_fname,backend)) {
                failure=@"Cannot identify the pinned NVK image for wait policy";break;
            }
            nvwait_set_short_policy((uintptr_t)image.dli_fbase+0x144eceu,1);shortWaitActive=YES;
        }
        boost=[NSString stringWithUTF8String:getenv("NVRM_610_BOOST") ?: "default"];
        api.inflight=api.inflightNew();
        if(!api.inflight || api.createBuffer(geometry.bytes,1,&readback) || !readback.map) { failure=@"Verification allocation failed";break; }
        for(unsigned i=0;i<NVPIPE_SLOTS;++i) {
            kr=IOConnectMapMemory64(connection,NVPIPE_MAP_BASE+i,mach_task_self(),&snapshots[i].address,&snapshots[i].length,kIOMapAnywhere);
            if(kr || snapshots[i].length<geometry.bytes) { failure=@"Kernel snapshot mapping failed";break; }
            int imported=api.importHost((void *)snapshots[i].address,geometry.bytes,&snapshots[i].buffer);
            if(mprotect((void *)snapshots[i].address,snapshots[i].length,PROT_READ)) { failure=@"Cannot protect snapshot mapping read-only";break; }
            if(imported) { failure=@"Direct snapshot host-page import failed; no writable staging fallback";break; }
        }
        if(failure)break;
        for(unsigned i=0;i<NVRELAY_TARGETS;++i) {
            targets[i]=IOSurfaceCreate((__bridge CFDictionaryRef)@{
                (__bridge NSString *)kIOSurfaceWidth:@(geometry.width),(__bridge NSString *)kIOSurfaceHeight:@(geometry.height),
                (__bridge NSString *)kIOSurfaceBytesPerElement:@4,(__bridge NSString *)kIOSurfaceBytesPerRow:@(geometry.pitch),
                (__bridge NSString *)kIOSurfacePixelFormat:@(geometry.format),(__bridge NSString *)kIOSurfaceAllocSize:@(geometry.bytes)});
            MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:geometry.width height:geometry.height mipmapped:NO];
            td.storageMode=MTLStorageModeShared;td.usage=MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget;
            id<MTLTexture> texture=targets[i] ? [nv newTextureWithDescriptor:td iosurface:targets[i] plane:0] : nil;
            BOOL vram=NO;Ivar flag=texture ? class_getInstanceVariable(object_getClass(texture),"_vramOn") : NULL;
            if(flag)memcpy(&vram,(char *)(__bridge void *)texture+ivar_getOffset(flag),sizeof(vram));
            if(!vram || !readBuffer(texture,"_vramBuf",&targetBuffers[i]) || targetBuffers[i].size<geometry.bytes) {
                failure=@"Target is not matching NVIDIA private display VRAM";break;
            }
            [textures addObject:texture];ids[i]=IOSurfaceGetID(targets[i]);
            if(api.fillBuffer(&queue,&targetBuffers[i],0,geometry.bytes,0)) { uncertainGpu=YES;failure=@"Output target initialization completion uncertain";break; }
            if(api.dirty((uint32_t)ids[i],0)) { failure=@"Cannot publish initialized output target";break; }
        }
        if(failure)break;
        kr=IOConnectCallScalarMethod(connection,NVRELAY_TARGET_IDS,ids,NVRELAY_TARGETS,NULL,NULL);
        if(kr || pipelineMode(connection,NVPIPE_CAPTURE)) { failure=@"Cannot begin bounded snapshot verification";break; }
        installStopHandlers();
        fprintf(stderr,"Owned-snapshot capture verification started; original CPU output retained.\n");
        while(!stopRequested() && (continuous || nowSeconds()-start<duration+30)) { @autoreleasepool {
            if(!displaying && verified>=12) {
                kr=pipelineMode(connection,NVPIPE_DISPLAY);
                if(kr) { failure=@"Cannot activate independent output consumer";break; }
                displaying=YES;displayStart=nowSeconds();
                if(realtime && [boost isEqualToString:@"hold"]) {
                    pacedPeriodNs=displayPeriodNs();pacingCheckedAt=nowSeconds();
                    realtimeAttempted=YES;realtimeResult=pacedScheduling(pacedPeriodNs);
                }
                if(defer) {
                    size_t n=sizeof(priorLatch);
                    if(sysctlbyname("debug.nvrmfb_flip_latch",&priorLatch,&n,NULL,0))latchResult=errno;
                    else if(priorLatch==1) {
                        int value=2;latchResult=sysctlbyname("debug.nvrmfb_flip_latch",NULL,NULL,&value,sizeof(value)) ? errno : 0;
                        latchChanged=latchResult==0;
                    } else latchResult=priorLatch==2 ? 0 : EINVAL;
                }
                fprintf(stderr,"OWNED SNAPSHOT PIPELINE DISPLAY ENABLED ABI 3 session %llu\n",(unsigned long long)cfg.session);
            }
            if(!continuous && displaying && nowSeconds()-displayStart>=duration) { succeeded=YES;break; }
            if(realtimeAttempted && realtimeResult==KERN_SUCCESS && nowSeconds()-pacingCheckedAt>=2) {
                uint64_t observed=displayPeriodNs();pacingCheckedAt=nowSeconds();
                if(nvpace_changed(pacedPeriodNs,observed)) {
                    /* A refused update keeps the previous valid real-time policy. */
                    if(pacedScheduling(observed)==KERN_SUCCESS) {
                        parkLog("transfer period follows display mode, ns",(unsigned long long)pacedPeriodNs,(unsigned long long)observed);
                        pacedPeriodNs=observed;++pacingChanges;
                    } else ++pacingFailures;
                }
            }
            uint64_t next[]={cfg.session,250};size=sizeof(packet);memset(&packet,0,sizeof(packet));
            double nextEntered=nowSeconds();
            kr=IOConnectCallMethod(connection,NVPIPE_NEXT_OUTPUT,next,2,NULL,0,NULL,NULL,&packet,&size);
            double nextReturned=nowSeconds();
            if(kr==kIOReturnTimeout) {
                int active=-1;size_t n=sizeof(active);
                if(sysctlbyname("debug.nvaccel_relay_mode",&active,&n,NULL,0) || active!=(displaying ? NVPIPE_DISPLAY : NVPIPE_CAPTURE)) {
                    failure=@"Kernel pipeline stopped or entered fallback";break;
                }
                NVRelayConfig current={0};n=sizeof(current);
                if(IOConnectCallStructMethod(connection,NVRELAY_CONFIG,NULL,0,&current,&n) ||
                   current.width!=geometry.width || current.height!=geometry.height || current.pitch!=geometry.pitch ||
                   current.bytes!=geometry.bytes || current.format!=geometry.format) { failure=@"Display mode changed";break; }
                if(lastPacketAt && nowSeconds()-lastPacketAt>2) {
                    int64_t count=0;n=sizeof(count);
                    if(!sysctlbyname("debug.nvaccel_iop_ok",&count,&n,NULL,0)) {
                        if(!idleAt) { idleAt=nowSeconds();idleFrames=count; }
                        else if(nowSeconds()-idleAt>1 && count-idleFrames>4) { failure=@"Active compositor no longer produces compatible snapshots";break; }
                    }
                }
                continue;
            }
            if(kr || packet.session!=cfg.session || !packet.sequence || packet.snapshotSlot>=NVPIPE_SLOTS ||
               packet.targetSlot>=NVRELAY_TARGETS || packet.bytes!=geometry.bytes || packet.width!=geometry.width ||
               packet.height!=geometry.height || packet.pitch!=geometry.pitch || packet.format!=geometry.format ||
               packet.displaying!=(unsigned)displaying) { failure=@"Invalid output lease packet";break; }
            leaseActive=YES;lastPacketAt=nextReturned;idleAt=0;
            int refreshTarget=nvpark_lease(&park,nextReturned,packet.targetSlot);
            PipeTrace *sample=trace && traceCount<20000 ? &trace[traceCount++] : NULL;
            if(sample) { sample->sequence=packet.sequence;sample->snapshot=packet.snapshotSlot;sample->target=packet.targetSlot;sample->displaying=displaying;sample->received=lastPacketAt;sample->nextEntered=nextEntered; }
            TransferTiming timing={0};RelayGpuTrace deviceTrace={0};double began=nowSeconds();
            unsigned status=diagnosticTransfer(&api,&queue,&snapshots[packet.snapshotSlot].buffer,
                &targetBuffers[packet.targetSlot],geometry.bytes,&timing,&deviceTrace,cfg.session,packet.sequence)!=0;
            double transferEnded=nowSeconds();double elapsed=(transferEnded-began)*1000;
            if(!traceTriggered && elapsed>(double)nvpace_policy(pacedPeriodNs).periodNs/1e6) {
                traceTriggered=traceControl(connection,NVT_TRIGGER_CAPTURE,cfg.session,packet.sequence)==KERN_SUCCESS;
            }
            if(sample) { sample->transferEntered=began;sample->transferEnded=transferEnded;sample->device=deviceTrace; }
            if(status) { uncertainGpu=YES;failure=@"GPU transfer completion uncertain; output lease quarantined";break; }
            if(!displaying) {
                status=transfer(&api,&queue,&targetBuffers[packet.targetSlot],&readback,geometry.bytes)!=0;
                if(status) { uncertainGpu=YES;failure=@"GPU readback completion uncertain; output lease quarantined";break; }
                if(memcmp((void *)snapshots[packet.snapshotSlot].address,readback.map,geometry.bytes))status=1;
                else ++verified;
            }
            /* The target is completely rewritten and its GPU work has finished. */
            if(refreshTarget && !status)republishTarget(&api,ids[packet.targetSlot],&park,packet.targetSlot);
            uint64_t done[]={cfg.session,packet.sequence,packet.snapshotSlot,packet.targetSlot,status};
            double commit=nowSeconds();kr=IOConnectCallScalarMethod(connection,NVPIPE_OUTPUT_DONE,done,5,NULL,NULL);
            double doneReturned=nowSeconds();
            if(sample) { sample->gpuMs=elapsed;sample->commitMs=(doneReturned-commit)*1000;sample->timing=timing;sample->doneEntered=commit;sample->doneReturned=doneReturned; }
            /* Only a valid accepted completion releases the kernel lease. If the
             * reply is rejected, leave mappings alive through process termination. */
            if(kr) {
                int active=-1;size_t n=sizeof(active);
                BOOL stopped=!sysctlbyname("debug.nvaccel_relay_mode",&active,&n,NULL,0) && active==0;
                if(!nvpark_may_recover(&park,nowSeconds(),kr==kIOReturnError,!status,stopped) ||
                   !recoverRefusedOutput(connection,&api,ids,&park,displaying ? NVPIPE_DISPLAY : NVPIPE_CAPTURE)) {
                    failure=@"Output completion rejected; retain leased resources until exit";break;
                }
                /* kIOReturnError is returned only after the kernel finished this lease. */
                parkLog("recovered after refused completion; frame dropped",packet.sequence,park.recoveries);
                leaseActive=NO;continue;
            }
            leaseActive=NO;
            if(status) { failure=@"Full snapshot image verification failed";break; }
            if(displaying) { ++frames;gpuSum+=elapsed;if(elapsed>gpuMax)gpuMax=elapsed; }
        }}
        if(!succeeded && !failure)failure=stopRequested() ? @"Stopped" : @"Pipeline deadline reached";
    } while(0);
    double displayEnded=nowSeconds();
    if(realtimeAttempted && realtimeResult==KERN_SUCCESS)transferScheduling(NO);
    mode(connection,0); /* Stops admissions and drops only unclaimed pending snapshots. */
    if(traceEnabled)kernelTrace=readKernelTrace(connection);
    if(latchChanged) { int current=-1;size_t n=sizeof(current);
        if(sysctlbyname("debug.nvrmfb_flip_latch",&current,&n,NULL,0))restoreLatchResult=errno;
        else if(current==2)restoreLatchResult=sysctlbyname("debug.nvrmfb_flip_latch",NULL,NULL,&priorLatch,sizeof(priorLatch)) ? errno : 0;
    }
    if(!leaseActive && !uncertainGpu) {
        for(unsigned i=0;i<NVPIPE_SLOTS;++i) {
            if(snapshots[i].buffer.buf)api.destroyBuffer(&snapshots[i].buffer);
            if(snapshots[i].address)IOConnectUnmapMemory64(connection,NVPIPE_MAP_BASE+i,mach_task_self(),snapshots[i].address);
        }
    }
    IOServiceClose(connection); /* Keeps busy leases quarantined; homes output on clean drain. */
    if(!leaseActive && !uncertainGpu) {
        if(readback.buf)api.destroyBuffer(&readback);
        if(api.inflight)api.inflightFree(api.inflight);
        if(queueReady)api.queueDestroy(&queue);
        [textures removeAllObjects];
        for(unsigned i=0;i<NVRELAY_TARGETS;++i)if(targets[i])CFRelease(targets[i]);
    }
    NSMutableArray *rows=[NSMutableArray array];
    for(unsigned i=0;i<traceCount;++i) { PipeTrace *t=&trace[i];
        NSMutableArray *waitEvents=[NSMutableArray array];
        for(unsigned j=0;j<t->device.waits.count;++j) {
            NVWaitEvent *e=&t->device.waits.events[j];Dl_info image={0};
            BOOL found=e->caller && dladdr((const void *)(uintptr_t)e->caller,&image);
            [waitEvents addObject:@{@"kind":@(e->kind),@"beginNs":@(e->beginNs),@"endNs":@(e->endNs),
                @"requestedUs":@(e->requestedUs),@"result":@(e->result),@"errno":@(e->error),
                @"callerImage":found && image.dli_fname ? [NSString stringWithUTF8String:image.dli_fname] : @"unknown",
                @"callerOffset":@(found ? e->caller-(uintptr_t)image.dli_fbase : 0)}];
        }
        [rows addObject:@{
        @"sequence":@(t->sequence),@"snapshotSlot":@(t->snapshot),@"targetSlot":@(t->target),@"displaying":@(t->displaying),
        @"received":@(t->received),@"gpuMs":@(t->gpuMs),@"commitMs":@(t->commitMs),
        @"nextEntered":@(t->nextEntered),@"transferEntered":@(t->transferEntered),@"transferEnded":@(t->transferEnded),
        @"doneEntered":@(t->doneEntered),@"doneReturned":@(t->doneReturned),
        @"waitDiagnostics":@{@"fenceStatsValid":@(t->device.fenceStatsValid),@"fenceWaitCount":@(t->device.fenceCount),
            @"fenceWaitMs":@(t->device.fenceWaitMs),@"yieldCount":@(t->device.waits.yieldCount),
            @"policySleepCount":@(t->device.waits.policySleeps),
            @"sleepCount":@(t->device.waits.sleepCount),@"yieldTotalMs":@((double)t->device.waits.yieldNs/1e6),
            @"sleepTotalMs":@((double)t->device.waits.sleepNs/1e6),@"maxYieldMs":@((double)t->device.waits.maxYieldNs/1e6),
            @"maxSleepMs":@((double)t->device.waits.maxSleepNs/1e6),@"slowEventsDiscarded":@(t->device.waits.dropped),
            @"slowEvents":waitEvents},
        @"deviceTiming":@{@"valid":@(t->device.durationValid),@"deviceIntervalMs":@(t->device.deviceMs),
            @"calibrationCallMs":@(t->device.refreshMs),@"rawQueryValid":@(t->device.raw.valid),
            @"startTick":@(t->device.raw.start_tick),@"endTick":@(t->device.raw.end_tick),
            @"hostBeforeNs":@(t->device.raw.host_before_ns),@"hostAfterNs":@(t->device.raw.host_after_ns),
            @"clockTick":@(t->device.raw.clock.gpu_tick),@"clockUptimeNs":@(t->device.raw.clock.uptime_ns),
            @"clockUncertaintyNs":@(t->device.raw.clock.uncertainty_ns),@"validBits":@(t->device.raw.clock.valid_bits),
            @"periodNs":@(t->device.raw.clock.period_ns)},
        @"commandBeginMs":@(t->timing.beginMs),@"encodeMs":@(t->timing.encodeMs),
        @"submitBeginMs":@(t->timing.submitBeginMs),@"submitFinishMs":@(t->timing.submitFinishMs),@"threadCpuMs":@(t->timing.cpuMs)}]; }
    free(trace);
    struct timeval boot={0};size_t bootSize=sizeof(boot);
    int bootRead=sysctlbyname("kern.boottime",&boot,&bootSize,NULL,0);
    NSDictionary *report=@{@"revision":@"owned-kernel-snapshot-refresh-pacing-1",@"pipelineABI":@(cfg.abi),@"legacyABI":@(geometry.abi),
        @"shortWaitRequested":@(shortWaitRequested),@"shortWaitActive":@(shortWaitActive),
        @"waitPolicy":shortWaitActive ? @"50us_sleep_at_pinned_nvk_backoff" : @"original_yield_backoff",
        @"helperPid":@(getpid()),@"bootTimeAvailable":@(bootRead==0),@"bootSeconds":@(boot.tv_sec),@"bootMicroseconds":@(boot.tv_usec),
        @"gpuClockRefreshSymbolAvailable":@(gRefreshClock!=NULL),
        @"kernelTrace":kernelTrace,@"kernelTraceEnabled":@(traceEnabled),
        @"deviceTimingLimitation":@"GPU command interval, not pure copy engine time; invalid calibration means unavailable, never synthesize timestamps.",
        @"traceClock":@"NSProcessInfo.systemUptime",@"traceCapacity":@20000,@"traceCount":@(traceCount),
        @"session":@(cfg.session),@"continuous":@(continuous),@"success":@(succeeded),@"failure":failure ?: @"",
        @"stopSignal":@(__atomic_load_n(&gStopSignal,__ATOMIC_RELAXED)),@"verifiedCaptureFrames":@(verified),
        @"relayFrames":@(frames),@"relaySeconds":@(displayStart ? displayEnded-displayStart : 0),
        @"meanGpuTransferMs":@(frames ? gpuSum/frames : 0),@"maxGpuTransferMs":@(gpuMax),@"frameTrace":rows,
        @"sourceKind":@"kernel_owned_synchronous_CPU_snapshot",@"readOnlySourceMappings":@YES,@"stagedSourceCount":@0,
        @"leaseActiveAtExit":@(leaseActive),@"uncertainGpuAtExit":@(uncertainGpu),@"effectiveBoostPolicy":boost,
        @"realtimePolicyResult":@(realtimeResult),@"deferredLatchResult":@(latchResult),@"restoredLatchResult":@(restoreLatchResult),
        @"pacing":@{@"displayPeriodNs":@(pacedPeriodNs),@"appliedPeriodNs":@(nvpace_policy(pacedPeriodNs).periodNs),
            @"computationNs":@(nvpace_policy(pacedPeriodNs).computationNs),@"constraintNs":@(nvpace_policy(pacedPeriodNs).constraintNs),
            @"source":pacedPeriodNs ? @"NVRMFlipWaitUs" : @"fixed_120hz_fallback",@"changes":@(pacingChanges),@"failures":@(pacingFailures)},
        @"parkRefresh":@{@"idleGapSeconds":@(NVPARK_IDLE_GAP_SECONDS),@"idleMarks":@(park.idleMarks),
            @"refreshes":@(park.refreshes),@"restoredParked":@(park.restored),@"refreshFailures":@(park.refreshFailures),
            @"recoveries":@(park.recoveries),@"recoveryRefusals":@(park.recoveryRefusals)},
        @"width":@(geometry.width),@"height":@(geometry.height)};
    NSData *data=[NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted error:nil];
    [data writeToFile:[NSString stringWithUTF8String:argv[2]] atomically:YES];
    fprintf(stderr,"%s\n",[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding].UTF8String);
    if(leaseActive || uncertainGpu) { fflush(stderr);_exit(1); } /* Avoid ARC freeing uncertain in-flight resources. */
    return succeeded ? 0 : 1;
}}
