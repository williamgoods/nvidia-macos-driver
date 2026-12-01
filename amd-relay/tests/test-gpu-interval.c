#include "gpu-interval.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    double ms=0;
    assert(relay_gpu_duration(100,2100,64,1000,&ms) && ms==2);
    assert(relay_gpu_duration(65530,4,16,1000,&ms) && ms==.01);
    assert(relay_gpu_duration(UINT64_MAX-4,5,64,1000,&ms) && ms==.01);
    assert(!relay_gpu_duration(2100,100,64,1000,&ms));
    assert(!relay_gpu_duration(0,1,0,1,&ms));
    assert(!relay_gpu_duration(0,1,65,1,&ms));
    assert(!relay_gpu_duration(0,1,64,NAN,&ms));
    assert(!relay_gpu_duration(0,1,64,-1,&ms));
    puts("PASS hardware interval wrap, invalid clock, backwards timestamp rejection");
}
