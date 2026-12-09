/* Aggregates passed by value across the image boundary.
 *
 * Compiled twice: into the test program with SELF and OTHER both host_, which
 * gives the reference results, and into an image with SELF img_ and OTHER
 * host_, so that every function on one side is called from the other, both
 * directly and through function pointers. */

#ifndef ABI_SHAPES_TYPES
#define ABI_SHAPES_TYPES

#include <stdarg.h>

struct s_ii { int a, b; };
struct s_c { signed char a; };
struct s_sc { short a; signed char b; };
struct s_c3 { signed char a, b, c; };
struct s_12 { int a; short b; signed char c, d; int e; };
struct s_ll { long long a, b; };
struct s_l4 { long long a, b, c, d; };
struct s_ff { float a, b; };
struct s_f3 { float a, b, c; };
struct s_d3 { double a, b, c; };
struct s_f4 { float a, b, c, d; };
struct s_di { double a; int b; };
struct s_id { int a; double b; };
struct s_nest { struct s_c3 c; struct s_ff f; short h; };
struct s_arr { signed char tag; int v[3]; };
union s_u { double d; long long l; int i[2]; };

#define FIELDS_s_ii(F) F(a) F(b)
#define FIELDS_s_c(F) F(a)
#define FIELDS_s_sc(F) F(a) F(b)
#define FIELDS_s_c3(F) F(a) F(b) F(c)
#define FIELDS_s_12(F) F(a) F(b) F(c) F(d) F(e)
#define FIELDS_s_ll(F) F(a) F(b)
#define FIELDS_s_l4(F) F(a) F(b) F(c) F(d)
#define FIELDS_s_ff(F) F(a) F(b)
#define FIELDS_s_f3(F) F(a) F(b) F(c)
#define FIELDS_s_d3(F) F(a) F(b) F(c)
#define FIELDS_s_f4(F) F(a) F(b) F(c) F(d)
#define FIELDS_s_di(F) F(a) F(b)
#define FIELDS_s_id(F) F(a) F(b)
#define FIELDS_s_nest(F) F(c.a) F(c.b) F(c.c) F(f.a) F(f.b) F(h)
#define FIELDS_s_arr(F) F(tag) F(v[0]) F(v[1]) F(v[2])
#define FIELDS_s_u(F) F(i[0]) F(i[1])

#define ABI_SHAPES(X) \
    X(struct, s_ii) X(struct, s_c) X(struct, s_sc) X(struct, s_c3) X(struct, s_12) \
    X(struct, s_ll) X(struct, s_l4) X(struct, s_ff) X(struct, s_f3) X(struct, s_d3) \
    X(struct, s_f4) X(struct, s_di) X(struct, s_id) X(struct, s_nest) X(struct, s_arr) \
    X(union, s_u)

#define ABI_SET(f) v.f = seed + 3 * k++;
#define ABI_ADD(f) h = h * 31 + (long long)(v.f * 2);

#define ABI_OPS(K, T) \
    struct ops_##T { \
        K T (*make)(int seed); \
        long long (*sum)(K T v); \
        long long (*mix)(int a, double b, K T v, long long c, K T w, float d); \
        long long (*late)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                          long long a5, long long a6, double d0, double d1, double d2, double d3, \
                          double d4, double d5, double d6, K T v, signed char c, K T w, short s); \
        long long (*spill)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                           long long a5, long long a6, long long a7, double d0, double d1, double d2, \
                           double d3, double d4, double d5, double d6, double d7, K T v, int x, K T w); \
        long long (*edge)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                          double d0, double d1, double d2, double d3, double d4, double d5, \
                          double d6, K T v, K T w, int x); \
        K T (*echo)(int a, K T v, double d); \
        long long (*va)(int n, ...); \
    };

ABI_SHAPES(ABI_OPS)

#endif

#define ABI_CAT_(a, b) a##b
#define ABI_CAT(a, b) ABI_CAT_(a, b)
#define ABI_SELF(name) ABI_CAT(SELF, name)
#define ABI_OTHER(name) ABI_CAT(OTHER, name)

