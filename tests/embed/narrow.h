/* Integers narrower than 64 bits crossing the image boundary.  Shared by the
 * test program, its optimized host functions (narrow_host.c) and, as source,
 * the image. */

#ifndef NARROW_H
#define NARROW_H

#include <stddef.h>
#include <stdint.h>

enum narrow_color { NARROW_RED = -2, NARROW_GREEN = 7 };

/* name, type, size in bytes, a value, the low bits that encode it */
#define NARROW_TYPES(X) \
    X(sc, signed char, 1, -1, 0xFF) \
    X(uc, unsigned char, 1, 200, 0xC8) \
    X(ss, short, 2, -300, 0xFED4) \
    X(us, unsigned short, 2, 60000, 0xEA60) \
    X(si, int, 4, -5, 0xFFFFFFFB) \
    X(ui, unsigned int, 4, 4000000000u, 0xEE6B2800) \
    X(b, _Bool, 1, 1, 0x01) \
    X(c, char, 1, 200, 0xC8) \
    X(wc, wchar_t, sizeof(wchar_t), -2, (UINT64_C(1) << (8 * sizeof(wchar_t))) - 2) \
    X(e, enum narrow_color, 4, NARROW_RED, 0xFFFFFFFE)

/* The encoding of a value with every bit above it set to garbage. */
#define NARROW_DIRTY(size, bits) \
    ((UINT64_C(0xA5A5A5A5A5A5A5A5) & ~((UINT64_C(1) << ((size) * 8)) - 1u)) | (uint64_t)(bits))

#define NARROW_HOST_DECLS(name, type, size, value, bits) \
    long long host_take_##name(type v); \
    type host_ret_##name(void); \
    uint64_t host_dirty_##name(void); \
    long long host_va_##name(int n, ...);

NARROW_TYPES(NARROW_HOST_DECLS)

#endif
