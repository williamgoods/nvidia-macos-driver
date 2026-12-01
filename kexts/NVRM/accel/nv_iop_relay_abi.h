#ifndef NV_IOP_RELAY_ABI_H
#define NV_IOP_RELAY_ABI_H
#include <stdint.h>
#define NVRELAY_ABI 2u
#define NVRELAY_CLIENT_TYPE 0x4e56524cu
#define NVRELAY_MAP_BASE 0x5200u
#define NVRELAY_SOURCE_SLOTS 8u
#define NVRELAY_TARGETS 3u
enum { NVRELAY_CONFIG, NVRELAY_TARGET_IDS, NVRELAY_NEXT_FRAME, NVRELAY_FRAME_DONE, NVRELAY_SET_MODE };
typedef struct {
    uint32_t abi, width, height, pitch, format, sourceSlots, targets, flags;
    uint64_t bytes;
} NVRelayConfig;
typedef struct {
    uint64_t sequence, bytes;
    uint32_t sourceSlot, width, height, pitch, format, targetSlot, flags, reserved;
} NVRelayFrame;
enum { NVRELAY_FALLBACK = 0, NVRELAY_PUBLISH = 1, NVRELAY_KEEP = 2 };
static inline int nvrelay_admission(int requested, int active, int client, int busy, int presenting) {
    if (!client || (requested != 1 && requested != 2) || requested != active) return NVRELAY_FALLBACK;
    if (busy || presenting) return requested == 2 ? NVRELAY_KEEP : NVRELAY_FALLBACK;
    return NVRELAY_PUBLISH;
}
static inline int nvrelay_geometry_valid(uint32_t width, uint32_t height, uint32_t pitch, uint64_t bytes) {
    return width && height && width <= 8192u && height <= 8192u &&
        (uint64_t)pitch >= 4ull * width && !(pitch & 31u) &&
        bytes == (uint64_t)pitch * height && bytes <= (64ull << 20) && !(bytes & 4095u);
}
static inline uint32_t nvrelay_target_slot(uint32_t next, uint32_t excluded) {
    for (uint32_t i = 0; i < NVRELAY_TARGETS; ++i) {
        uint32_t slot = ((next % NVRELAY_TARGETS) + i) % NVRELAY_TARGETS;
        if (!(excluded & (1u << slot))) return slot;
    }
    return UINT32_MAX;
}
// Prebound output is usable only while it still describes the initialized allocation.
// Any parking, replacement, loss of GPU ownership or size change fails closed.
static inline int nvrelay_binding_current(uint64_t boundCookie, uint64_t activeCookie,
        uint64_t boundBytes, uint64_t activeBytes, uint64_t required,
        int sameHandle, int sameVM, int scanout, int parked, int gpuCurrent, int pluginWrote) {
    return required && boundCookie && boundCookie == activeCookie &&
        boundBytes >= required && activeBytes >= required && sameHandle && sameVM &&
        !scanout && !parked && gpuCurrent && pluginWrote;
}
static inline int nvrelay_reply_matches(const NVRelayFrame *frame, uint64_t sequence, uint64_t target) {
    return frame && sequence && sequence == frame->sequence && target < NVRELAY_TARGETS && target == frame->targetSlot;
}
#ifdef __cplusplus
static_assert(sizeof(NVRelayConfig) == 40 && sizeof(NVRelayFrame) == 48, "Relay ABI layout");
#else
_Static_assert(sizeof(NVRelayConfig) == 40 && sizeof(NVRelayFrame) == 48, "Relay ABI layout");
#endif
#endif