#define ABI_SIDE(K, T) \
    K T ABI_SELF(make_##T)(int seed) { \
        K T v = {0}; \
        int k = 0; \
        FIELDS_##T(ABI_SET) \
        return v; \
    } \
    long long ABI_SELF(sum_##T)(K T v) { \
        long long h = 7; \
        FIELDS_##T(ABI_ADD) \
        return h; \
    } \
    long long ABI_SELF(mix_##T)(int a, double b, K T v, long long c, K T w, float d) { \
        long long h = ABI_SELF(sum_##T)(v) * 3 + ABI_SELF(sum_##T)(w); \
        return ((h * 31 + a) * 31 + (long long)(b * 2) + c * 5) * 31 + (long long)(d * 4); \
    } \
    long long ABI_SELF(late_##T)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                                 long long a5, long long a6, double d0, double d1, double d2, double d3, \
                                 double d4, double d5, double d6, K T v, signed char c, K T w, short s) { \
        long long h = a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4 + 6 * a5 + 7 * a6; \
        h = h * 31 + (long long)((d0 + 2 * d1 + 3 * d2 + 4 * d3 + 5 * d4 + 6 * d5 + 7 * d6) * 2); \
        return ((h * 31 + ABI_SELF(sum_##T)(v)) * 31 + c) * 31 + ABI_SELF(sum_##T)(w) * 7 + s; \
    } \
    long long ABI_SELF(spill_##T)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                                  long long a5, long long a6, long long a7, double d0, double d1, \
                                  double d2, double d3, double d4, double d5, double d6, double d7, \
                                  K T v, int x, K T w) { \
        long long h = a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4 + 6 * a5 + 7 * a6 + 8 * a7; \
        h = h * 31 + (long long)((d0 + 2 * d1 + 3 * d2 + 4 * d3 + 5 * d4 + 6 * d5 + 7 * d6 + 8 * d7) * 2); \
        return ((h * 31 + ABI_SELF(sum_##T)(v)) * 31 + x) * 31 + ABI_SELF(sum_##T)(w); \
    } \
    long long ABI_SELF(edge_##T)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                                 double d0, double d1, double d2, double d3, double d4, double d5, \
                                 double d6, K T v, K T w, int x) { \
        long long h = a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4; \
        h = h * 31 + (long long)((d0 + 2 * d1 + 3 * d2 + 4 * d3 + 5 * d4 + 6 * d5 + 7 * d6) * 2); \
        return ((h * 31 + ABI_SELF(sum_##T)(v)) * 31 + ABI_SELF(sum_##T)(w)) * 31 + x; \
    } \
    K T ABI_SELF(echo_##T)(int a, K T v, double d) { \
        K T w = ABI_SELF(make_##T)(a + (int)d); \
        return a ? v : w; \
    } \
    ABI_VA_DEFINITION(K, T) \
    const struct ops_##T ABI_SELF(ops_##T) = { \
        ABI_SELF(make_##T), ABI_SELF(sum_##T), ABI_SELF(mix_##T), ABI_SELF(late_##T), \
        ABI_SELF(spill_##T), ABI_SELF(edge_##T), ABI_SELF(echo_##T), ABI_VA_POINTER(T), \
    }; \
    long long ABI_SELF(drive_##T)(int seed) { \
        K T v = ABI_OTHER(make_##T)(seed); \
        K T w = ABI_OTHER(make_##T)(seed + 100); \
        long long h = ABI_OTHER(sum_##T)(v); \
        h = h * 31 + ABI_OTHER(mix_##T)(1, 2.5, v, 3, w, 4.5f); \
        h = h * 31 + ABI_OTHER(late_##T)(1, 2, 3, 4, 5, 6, 7, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, v, -3, w, 9); \
        h = h * 31 + ABI_OTHER(spill_##T)(1, 2, 3, 4, 5, 6, 7, 8, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, \
                                          v, -11, w); \
        h = h * 31 + ABI_OTHER(edge_##T)(1, 2, 3, 4, 5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, v, w, 13); \
        h = h * 31 + ABI_OTHER(sum_##T)(ABI_OTHER(echo_##T)(5, w, 1.0)); \
        h = h * 31 + ABI_OTHER(sum_##T)(ABI_OTHER(echo_##T)(0, w, 2.0)); \
        h = h * 31 + ABI_OTHER(va_##T)(2, v, 7, 2.5f, w, -1); \
        return h; \
    } \
    long long ABI_SELF(drive_ptr_##T)(int seed, const struct ops_##T *ops) { \
        K T v = ops->make(seed); \
        K T w = ops->make(seed + 100); \
        long long h = ops->sum(v); \
        h = h * 31 + ops->mix(1, 2.5, v, 3, w, 4.5f); \
        h = h * 31 + ops->late(1, 2, 3, 4, 5, 6, 7, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, v, -3, w, 9); \
        h = h * 31 + ops->spill(1, 2, 3, 4, 5, 6, 7, 8, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, v, -11, w); \
        h = h * 31 + ops->edge(1, 2, 3, 4, 5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, v, w, 13); \
        h = h * 31 + ops->sum(ops->echo(5, w, 1.0)); \
        h = h * 31 + ops->sum(ops->echo(0, w, 2.0)); \
        if (ops->va) h = h * 31 + ops->va(2, v, 7, 2.5f, w, -1); \
        return h; \
    }

/* va_T (n, ...) takes n pairs of (T, int), a double, then a T and an int. */
#define ABI_VA_BODY(K, T) \
    { \
        va_list ap; \
        long long h = n; \
        va_start(ap, n); \
        for (int i = 0; i < n; i++) { \
            K T v = va_arg(ap, K T); \
            h = h * 31 + ABI_SELF(sum_##T)(v); \
            h = h * 31 + va_arg(ap, int); \
            if (i == 0) h = h * 31 + (long long)(va_arg(ap, double) * 4); \
        } \
        va_end(ap); \
        return h; \
    }

#ifdef ABI_SHAPES_VA_IN_IMAGE
#define ABI_VA_DEFINITION(K, T) \
    long long ABI_SELF(va_##T)(int n, ...) ABI_VA_BODY(K, T) \
    long long ABI_SELF(self_va_##T)(int seed) { \
        K T v = ABI_SELF(make_##T)(seed); \
        K T w = ABI_SELF(make_##T)(seed + 100); \
        long long h = ABI_SELF(va_##T)(2, v, 7, 2.5f, w, -1); \
        return h * 31 + ABI_SELF(va_##T)(1, w, 1, -3.5); \
    }
#define ABI_VA_POINTER(T) ABI_SELF(va_##T)
#else
#define ABI_VA_DEFINITION(K, T)
#define ABI_VA_POINTER(T) 0
#endif

#define ABI_DECLARE(K, T) \
    K T ABI_OTHER(make_##T)(int seed); \
    long long ABI_OTHER(sum_##T)(K T v); \
    long long ABI_OTHER(mix_##T)(int a, double b, K T v, long long c, K T w, float d); \
    long long ABI_OTHER(late_##T)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                                  long long a5, long long a6, double d0, double d1, double d2, double d3, \
                                  double d4, double d5, double d6, K T v, signed char c, K T w, short s); \
    long long ABI_OTHER(spill_##T)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                                   long long a5, long long a6, long long a7, double d0, double d1, \
                                   double d2, double d3, double d4, double d5, double d6, double d7, \
                                   K T v, int x, K T w); \
    long long ABI_OTHER(edge_##T)(long long a0, long long a1, long long a2, long long a3, long long a4, \
                                  double d0, double d1, double d2, double d3, double d4, double d5, \
                                  double d6, K T v, K T w, int x); \
    K T ABI_OTHER(echo_##T)(int a, K T v, double d); \
    long long ABI_OTHER(va_##T)(int n, ...);

#ifdef ABI_SHAPES_DECLARE_OTHER
ABI_SHAPES(ABI_DECLARE)
#endif

ABI_SHAPES(ABI_SIDE)
