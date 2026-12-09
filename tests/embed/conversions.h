/* Conversions between the arithmetic types, at boundary values and values
 * that need rounding either way.  The host (conversions_host.c) builds the
 * expected results as static tables; the image builds the same tables and
 * converts the same values at run time and in folded local initializers.
 *
 * Values travel through memory, so that long double stays out of
 * signatures.  CONV_LD is the image's long double as the host sees it:
 * double where the image computes long double as double. */

#ifndef CONVERSIONS_H
#define CONVERSIONS_H

#include <float.h>
#include <string.h>

/* The library's view of the host's long double; see cfabric_ir.h. */
#ifdef CF_HOST_LDBL_MANT_DIG
#define CONV_HOST_LDBL_MANT_DIG CF_HOST_LDBL_MANT_DIG
#else
#define CONV_HOST_LDBL_MANT_DIG LDBL_MANT_DIG
#endif

/* Where the image computes long double as double: x87's format on
 * Windows, and binary128 on x86-64. */
#if (CONV_HOST_LDBL_MANT_DIG == 64 && defined(_WIN32)) || (CONV_HOST_LDBL_MANT_DIG == 113 && defined(__x86_64__))
#define CONV_LONG_DOUBLE_UNSUPPORTED 1
#else
#define CONV_LONG_DOUBLE_UNSUPPORTED 0
#endif

#if !defined(__CFABRIC__) && CONV_LONG_DOUBLE_UNSUPPORTED
#define CONV_LD double
#else
#define CONV_LD long double
#endif

/* Integer sources, as 64-bit patterns cast to each type. */
#define CONV_INTS(X, F, T) \
    X(0x0ULL, F, T) X(0x1ULL, F, T) X(0x2ULL, F, T) X(0x7fULL, F, T) X(0x80ULL, F, T) X(0xffULL, F, T) \
    X(0x7fffULL, F, T) X(0x8000ULL, F, T) X(0xffffULL, F, T) X(0x1000001ULL, F, T) X(0x1000003ULL, F, T) \
    X(0x7fffffffULL, F, T) X(0x80000000ULL, F, T) X(0x80000081ULL, F, T) X(0xffffffffULL, F, T) \
    X(0x100000000ULL, F, T) X(0x20000000000001ULL, F, T) X(0x20000000000003ULL, F, T) \
    X(0x7fffffffffffffffULL, F, T) X(0x8000000000000000ULL, F, T) X(0x8000000000000001ULL, F, T) \
    X(0x8000000000000400ULL, F, T) X(0x8000000000000401ULL, F, T) X(0x8000000000000c00ULL, F, T) \
    X(0x8000008000000000ULL, F, T) X(0x8000008000000001ULL, F, T) X(0x8000018000000000ULL, F, T) \
    X(0xc000000000000000ULL, F, T) X(0xf000000000000800ULL, F, T) X(0xfffffffffffffbffULL, F, T) \
    X(0xffffff7fffffffffULL, F, T) X(0xffffffff80000000ULL, F, T) X(0xffffffff7fffff7fULL, F, T) \
    X(0xfffffffffeffffffULL, F, T) X(0xfffffffffffffffeULL, F, T) X(0xffffffffffffffffULL, F, T)

/* Floating-point sources in range of each integer type, exact in float;
 * the _WIDE lists add values exact only in double. */
#define CONV_TO_B(X, F, T) \
    X(0.0, F, T) X(-0.0, F, T) X(0.25, F, T) X(-0.5, F, T) X(1.0, F, T) X(2.0, F, T) X(0x1p-130, F, T) \
    X(0x1p100, F, T)
#define CONV_TO_I8(X, F, T) \
    X(0.0, F, T) X(0.75, F, T) X(-0.75, F, T) X(1.0, F, T) X(-1.0, F, T) X(100.5, F, T) X(127.0, F, T) \
    X(127.75, F, T) X(-128.0, F, T) X(-128.75, F, T)
#define CONV_TO_U8(X, F, T) \
    X(0.0, F, T) X(0.75, F, T) X(-0.75, F, T) X(1.0, F, T) X(128.0, F, T) X(254.5, F, T) X(255.0, F, T) \
    X(255.75, F, T)
#define CONV_TO_I16(X, F, T) \
    X(0.5, F, T) X(-300.25, F, T) X(32767.0, F, T) X(32767.5, F, T) X(-32768.0, F, T) X(-32768.5, F, T)
