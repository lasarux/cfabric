/* ============================================================================
 * CFabric — GCC builtins and attributes for MSVC
 *
 * Included by cf_embed_config.h when the library is compiled with cl.  Only
 * what the embedded source set uses, with the meaning GCC gives it; nothing
 * here needs an instruction beyond the baseline of each architecture.
 * ============================================================================ */
#ifndef CF_EMBED_MSVC_COMPAT_H
#define CF_EMBED_MSVC_COMPAT_H

#include <intrin.h>
#include <limits.h>

#define __attribute__(x)

typedef int pid_t;

static __forceinline int cf_msvc_ctz64(unsigned long long value) {
    unsigned long index;
    _BitScanForward64(&index, value);
    return (int)index;
}

static __forceinline int cf_msvc_clz32(unsigned value) {
    unsigned long index;
    _BitScanReverse(&index, value);
    return 31 - (int)index;
}

static __forceinline int cf_msvc_clz64(unsigned long long value) {
    unsigned long index;
    _BitScanReverse64(&index, value);
    return 63 - (int)index;
}

static __forceinline int cf_msvc_popcount64(unsigned long long value) {
    value = value - ((value >> 1) & 0x5555555555555555ULL);
    value = (value & 0x3333333333333333ULL) + ((value >> 2) & 0x3333333333333333ULL);
    value = (value + (value >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (int)((value * 0x0101010101010101ULL) >> 56);
}

static __forceinline int cf_msvc_add_overflow64(long long a, long long b, long long *result) {
    unsigned long long sum = (unsigned long long)a + (unsigned long long)b;
    *result = (long long)sum;
    return ((a ^ *result) & (b ^ *result)) < 0;
}

static __forceinline int cf_msvc_sub_overflow64(long long a, long long b, long long *result) {
    unsigned long long difference = (unsigned long long)a - (unsigned long long)b;
    *result = (long long)difference;
    return ((a ^ b) & (a ^ *result)) < 0;
}

static __forceinline int cf_msvc_mul_overflow64(long long a, long long b, long long *result) {
    *result = (long long)((unsigned long long)a * (unsigned long long)b);
    if (a == 0 || b == 0) return 0;
    if ((a == -1 && b == LLONG_MIN) || (b == -1 && a == LLONG_MIN)) return 1;
    return *result / b != a;
}

#define __builtin_ctz(value) cf_msvc_ctz64((unsigned)(value))
#define __builtin_ctzl(value) cf_msvc_ctz64((unsigned long)(value))
#define __builtin_ctzll(value) cf_msvc_ctz64(value)
#define __builtin_clz(value) cf_msvc_clz32(value)
#define __builtin_clzl(value) cf_msvc_clz32((unsigned long)(value))
#define __builtin_clzll(value) cf_msvc_clz64(value)
#define __builtin_popcount(value) cf_msvc_popcount64((unsigned)(value))
#define __builtin_popcountl(value) cf_msvc_popcount64((unsigned long)(value))
#define __builtin_popcountll(value) cf_msvc_popcount64(value)
#define __builtin_add_overflow(a, b, result) cf_msvc_add_overflow64((a), (b), (result))
#define __builtin_sub_overflow(a, b, result) cf_msvc_sub_overflow64((a), (b), (result))
#define __builtin_mul_overflow(a, b, result) cf_msvc_mul_overflow64((a), (b), (result))
#define __builtin_expect(value, expected) (value)

#endif
