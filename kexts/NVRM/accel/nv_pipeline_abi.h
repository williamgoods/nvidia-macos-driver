#ifndef NV_PIPELINE_ABI_H
#define NV_PIPELINE_ABI_H
#include <stdint.h>
/* ABI 2 selectors and frame layout remain intact for the rollback helper. */
#define NVPIPE_ABI 3u
#define NVPIPE_CAPABILITY 2u
#define NVPIPE_MAP_BASE 0x5300u
#define NVPIPE_SLOTS 3u
#define NVPIPE_CAPTURE 3u
#define NVPIPE_DISPLAY 4u
enum { NVPIPE_CONFIG=5, NVPIPE_NEXT_OUTPUT, NVPIPE_OUTPUT_DONE };
typedef struct {
    uint32_t abi, slots, flags, reserved;
    uint64_t session, bytes;
} NVPipeConfig;
typedef struct {
    uint64_t session, sequence, bytes;
    uint32_t snapshotSlot, targetSlot, width, height, pitch, format, displaying, reserved;
} NVPipeOutput;
static inline int nvpipe_reply_matches(const NVPipeOutput *p, uint64_t session,
        uint64_t sequence, uint64_t snapshot, uint64_t target) {
    return p && session && session==p->session && sequence && sequence==p->sequence &&
        snapshot<NVPIPE_SLOTS && snapshot==p->snapshotSlot &&
        target<3u && target==p->targetSlot;
}
#ifdef __cplusplus
static_assert(sizeof(NVPipeConfig)==32 && sizeof(NVPipeOutput)==56,"Pipeline ABI layout");
#else
_Static_assert(sizeof(NVPipeConfig)==32 && sizeof(NVPipeOutput)==56,"Pipeline ABI layout");
#endif
#endif