#define CONV_TO_U16(X, F, T) \
    X(0.25, F, T) X(32768.0, F, T) X(65535.0, F, T) X(65535.5, F, T)
#define CONV_TO_I32(X, F, T) \
    X(-2.5, F, T) X(0x1p30, F, T) X(0x1.fffffep30, F, T) X(-0x1.fffffep30, F, T) X(-0x1p31, F, T)
#define CONV_TO_U32(X, F, T) \
    X(0.75, F, T) X(0x1p31, F, T) X(0x1.000002p31, F, T) X(0x1.fffffep31, F, T)
#define CONV_TO_I64(X, F, T) \
    X(3.5, F, T) X(-0x1.000002p40, F, T) X(0x1p62, F, T) X(0x1.fffffep62, F, T) X(-0x1.fffffep62, F, T) \
    X(-0x1p63, F, T)
#define CONV_TO_U64(X, F, T) \
    X(0.5, F, T) X(1.0, F, T) X(0x1p32, F, T) X(0x1.fffffep62, F, T) X(0x1p63, F, T) X(0x1.000002p63, F, T) \
    X(0x1.8p63, F, T) X(0x1.e00002p63, F, T) X(0x1.fffffep63, F, T)
#define CONV_WIDE_B(X, F, T) X(0x1p-1074, F, T) X(1e300, F, T)
#define CONV_WIDE_I8(X, F, T) X(127.99999999999999, F, T) X(-128.99999999999997, F, T)
#define CONV_WIDE_U8(X, F, T) X(255.99999999999997, F, T)
#define CONV_WIDE_I16(X, F, T) X(32767.999999999996, F, T)
#define CONV_WIDE_U16(X, F, T) X(65535.999999999993, F, T)
#define CONV_WIDE_I32(X, F, T) X(2147483647.0, F, T) X(2147483647.9999998, F, T) X(-2147483648.9999995, F, T)
#define CONV_WIDE_U32(X, F, T) X(4294967295.0, F, T) X(4294967295.9999995, F, T)
#define CONV_WIDE_I64(X, F, T) X(0x1.fffffffffffffp62, F, T) X(-0x1.fffffffffffffp62, F, T)
#define CONV_WIDE_U64(X, F, T) \
    X(0x1.0000000000001p63, F, T) X(0x1.8000000000001p63, F, T) X(0x1.fffffffffffffp63, F, T)

#define CONV_TO_B_WIDE(X, F, T) CONV_TO_B(X, F, T) CONV_WIDE_B(X, F, T)
#define CONV_TO_I8_WIDE(X, F, T) CONV_TO_I8(X, F, T) CONV_WIDE_I8(X, F, T)
#define CONV_TO_U8_WIDE(X, F, T) CONV_TO_U8(X, F, T) CONV_WIDE_U8(X, F, T)
#define CONV_TO_I16_WIDE(X, F, T) CONV_TO_I16(X, F, T) CONV_WIDE_I16(X, F, T)
#define CONV_TO_U16_WIDE(X, F, T) CONV_TO_U16(X, F, T) CONV_WIDE_U16(X, F, T)
#define CONV_TO_I32_WIDE(X, F, T) CONV_TO_I32(X, F, T) CONV_WIDE_I32(X, F, T)
#define CONV_TO_U32_WIDE(X, F, T) CONV_TO_U32(X, F, T) CONV_WIDE_U32(X, F, T)
#define CONV_TO_I64_WIDE(X, F, T) CONV_TO_I64(X, F, T) CONV_WIDE_I64(X, F, T)
#define CONV_TO_U64_WIDE(X, F, T) CONV_TO_U64(X, F, T) CONV_WIDE_U64(X, F, T)

/* Floating-point sources for the floating-point types, in range of float;
 * ties and near-ties for float's rounding, and subnormals. */
#define CONV_FPS(X, F, T) \
    X(0.0, F, T) X(-0.0, F, T) X(1.5, F, T) X(-2.75, F, T) X(3.141592653589793, F, T) \
    X(0x1.000001p0, F, T) X(0x1.000003p0, F, T) X(0x1.0000010000001p0, F, T) X(-0x1.000001p0, F, T) \
    X(0x1.fffffep127, F, T) X(0x1.fffffefffffffp127, F, T) X(0x1p-126, F, T) X(0x1p-149, F, T) \
    X(0x1.8p-149, F, T) X(1e-40, F, T) X(0x1p-1074, F, T)

