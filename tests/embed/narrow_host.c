/* Host side of the narrow-integer checks, built with optimization so the
 * compiler passes and returns these values the way real host code does. */
#include "narrow.h"

#include <stdarg.h>

#define NARROW_HOST(name, type, size, value, bits) \
    long long host_take_##name(type v) { return v; } \
    type host_ret_##name(void) { return (type)(value); } \
    uint64_t host_dirty_##name(void) { return NARROW_DIRTY(size, bits); } \
    long long host_va_##name(int n, ...) { \
        va_list ap; \
        long long sum = 0; \
        va_start(ap, n); \
        for (int i = 0; i < n; i++) sum = sum * 1000 + (long long)(type)va_arg(ap, int); \
        va_end(ap); \
        return sum; \
    }

NARROW_TYPES(NARROW_HOST)
