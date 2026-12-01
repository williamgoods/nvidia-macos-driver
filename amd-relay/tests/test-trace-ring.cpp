#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include "trace-ring.h"
int main() {
    auto r=new NVTraceRing{};
    assert(nvt_control(r,NVT_ENABLE_RESET,0));
    for(uint64_t i=1;i<NVTRACE_CAPACITY+100;++i) {
        NVTraceRecord e={};e.tick=i;e.sequence=i;e.arg0=~i;nvt_write(r,e);
    }
    NVTraceBatch b={};assert(nvt_read(r,0,&b));assert(b.oldest==100 && b.count==NVTRACE_BATCH);
    for(unsigned i=0;i<b.count;++i)assert(b.records[i].id==100+i && b.records[i].arg0==~b.records[i].sequence);
    assert(nvt_control(r,NVT_TRIGGER_CAPTURE,123));
    uint64_t before=r->next;
    for(unsigned i=0;i<600;++i)nvt_write(r,NVTraceRecord{});
    assert(r->frozen && r->next==before+512 && r->triggerSequence==123);
    assert(nvt_control(r,NVT_ENABLE_RESET,0));
    std::vector<std::thread> threads;
    for(unsigned k=0;k<4;++k)threads.emplace_back([r,k] {
        for(uint64_t i=1;i<20000;++i) { NVTraceRecord e={};e.sequence=i;e.arg0=~i;e.arg1=k;nvt_write(r,e); }
    });
    for(unsigned i=0;i<40000;++i)if(nvt_read(r,0,&b)) {
        for(unsigned j=0;j<b.count;++j)assert(b.records[j].arg0==~b.records[j].sequence);
    }
    for(auto &t:threads)t.join();
    assert(nvt_read(r,UINT64_MAX,&b) && b.count==0 && b.nextCursor==b.next);
    assert(nvt_control(r,NVT_DISABLE,0));before=r->next;nvt_write(r,NVTraceRecord{});assert(r->next==before);
    delete r;puts("PASS bounded wrap, freeze/post-window, concurrent reader/writers, disabled no-op");
}
