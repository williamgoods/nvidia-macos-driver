/* Local experimental copy helper. Does not change pixel formats or cache policy. */
#ifndef NV_IOP_COPY64_H
#define NV_IOP_COPY64_H

typedef unsigned long long nviop_alias64 __attribute__((__may_alias__));

static inline void nv_iop_copy64(volatile unsigned *dst, const volatile unsigned *src, unsigned pixels)
{
    if (!pixels) return;
#if defined(__x86_64__)
    /* A scanout row need only be word aligned. Keep the original accesses otherwise. */
    if ((((unsigned long)dst | (unsigned long)src) & 7ul) == 0) {
        volatile nviop_alias64 *d = (volatile nviop_alias64 *)dst;
        const volatile nviop_alias64 *s = (const volatile nviop_alias64 *)src;
        unsigned pairs = pixels / 2;
        while (pairs >= 4) {
            /* Complete the reads before the stores; do not interleave every pixel. */
            const nviop_alias64 a = s[0], b = s[1], c = s[2], e = s[3];
            d[0] = a; d[1] = b; d[2] = c; d[3] = e;
            s += 4; d += 4; pairs -= 4;
        }
        while (pairs--) *d++ = *s++;
        if (pixels & 1u) *(volatile unsigned *)d = *(const volatile unsigned *)s;
        return;
    }
#endif
    for (unsigned i = 0; i < pixels; ++i) dst[i] = src[i];
}
#endif
