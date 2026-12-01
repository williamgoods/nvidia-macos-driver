#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#import <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <time.h>
#include <errno.h>
#include <math.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include "nv_iop_relay_abi.h"
#include "nvmtl_vk.h"
#include "nv_relay_plugin_pin.h"

static int gStopRequested, gStopSignal;
static sigset_t gStopSignals;
static BOOL stopRequested(void) { return __atomic_load_n(&gStopRequested,__ATOMIC_RELAXED)!=0; }
static void stopSignal(int sig) { __atomic_store_n(&gStopSignal,sig,__ATOMIC_RELAXED);__atomic_store_n(&gStopRequested,1,__ATOMIC_RELAXED); }
static void installStopHandlers(void) {
    struct sigaction action={0}; action.sa_handler=stopSignal;sigemptyset(&action.sa_mask);
    sigaction(SIGTERM,&action,NULL);sigaction(SIGINT,&action,NULL);sigaction(SIGHUP,&action,NULL);
}
static void *waitStopSignal(void *unused) {
    (void)unused;int sig=0;if(sigwait(&gStopSignals,&sig)==0)stopSignal(sig);return NULL;
}
static BOOL prepareStopSignals(void) {
    sigemptyset(&gStopSignals);sigaddset(&gStopSignals,SIGTERM);sigaddset(&gStopSignals,SIGINT);sigaddset(&gStopSignals,SIGHUP);
    installStopHandlers();
    if(pthread_sigmask(SIG_BLOCK,&gStopSignals,NULL))return NO;
    pthread_t waiter;if(pthread_create(&waiter,NULL,waitStopSignal,NULL))return NO;
    pthread_detach(waiter);return YES;
}
static kern_return_t transferScheduling(BOOL realtime) {
    thread_t self=mach_thread_self(); kern_return_t result;
    if(realtime) {
        mach_timebase_info_data_t tb={0};mach_timebase_info(&tb);
        thread_time_constraint_policy_data_t p={
            (uint32_t)(8333333ull*tb.denom/tb.numer),
            (uint32_t)(2000000ull*tb.denom/tb.numer),
            (uint32_t)(3000000ull*tb.denom/tb.numer),TRUE};
        result=thread_policy_set(self,THREAD_TIME_CONSTRAINT_POLICY,(thread_policy_t)&p,THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    } else {
        thread_extended_policy_data_t p={TRUE};
        result=thread_policy_set(self,THREAD_EXTENDED_POLICY,(thread_policy_t)&p,THREAD_EXTENDED_POLICY_COUNT);
    }
    mach_port_deallocate(mach_task_self(),self);return result;
}
static double nowSeconds(void) { return NSProcessInfo.processInfo.systemUptime; }
static BOOL pluginMatches(void) {
    NSData *data = [NSData dataWithContentsOfFile:@"/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"];
    if (!data || data.length > UINT32_MAX) return NO;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    char hex[65]; for (unsigned i = 0; i < sizeof(digest); ++i) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    return strcmp(hex, NVRELAY_PLUGIN_SHA256) == 0;
}
static BOOL readBuffer(id object, const char *name, nvk_buffer *buffer) {
    Ivar field = class_getInstanceVariable(object_getClass(object), name);
    if (!field) return NO;
    NSUInteger size = 0, align = 0; NSGetSizeAndAlignment(ivar_getTypeEncoding(field), &size, &align);
    if (size != sizeof(*buffer)) return NO;
    memcpy(buffer, (char *)(__bridge void *)object + ivar_getOffset(field), size);
    return buffer->buf != NULL && buffer->mem != NULL;
}
typedef struct {
    int (*queueCreate)(nvk_queue *);
    void (*queueDestroy)(nvk_queue *);
    int (*begin)(nvk_queue *, nvk_cmdbuf *);
    int (*copy)(nvk_cmdbuf *, nvk_buffer *, size_t, nvk_buffer *, size_t, size_t);
    int (*submit)(nvk_cmdbuf *, const char *);
    nvmtl_inflight *(*inflightNew)(void);
    void (*inflightFree)(nvmtl_inflight *);
    int (*submitBegin)(nvk_cmdbuf *, nvmtl_inflight *, const char *);
    int (*submitFinish)(nvmtl_inflight *);
    nvmtl_inflight *inflight;
    int (*importHost)(void *, size_t, nvk_buffer *);
    int (*createBuffer)(size_t, int, nvk_buffer *);
    void (*destroyBuffer)(nvk_buffer *);
    int (*fillBuffer)(nvk_queue *, nvk_buffer *, size_t, size_t, uint8_t);
    int (*dirty)(uint32_t, uint32_t);
} TransferAPI;
static BOOL loadAPI(void *handle, TransferAPI *a) {
#define FN(member, symbol) a->member = dlsym(handle, symbol); if (!a->member) return NO
    FN(queueCreate, "nvmtl_vk_queue_create"); FN(queueDestroy, "nvmtl_vk_queue_destroy");
    FN(begin, "nvmtl_vk_cmd_begin"); FN(copy, "nvmtl_vk_cmd_copy_buffer"); FN(submit, "nvmtl_vk_submit_wait_at");
    FN(inflightNew,"nvmtl_vk_inflight_new"); FN(inflightFree,"nvmtl_vk_inflight_free");
    FN(submitBegin,"nvmtl_vk_submit_begin_at"); FN(submitFinish,"nvmtl_vk_submit_finish");
    FN(importHost, "nvmtl_vk_buffer_import_host"); FN(createBuffer, "nvmtl_vk_buffer_create"); FN(destroyBuffer, "nvmtl_vk_buffer_destroy");
    FN(fillBuffer, "nvmtl_vk_fill_buffer"); FN(dirty, "nvmtl_vk_surface_dirty");
#undef FN
    return YES;
}
typedef struct { double beginMs, encodeMs, submitMs, cpuMs, submitBeginMs, submitFinishMs; } TransferTiming;
static double threadCpuSeconds(void) { struct timespec t={0}; clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t); return (double)t.tv_sec + (double)t.tv_nsec*1e-9; }
static int transferTimed(TransferAPI *a, nvk_queue *q, nvk_buffer *s, nvk_buffer *d, size_t bytes, TransferTiming *timing) {
    nvk_cmdbuf c = {0}; double cpuStart=threadCpuSeconds(), start=nowSeconds();
    int result=a->begin(q,&c); double begun=nowSeconds(); if(result)return result;
    result=a->copy(&c,s,0,d,0,bytes); double encoded=nowSeconds(); if(result)return result;
    result=a->submitBegin(&c,a->inflight,"amd-desktop-display-transfer"); double submitted=nowSeconds();
    if(!result) result=a->submitFinish(a->inflight);
    double finished=nowSeconds();
    if(timing) { timing->beginMs=(begun-start)*1000; timing->encodeMs=(encoded-begun)*1000; timing->submitMs=(finished-encoded)*1000; timing->cpuMs=(threadCpuSeconds()-cpuStart)*1000; timing->submitBeginMs=(submitted-encoded)*1000; timing->submitFinishMs=(finished-submitted)*1000; }
    return result;
}
static int transfer(TransferAPI *a, nvk_queue *q, nvk_buffer *s, nvk_buffer *d, size_t bytes) { return transferTimed(a,q,s,d,bytes,NULL); }
static kern_return_t mode(io_connect_t connection, unsigned value) {
    uint64_t input = value;
    return IOConnectCallScalarMethod(connection, NVRELAY_SET_MODE, &input, 1, NULL, NULL);
}
