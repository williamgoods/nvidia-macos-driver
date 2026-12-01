/* Private local trial: AMD composition -> root-owned GPU transfer -> NVIDIA scanout.
 * No helper is started at boot. Mode 0 preserves the existing CPU copy path.
 * Only the root helper can map sources; it removes CPU write permission immediately after GPU page registration.
 * No user receives kernel pointers. Ordinary processes cannot open this client.
 */
#ifndef NMX_ACCEL
#include <IOKit/IOUserClient.h>
#include <sys/kauth.h>
#include "trace-kernel.h"
#include "nv_pipeline_abi.h"
static void nvPipeInstallSysctl(void);
static bool nvPipePresent(NVDisplayPipe *,NVAccel *,IOService *,unsigned,IOSurface *);
class NVRelayClient;
static IOReturn nvPipeMemory(NVRelayClient *,UInt32,IOOptionBits *,IOMemoryDescriptor **);

class NVRelayClient;
static IOLock *gRelayLock;
static IOLock *gRelayActionLock;
static NVRelayClient *gRelayClient;
static int gRelayMode;
static int gRelayPrebound = 1;
static bool gRelayBusy, gRelayDone, gRelayClaimed, gRelayInPresenter;
static bool gRelayClosing;
static unsigned gRelayStatus, gRelayNextTarget;
static uint64_t gRelaySequence;
static NVRelayFrame gRelayFrame;
struct NVRelaySource { IOSurface *surface; IOMemoryDescriptor *md; uint64_t bytes; };
struct NVRelayTarget { IOSurface *surface; NVResource *resource; NVVidMemory *vm; OSObject *cache; void *handle; uint64_t bytes, cookie; unsigned id; };
static NVRelaySource gRelaySources[NVRELAY_SOURCE_SLOTS];
static NVRelayTarget gRelayTargets[NVRELAY_TARGETS];
static SInt64 gRelayRequests, gRelayCompleted, gRelayFlips, gRelayTimeouts, gRelayFailures, gRelayLockRefused, gRelayWaitNs, gRelayBusyDrops, gRelayPublishNs, gRelayPublishMaxNs, gRelayPreboundCompleted, gRelayPreboundRejected;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_relay_mode, CTLFLAG_RD | CTLFLAG_LOCKED, &gRelayMode, 0, "Local GPU transfer bridge: 0 disabled, 1 capture only, 2 display relay");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_relay_prebound, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gRelayPrebound, 0, "Validate initialized private output allocations without a per-frame family lock");
#define NVRELAY_COUNTER(name, var) SYSCTL_QUAD(_debug, OID_AUTO, name, CTLFLAG_RD | CTLFLAG_LOCKED, &var, "Local GPU transfer bridge counter")
NVRELAY_COUNTER(nvaccel_relay_requests, gRelayRequests);
NVRELAY_COUNTER(nvaccel_relay_completed, gRelayCompleted);
NVRELAY_COUNTER(nvaccel_relay_flips, gRelayFlips);
NVRELAY_COUNTER(nvaccel_relay_timeouts, gRelayTimeouts);
NVRELAY_COUNTER(nvaccel_relay_failures, gRelayFailures);
NVRELAY_COUNTER(nvaccel_relay_lock_refused, gRelayLockRefused);
NVRELAY_COUNTER(nvaccel_relay_wait_ns, gRelayWaitNs);
NVRELAY_COUNTER(nvaccel_relay_busy_drops, gRelayBusyDrops);
NVRELAY_COUNTER(nvaccel_relay_publish_ns, gRelayPublishNs);
NVRELAY_COUNTER(nvaccel_relay_publish_max_ns, gRelayPublishMaxNs);
NVRELAY_COUNTER(nvaccel_relay_prebound_completed, gRelayPreboundCompleted);
NVRELAY_COUNTER(nvaccel_relay_prebound_rejected, gRelayPreboundRejected);
#undef NVRELAY_COUNTER
static void nvRelayInstallSysctl(void) {
    nvPipeInstallSysctl();
    sysctl_register_oid(&sysctl__debug_nvaccel_trace_version);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_prebound);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_prebound_completed);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_prebound_rejected);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_mode);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_requests);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_completed);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_flips);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_timeouts);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_failures);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_lock_refused);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_wait_ns);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_busy_drops);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_publish_ns);
    sysctl_register_oid(&sysctl__debug_nvaccel_relay_publish_max_ns);
}
static IOLock *nvRelayLock(void) {
    if (!gRelayLock) {
        IOLock *lock = IOLockAlloc();
        if (lock && !OSCompareAndSwapPtr(nullptr, lock, (void *volatile *)&gRelayLock)) IOLockFree(lock);
    }
    return gRelayLock;
}
struct NVRelayAction {
    IOLock *lock = nullptr;
    NVRelayAction(bool take = true) {
        if (!take) return;
        if (!gRelayActionLock) {
            IOLock *l = IOLockAlloc();
            if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gRelayActionLock)) IOLockFree(l);
        }
        lock = gRelayActionLock; if (lock) IOLockLock(lock);
    }
    ~NVRelayAction() { if (lock) IOLockUnlock(lock); }
};
static bool nvRelayConfig(NVAccel *a, NVRelayConfig *cfg) {
    if (!a || !cfg || gNvHeadsPiped != 1u) return false;
    NVRMVramRequest scan = {}; scan.version = NVRM_VRAM_ABI_VERSION;
    if (a->askFramebufferForScanout(&scan) != kIOReturnSuccess || !scan.handle || !scan.width || !scan.height ||
        scan.width > 8192 || scan.height > 8192 || scan.pitch < 4u * scan.width ||
        (scan.flags & NVRM_VRAM_SCANOUT_30BIT)) return false;
    uint64_t bytes = (uint64_t)scan.pitch * scan.height;
    if (!nvrelay_geometry_valid(scan.width, scan.height, scan.pitch, bytes)) return false;
    *cfg = {}; cfg->abi = NVRELAY_ABI; cfg->width = scan.width; cfg->height = scan.height;
    cfg->pitch = scan.pitch; cfg->format = NV_IOP_FMT_BGRA; cfg->bytes = bytes;
    cfg->flags = (gRelayPrebound ? 1u : 0u) | NVPIPE_CAPABILITY;
    cfg->sourceSlots = NVRELAY_SOURCE_SLOTS; cfg->targets = NVRELAY_TARGETS;
    return true;
}
static void nvRelayReleaseTarget(NVRelayTarget *t) {
    NVRelayTarget old = *t; *t = {};
    if (old.cache) old.cache->release();
    if (old.resource) old.resource->release();
    if (old.vm) old.vm->release();
    if (old.surface) ((OSObject *)old.surface)->release();
}
static bool nvRelayTargetCurrent(const NVRelayTarget *t, uint64_t required) {
    if (!t || !t->resource || !t->vm || !t->cache) { nvTraceEvent(NVT_TARGET_CHECK,0,0,1);return false; }
    NVVidMemory *active = nvres_vidmem(t->resource);
    if (active != t->vm) { nvTraceEvent(NVT_TARGET_CHECK,0,0,2);return false; }
    volatile unsigned short *valid = *(unsigned short *volatile *)((volatile unsigned char *)t->resource + kNvResValid);
    bool wrote=nvAccelPluginWrote(t->resource->fPluginWroteCookie,active->fAllocationCookie);
    bool current=valid && (valid[6]&1u);
    bool ok=nvrelay_binding_current(t->cookie,active->fAllocationCookie,t->bytes,active->fBytes,required,
        active->fRmHandle==t->handle,active==t->vm,active->fScanout,active->fParkHandle!=nullptr,current,wrote);
    if(!ok) {
        unsigned reasons=(!required?4u:0u)|(!t->cookie || t->cookie!=active->fAllocationCookie?8u:0u)|
            (t->bytes<required || active->fBytes<required?16u:0u)|(active->fRmHandle!=t->handle?32u:0u)|
            (active->fScanout?64u:0u)|(active->fParkHandle?128u:0u)|(!current?256u:0u)|(!wrote?512u:0u);
        nvTraceEvent(NVT_TARGET_CHECK,0,0,reasons);
    }
    return ok;
}
static void nvRelayDropTargets(void) {
    for (unsigned i = 0; i < NVRELAY_TARGETS; ++i) {
        nvRelayReleaseTarget(&gRelayTargets[i]);
    }
}
static void nvRelayDropSources(void) {
    for (unsigned i = 0; i < NVRELAY_SOURCE_SLOTS; ++i) {
        NVRelaySource old = gRelaySources[i]; gRelaySources[i] = {};
        if (old.md) { old.md->complete(); old.md->release(); }
        if (old.surface) ((OSObject *)old.surface)->release();
    }
}
class NVRelayClient : public IOUserClient {
    OSDeclareDefaultStructors(NVRelayClient)
public:
    task_t task = nullptr;
    NVAccel *owner = nullptr;
    IOReturn clientClose(void) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (!memory || !options || current_task()!=task || kauth_cred_getuid(kauth_cred_get()) != 0) return kIOReturnNotPrivileged;
        *memory = nullptr;
        if(type>=NVPIPE_MAP_BASE && type<NVPIPE_MAP_BASE+NVPIPE_SLOTS)return nvPipeMemory(this,type,options,memory);
        if (type < NVRELAY_MAP_BASE || type >= NVRELAY_MAP_BASE + NVRELAY_SOURCE_SLOTS) return kIOReturnBadArgument;
        IOLock *lock = nvRelayLock(); if (!lock) return kIOReturnNoMemory;
        IOLockLock(lock);
        IOMemoryDescriptor *md = gRelayClient == this ? gRelaySources[type - NVRELAY_MAP_BASE].md : nullptr;
        if (md) md->retain();
        IOLockUnlock(lock);
        if (!md) return kIOReturnNotReady;
        *options = 0; *memory = md;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                           IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndStructors(NVRelayClient, IOUserClient)
#include "nv_pipeline_kernel.h"

static IOReturn nvRelayOpen(NVAccel *a, task_t task, void *security, IOUserClient **handler) {
    if (!a || !task || !handler || kauth_cred_getuid(kauth_cred_get()) != 0) return kIOReturnNotPrivileged;
    *handler = nullptr;
    NVRelayAction action; if (!action.lock) return kIOReturnNoMemory;
    IOLock *lock = nvRelayLock(); if (!lock) return kIOReturnNoMemory;
    NVRelayClient *client = OSTypeAlloc(NVRelayClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, security, NVRELAY_CLIENT_TYPE)) { client->release(); return kIOReturnNoResources; }
    client->task = task; client->owner = a;
    client->setProperty("IOUserClientDefaultLocking", kOSBooleanFalse);
    if (!client->attach(a)) { client->release(); return kIOReturnNotAttached; }
    if (!client->start(a)) { client->detach(a); client->release(); return kIOReturnNotAttached; }
    IOLockLock(lock);
    bool available = !gRelayClient && !gRelayInPresenter && !gRelayClosing && !nvPipeBusy() && !gPipeConfigured;
    if (available) { gRelayClient = client; gRelayMode = 0; gRelayBusy = false; gRelayDone = false; }
    IOLockUnlock(lock);
    if (!available) { client->terminate(); client->release(); return kIOReturnExclusiveAccess; }
    *handler = client;
    return kIOReturnSuccess;
}
IOReturn NVRelayClient::clientClose(void) {
    NVRelayAction action; if (!action.lock) return kIOReturnNoMemory;
    IOLock *lock = nvRelayLock();
    bool cleanup = false;
    if (lock) {
        IOLockLock(lock);
        if (gRelayClient == this) {
            nvTraceEvent(NVT_CLOSE,0,gRelaySequence);
            gRelayClosing = true;
            nvPipeStopLocked();
            gRelayMode = 0; gRelayClient = nullptr; gRelayDone = true; gRelayStatus = 1;
            IOLockWakeup(lock, &gRelayFrame, false);
            uint64_t deadline = 0; clock_interval_to_deadline(100, kMillisecondScale, &deadline);
            while ((gRelayInPresenter || gPipeSnapshotBusy) && mach_absolute_time() < deadline)
                IOLockSleepDeadline(lock, &gPipeRing, deadline, THREAD_UNINT);
            cleanup = !gRelayInPresenter && !nvPipeBusy();
            if(!cleanup)OSAddAtomic64(1,&gPipeQuarantined);
        }
        IOLockUnlock(lock);
    }
    if (cleanup) {
        if (owner && owner->fFB) nvAccelIopHome(owner->fFB, 0);
        nvRelayDropTargets(); nvRelayDropSources(); nvPipeDrop();
        IOLockLock(lock); gRelayClosing = false; gRelayBusy = false; IOLockUnlock(lock);
    }
    // A timed-out presenter keeps its references; do not free memory still being scanned out.
    terminate();
    return kIOReturnSuccess;
}
IOReturn NVRelayClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                     IOExternalMethodDispatch *, OSObject *, void *) {
    if (!args || current_task() != task || kauth_cred_getuid(kauth_cred_get()) != 0) return kIOReturnNotPrivileged;
    IOLock *lock = nvRelayLock(); if (!lock) return kIOReturnNoMemory;
    NVRelayAction action(selector != NVRELAY_NEXT_FRAME && selector != NVRELAY_CONFIG && selector != NVPIPE_NEXT_OUTPUT);
    if (selector != NVRELAY_NEXT_FRAME && selector != NVRELAY_CONFIG && selector != NVPIPE_NEXT_OUTPUT && !action.lock) return kIOReturnNoMemory;
    if(selector==NVTRACE_READ || selector==NVTRACE_CONTROL)return nvTraceMethod(selector,args);
    if(selector==NVPIPE_CONFIG)return nvPipeConfigure(this,args);
    if(selector==NVPIPE_NEXT_OUTPUT)return nvPipeNext(this,args);
    if(selector==NVPIPE_OUTPUT_DONE)return nvPipeDone(this,args);
    if (selector == NVRELAY_CONFIG) {
        if (args->scalarInputCount || args->structureInputSize || !args->structureOutput || args->structureOutputSize != sizeof(NVRelayConfig)) return kIOReturnBadArgument;
        NVRelayConfig cfg = {}; if (!nvRelayConfig(owner, &cfg)) return kIOReturnUnsupported;
        memcpy(args->structureOutput, &cfg, sizeof cfg); return kIOReturnSuccess;
    }
    if (selector == NVRELAY_TARGET_IDS) {
        if (args->scalarInputCount != NVRELAY_TARGETS || args->structureInputSize) return kIOReturnBadArgument;
        IOLockLock(lock); bool permitted = gRelayClient == this && !gRelayMode && !gRelayBusy && !nvPipeBusy(); IOLockUnlock(lock);
        if (!permitted) return kIOReturnBusy;
        NVRelayConfig cfg = {}; if (!nvRelayConfig(owner, &cfg) || !gNVSVRoot) return kIOReturnNotReady;
        NVRelayTarget targets[NVRELAY_TARGETS] = {};
        bool ok = true;
        for (unsigned i = 0; i < NVRELAY_TARGETS && ok; ++i) {
            uint64_t id = args->scalarInput[i];
            if (!id || id > UINT32_MAX) { ok = false; break; }
            for (unsigned j = 0; j < i; ++j) if (targets[j].id == id) ok = false;
            if (!ok) break;
            IOSurface *s = (IOSurface *)_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(gNVSVRoot, (unsigned)id, task);
            if (!s) { ok = false; break; }
            targets[i].surface = s; targets[i].id = (unsigned)id;
            if (s->getWidth() != cfg.width || s->getHeight() != cfg.height || s->getBytesPerRow() != cfg.pitch || s->getPixelFormat() != cfg.format) { ok = false; break; }
            if (!nvFamLock(owner, false)) { ok = false; break; }
            void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej(owner, s, 0);
            OSObject *object = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
            NVResource *resource = OSDynamicCast(NVResource, object);
            NVVidMemory *vm = resource ? nvres_vidmem(resource) : nullptr;
            if (resource && vm && vm->fRmHandle && !vm->fScanout && vm->fBytes >= cfg.bytes) {
                resource->retain(); vm->retain(); ((OSObject *)cache)->retain();
                targets[i].resource = resource; targets[i].vm = vm; targets[i].cache = (OSObject *)cache;
                targets[i].handle = vm->fRmHandle; targets[i].bytes = vm->fBytes; targets[i].cookie = vm->fAllocationCookie;
                // The helper has initialized the VRAM and marked it current before registering.
                // Keep the same backing and its validity state; never manufacture a new dirty mark.
                if (!nvRelayTargetCurrent(&targets[i], cfg.bytes)) ok = false;
                else nvAccelIopCachePut(s, resource, vm, vm->fRmHandle, vm->fBytes);
            } else ok = false;
            if (cache) ((OSObject *)cache)->release();
            nvFamUnlock(owner);
        }
        if (ok) {
            nvRelayDropTargets();
            IOLockLock(lock);
            for (unsigned i = 0; i < NVRELAY_TARGETS; ++i) { gRelayTargets[i] = targets[i]; targets[i] = {}; }
            gRelayNextTarget = 0;
            IOLockUnlock(lock);
        }
        for (unsigned i = 0; i < NVRELAY_TARGETS; ++i) {
            nvRelayReleaseTarget(&targets[i]);
        }
        return ok ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    if (selector == NVRELAY_SET_MODE) {
        if (args->scalarInputCount != 1 || args->scalarInput[0] > NVPIPE_DISPLAY || args->structureInputSize) return kIOReturnBadArgument;
        IOLockLock(lock);
        bool ok = gRelayClient == this && !gRelayBusy && !gRelayClosing;
        if(args->scalarInput[0] && nvPipeBusy())ok=false;
        if(args->scalarInput[0]>=NVPIPE_CAPTURE && (!gPipeConfigured || !gRelayPrebound))ok=false;
        if (args->scalarInput[0]) for (unsigned i = 0; i < NVRELAY_TARGETS; ++i) if (!gRelayTargets[i].resource) ok = false;
        if (ok) {
            nvPipeStopLocked();
            if(args->scalarInput[0]>=NVPIPE_CAPTURE)nvPipeResetLocked();
            gRelayMode=(int)args->scalarInput[0];IOLockWakeup(lock,&gRelayFrame,false);
        }
        IOLockUnlock(lock); return ok ? kIOReturnSuccess : kIOReturnBusy;
    }
    if (selector == NVRELAY_NEXT_FRAME) {
        if(gRelayMode>=NVPIPE_CAPTURE)return kIOReturnUnsupported;
        if (args->scalarInputCount != 1 || args->scalarInput[0] > 1000 || !args->structureOutput || args->structureOutputSize != sizeof(NVRelayFrame) || args->structureInputSize) return kIOReturnBadArgument;
        uint64_t deadline = 0; clock_interval_to_deadline((uint32_t)args->scalarInput[0], kMillisecondScale, &deadline);
        IOLockLock(lock);
        while (gRelayClient == this && !(gRelayBusy && !gRelayClaimed) && mach_absolute_time() < deadline)
            IOLockSleepDeadline(lock, &gRelayFrame, deadline, THREAD_UNINT);
        IOReturn result = kIOReturnTimeout;
        if (gRelayClient != this) result = kIOReturnNotOpen;
        else if (gRelayBusy && !gRelayClaimed) {
            gRelayClaimed = true; memcpy(args->structureOutput, &gRelayFrame, sizeof gRelayFrame); result = kIOReturnSuccess;
        }
        IOLockUnlock(lock); return result;
    }
    if (selector == NVRELAY_FRAME_DONE) {
        if (args->scalarInputCount != 3 || args->structureInputSize || args->scalarInput[1] >= NVRELAY_TARGETS) return kIOReturnBadArgument;
        IOLockLock(lock);
        bool valid = gRelayMode<=2 && gRelayClient == this && gRelayBusy && gRelayClaimed && nvrelay_reply_matches(&gRelayFrame, args->scalarInput[0], args->scalarInput[1]);
        NVRelayTarget *target = valid ? &gRelayTargets[gRelayFrame.targetSlot] : nullptr;
        uint64_t bytes = valid ? gRelayFrame.bytes : 0;
        unsigned id = target ? target->id : 0;
        IOLockUnlock(lock);
        if (!valid) return kIOReturnNotReady;
        NVRMSurfShareEsc dirty = {}; dirty.version = NVRM_SURFSHARE_VERSION; dirty.surfaceID = id;
        unsigned status = (unsigned)args->scalarInput[2];
        if (!status) {
            uint64_t started = mach_absolute_time();
            if (gRelayPrebound) {
                // Only this root helper writes these private targets. Its GPU submit has
                // completed. Registration already marked this exact allocation current.
                // No family-lock acquisition while a display worker may be holding it.
                status = nvRelayTargetCurrent(target, bytes) ? 0 : NVRM_SS_NO_CACHE;
                if (status) OSAddAtomic64(1, &gRelayPreboundRejected);
                else OSAddAtomic64(1, &gRelayPreboundCompleted);
            } else {
                nvAccelSurfVram(owner, &dirty, task, NVRM_ESC_SURF_DIRTY);
                status = dirty.status;
            }
            uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
            OSAddAtomic64((SInt64)ns, &gRelayPublishNs);
            if (ns > (uint64_t)gRelayPublishMaxNs) gRelayPublishMaxNs = (SInt64)ns; // action lock serializes publishers
        }
        IOLockLock(lock);
        if (gRelayClient == this && gRelayBusy && gRelayFrame.sequence == args->scalarInput[0]) {
            gRelayStatus = status; gRelayDone = true;
            if (!gRelayInPresenter) gRelayBusy = false;
            if (!status) OSAddAtomic64(1, &gRelayCompleted);
            IOLockWakeup(lock, &gRelayFrame, false);
        }
        IOLockUnlock(lock); return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}
static bool nvRelayPresent(NVDisplayPipe *pipe, NVAccel *a, IOService *fb, unsigned head, IOSurface *surface) {
    if(__atomic_load_n(&gRelayMode,__ATOMIC_ACQUIRE)>=NVPIPE_CAPTURE || __atomic_load_n(&gPipeCommitting,__ATOMIC_ACQUIRE))
        return nvPipePresent(pipe,a,fb,head,surface);
    int mode = __atomic_load_n(&gRelayMode, __ATOMIC_ACQUIRE);
    if (!mode || !a || !fb || !surface || head || gNvHeadsPiped != 1u || gCntSurfMarks || !fb->metaCast("NVRMNVDAFramebuffer")) return false;
    NVRelayConfig cfg = {};
    if (!nvRelayConfig(a, &cfg) || surface->getWidth() != cfg.width || surface->getHeight() != cfg.height ||
        surface->getBytesPerRow() != cfg.pitch || surface->getPixelFormat() != cfg.format) return false;
    void *self = current_thread();
    bool owned = __atomic_load_n(&a->fLockOwner.owner, __ATOMIC_ACQUIRE) == self;
    bool release = owned && a->mayRelease();
    if (mode == 2 && owned && !release) { OSAddAtomic64(1, &gRelayLockRefused); return false; }
    IOLock *lock = nvRelayLock(); if (!lock) return false;
    IOLockLock(lock);
    // A second compositor transaction may enter while the first presenter has released
    // the family lock to wait for the helper. Keep the last image instead of falling
    // through to CPU copy: that copy would hold the same family lock the completion
    // needs. The first transaction still owns its source until the GPU finishes.
    int admission = nvrelay_admission(mode, gRelayMode, gRelayClient != nullptr, gRelayBusy, gRelayInPresenter);
    if (admission == NVRELAY_KEEP) {
        OSAddAtomic64(1, &gRelayBusyDrops); IOLockUnlock(lock); return true;
    }
    if (admission != NVRELAY_PUBLISH) { IOLockUnlock(lock); return false; }
    unsigned slot = NVRELAY_SOURCE_SLOTS, freeSlot = NVRELAY_SOURCE_SLOTS;
    for (unsigned i = 0; i < NVRELAY_SOURCE_SLOTS; ++i) {
        if (gRelaySources[i].surface == surface) slot = i;
        if (!gRelaySources[i].surface && freeSlot == NVRELAY_SOURCE_SLOTS) freeSlot = i;
    }
    IOLockUnlock(lock);
    if (slot == NVRELAY_SOURCE_SLOTS) {
        if (freeSlot == NVRELAY_SOURCE_SLOTS) return false; // Never evict a source still mapped by the helper.
        IOMemoryDescriptor *md = surface->getMemoryDescriptor();
        if (!md || md->getLength() < cfg.bytes || md->getLength() > (64ull << 20) ||
            (md->getPhysicalSegment(0, nullptr) & 4095u) || md->prepare() != kIOReturnSuccess) return false;
        md->retain(); ((OSObject *)surface)->retain();
        IOLockLock(lock);
        admission = nvrelay_admission(mode, gRelayMode, gRelayClient != nullptr, gRelayBusy, gRelayInPresenter);
        if (admission != NVRELAY_PUBLISH || gRelaySources[freeSlot].surface) {
            bool keep = admission == NVRELAY_KEEP;
            if (keep) OSAddAtomic64(1, &gRelayBusyDrops);
            IOLockUnlock(lock); md->complete(); md->release(); ((OSObject *)surface)->release(); return keep;
        }
        gRelaySources[freeSlot] = {surface, md, cfg.bytes}; slot = freeSlot;
        IOLockUnlock(lock);
    }
    IOLockLock(lock);
    admission = nvrelay_admission(mode, gRelayMode, gRelayClient != nullptr, gRelayBusy, gRelayInPresenter);
    if (admission == NVRELAY_KEEP) {
        OSAddAtomic64(1, &gRelayBusyDrops); IOLockUnlock(lock); return true;
    }
    if (admission != NVRELAY_PUBLISH) { IOLockUnlock(lock); return false; }
    gRelayFrame = {}; gRelayFrame.sequence = ++gRelaySequence; gRelayFrame.bytes = cfg.bytes;
    gRelayFrame.sourceSlot = slot; gRelayFrame.width = cfg.width; gRelayFrame.height = cfg.height;
    gRelayFrame.pitch = cfg.pitch; gRelayFrame.format = cfg.format;
    gRelayFrame.flags = (owned ? 1u : 0u) | (release ? 2u : 0u);
    unsigned excluded = 0;
    for (unsigned n = 0; n < NVRELAY_TARGETS; ++n) {
        if (gRelayTargets[n].surface == gIopFlipFront[0] || gRelayTargets[n].surface == gIopFlipPrev[0]) excluded |= 1u << n;
    }
    unsigned targetSlot = nvrelay_target_slot(gRelayNextTarget++, excluded);
    if (targetSlot == UINT32_MAX) { IOLockUnlock(lock); return false; }
    gRelayFrame.targetSlot = targetSlot;
    gRelayBusy = true; gRelayDone = false; gRelayClaimed = false; gRelayStatus = 1;
    gRelayInPresenter = mode == 2;
    OSAddAtomic64(1, &gRelayRequests);
    if (mode == 1) {
        IOLockWakeup(lock, &gRelayFrame, false); IOLockUnlock(lock); return false;
    }
    // The helper's publication takes the family lock. Drop only this thread's single owned level.
    if (release) { a->retain(); nvFamUnlock(a); }
    uint64_t start = mach_absolute_time(), deadline = 0;
    clock_interval_to_deadline(16, kMillisecondScale, &deadline);
    IOLockWakeup(lock, &gRelayFrame, false);
    while (gRelayClient && !gRelayDone && mach_absolute_time() < deadline)
        IOLockSleepDeadline(lock, &gRelayFrame, deadline, THREAD_UNINT);
    bool success = gRelayClient && gRelayDone && gRelayStatus == 0;
    IOSurface *target = success ? gRelayTargets[gRelayFrame.targetSlot].surface : nullptr;
    if (target) ((OSObject *)target)->retain();
    if (!gRelayDone) { OSAddAtomic64(1, &gRelayTimeouts); gRelayMode = 0; }
    IOLockUnlock(lock);
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns); OSAddAtomic64((SInt64)ns, &gRelayWaitNs);
    if (success) {
        SInt64 before = __atomic_load_n(&gCntIopFlip, __ATOMIC_RELAXED);
        success = nvAccelIopFlip(fb, 0, target, nullptr, true);
        if (success && __atomic_load_n(&gCntIopFlip, __ATOMIC_RELAXED) > before) OSAddAtomic64(1, &gRelayFlips);
    }
    if (target) ((OSObject *)target)->release();
    if (release) { nvFamLock(a, false); a->release(); }
    IOLockLock(lock);
    gRelayBusy = false; gRelayInPresenter = false;
    if (!success) { OSAddAtomic64(1, &gRelayFailures); gRelayMode = 0; }
    IOLockWakeup(lock, &gRelayInPresenter, false); IOLockWakeup(lock,&gPipeRing,false);
    IOLockUnlock(lock);
    return success;
}
#endif