/* Every conversion: source name and type, destination name and type, and
 * the source values.  Doubles beyond float's range go only to double and
 * long double, hence the second list of floating-point pairs. */
#define CONV_INT_TO_FP(X, p, IN, I) \
    X(p, IN, I, f32, float, CONV_INTS) X(p, IN, I, f64, double, CONV_INTS) X(p, IN, I, ld, CONV_LD, CONV_INTS)
#define CONV_FP_TO_INT(X, p, IN, I, LIST) \
    X(p, f32, float, IN, I, LIST) X(p, f64, double, IN, I, LIST##_WIDE) X(p, ld, CONV_LD, IN, I, LIST##_WIDE)
#define CONV_PAIRS(X, p) \
    CONV_INT_TO_FP(X, p, b, _Bool) CONV_INT_TO_FP(X, p, i8, signed char) \
    CONV_INT_TO_FP(X, p, u8, unsigned char) CONV_INT_TO_FP(X, p, i16, short) \
    CONV_INT_TO_FP(X, p, u16, unsigned short) CONV_INT_TO_FP(X, p, i32, int) \
    CONV_INT_TO_FP(X, p, u32, unsigned int) CONV_INT_TO_FP(X, p, i64, long long) \
    CONV_INT_TO_FP(X, p, u64, unsigned long long) \
    CONV_FP_TO_INT(X, p, b, _Bool, CONV_TO_B) CONV_FP_TO_INT(X, p, i8, signed char, CONV_TO_I8) \
    CONV_FP_TO_INT(X, p, u8, unsigned char, CONV_TO_U8) CONV_FP_TO_INT(X, p, i16, short, CONV_TO_I16) \
    CONV_FP_TO_INT(X, p, u16, unsigned short, CONV_TO_U16) CONV_FP_TO_INT(X, p, i32, int, CONV_TO_I32) \
    CONV_FP_TO_INT(X, p, u32, unsigned int, CONV_TO_U32) CONV_FP_TO_INT(X, p, i64, long long, CONV_TO_I64) \
    CONV_FP_TO_INT(X, p, u64, unsigned long long, CONV_TO_U64) \
    X(p, f32, float, f32, float, CONV_FPS) X(p, f32, float, f64, double, CONV_FPS) \
    X(p, f32, float, ld, CONV_LD, CONV_FPS) X(p, f64, double, f32, float, CONV_FPS) \
    X(p, ld, CONV_LD, f32, float, CONV_FPS) X(p, f64, double, f64, double, CONV_FPS_WIDE) \
    X(p, f64, double, ld, CONV_LD, CONV_FPS_WIDE) X(p, ld, CONV_LD, f64, double, CONV_FPS_WIDE) \
    X(p, ld, CONV_LD, ld, CONV_LD, CONV_FPS_WIDE)
#define CONV_FPS_WIDE(X, F, T) CONV_FPS(X, F, T) X(1e300, F, T) X(0x1.fffffffffffffp1023, F, T) X(-0x1p-1060, F, T)

#define CONV_SOURCE(v, F, T) (F)(v),
#define CONV_RESULT(v, F, T) (T)(F)(v),

/* The source values and the results, as constant initializers. */
#define CONV_TABLES(p, FN, F, TN, T, LIST)                    \
    const F p##src_##FN##_##TN[] = { LIST(CONV_SOURCE, F, T) }; \
    const T p##tab_##FN##_##TN[] = { LIST(CONV_RESULT, F, T) };

/* One conversion at run time, and all of them in a local initializer. */
#define CONV_FUNCTIONS(p, FN, F, TN, T, LIST)              \
    void p##run_##FN##_##TN(const void *in, void *out) {   \
        F x;                                               \
        T r;                                               \
        memcpy(&x, in, sizeof(x));                         \
        r = (T)x;                                          \
        memcpy(out, &r, sizeof(r));                        \
    }                                                      \
    void p##fold_##FN##_##TN(void *out) {                  \
        T r[] = { LIST(CONV_RESULT, F, T) };               \
        memcpy(out, r, sizeof(r));                         \
    }

#define CONV_DECLARE_TABLES(p, FN, F, TN, T, LIST) \
    extern const F p##src_##FN##_##TN[];            \
    extern const T p##tab_##FN##_##TN[];

#endif
