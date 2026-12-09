/* Implementation-defined type properties that code on both sides of the
 * image boundary relies on: plain char, wchar_t, enums, bit-fields and
 * struct layout.  Shared by the test program, its host functions
 * (types_host.c) and, as source, the image. */

#ifndef TYPES_H
#define TYPES_H

#include <stdarg.h>
#include <stddef.h>

enum types_small { TYPES_SMALL_A = 1, TYPES_SMALL_B = 200 };
enum types_negative { TYPES_NEGATIVE = -1 };
enum types_high { TYPES_HIGH = 0x7FFFFFFF };

struct types_chars {
    char a;
    signed char b;
    unsigned char c;
    char d[3];
    short s;
    char e;
};

struct types_wide {
    char c;
    wchar_t w;
    short s;
    wchar_t v[2];
};

struct types_bits {
    char c;
    int a : 3;
    unsigned int b : 5;
    int d : 20;
    short e : 4;
    char f : 2;
    long long g : 33;
    int h : 7;
    unsigned char i;
    int : 0;
    int j : 9;
};

struct types_more_bits {
    short a : 9;
    int b : 2;
    char c;
    unsigned short d : 15;
    unsigned short e : 3;
    long long f : 5;
};

struct types_layout {
    char c1;
    long long ll;
    char c2;
    double d;
    char c3;
    _Bool b;
    enum types_small e;
    char c4;
};

/* Sets every field from `seed` (0-9), within its width, and sums them. */
#define TYPES_CHARS_FILL(s, seed)                 \
    do {                                          \
        (s)->a = (char)(0x80 + (seed));           \
        (s)->b = (signed char)(0xF0 + (seed));    \
        (s)->c = (unsigned char)(0xE0 + (seed));  \
        (s)->d[0] = (char)(0xC0 + (seed));        \
        (s)->d[1] = 0;                            \
        (s)->d[2] = (char)(0xFF - (seed));        \
        (s)->s = (short)(-1000 - (seed));         \
        (s)->e = (char)(0x81 + (seed));           \
    } while (0)
#define TYPES_CHARS_SUM(s) \
    ((s)->a * 3LL + (s)->b * 5 + (s)->c * 7 + (s)->d[0] * 11 + (s)->d[2] * 13 + (s)->s * 17 + (s)->e * 19)

#define TYPES_WIDE_FILL(s, seed)                  \
    do {                                          \
        (s)->c = (char)(0x90 + (seed));           \
        (s)->w = (wchar_t)(0xFFF0 + (seed));      \
        (s)->s = (short)(-7 - (seed));            \
        (s)->v[0] = (wchar_t)-1;                  \
        (s)->v[1] = (wchar_t)(0x8001 + (seed));   \
    } while (0)
#define TYPES_WIDE_SUM(s) \
    ((s)->c * 3LL + (long long)(s)->w * 5 + (s)->s * 7 + (long long)(s)->v[0] * 11 + (long long)(s)->v[1] * 13)

#define TYPES_BITS_FILL(b, seed)                     \
    do {                                             \
        (b)->c = (char)((seed) + 1);                 \
        (b)->a = -3;                                 \
        (b)->b = 17u + (unsigned)(seed);             \
        (b)->d = -300000 + (seed);                   \
        (b)->e = -5;                                 \
        (b)->f = 1;                                  \
        (b)->g = -4000000000LL - (seed);             \
        (b)->h = -60 + (seed);                       \
        (b)->i = (unsigned char)(200 + (seed));      \
        (b)->j = -200 + (seed);                      \
    } while (0)
/* GCC does arithmetic on a bit-field wider than int in the field's own width:
 * the casts keep the sums in 64 bits on every compiler. */
#define TYPES_BITS_SUM(b)                                                                    \
    ((long long)(b)->c * 3 + (b)->a * 5 + (long long)(b)->b * 7 + (long long)(b)->d * 11 + \
     (b)->e * 13 + (b)->f * 17 + (long long)(b)->g * 19 + (b)->h * 23 + (b)->i * 29 + (b)->j * 31)

#define TYPES_MORE_FILL(b, seed)          \
    do {                                  \
        (b)->a = -200 + (seed);           \
        (b)->b = -2;                      \
        (b)->c = (char)(0x90 + (seed));   \
        (b)->d = 30000u + (seed);         \
        (b)->e = 5;                       \
        (b)->f = -11;                     \
    } while (0)
#define TYPES_MORE_SUM(b) \
    ((long long)(b)->a * 3 + (b)->b * 5 + (long long)(b)->c * 7 + (long long)(b)->d * 11 + (b)->e * 13 + (long long)(b)->f * 17)

#define TYPES_LAYOUT_FILL(l, seed)              \
    do {                                        \
        (l)->c1 = (char)(0xA0 + (seed));        \
        (l)->ll = -123456789012LL - (seed);     \
        (l)->c2 = (char)(0xB0 + (seed));        \
        (l)->d = 2.5 + (seed);                  \
        (l)->c3 = (char)(0xC0 + (seed));        \
        (l)->b = 1;                             \
        (l)->e = TYPES_SMALL_B;                 \
        (l)->c4 = (char)(0xD0 + (seed));        \
    } while (0)
#define TYPES_LAYOUT_SUM(l)                                                                          \
    ((l)->c1 * 3LL + (l)->ll * 5 + (l)->c2 * 7 + (long long)((l)->d * 11) + (l)->c3 * 13 + (l)->b * 17 + \
     (l)->e * 19 + (l)->c4 * 23)

/* The functions each side offers the other, named with `prefix`. */
#define TYPES_FUNCTIONS(prefix)                                                                      \
    long long prefix##char_take(char c) { return c; }                                              \
    char prefix##char_ret(int v) { return (char)v; }                                               \
    long long prefix##char_va(int n, ...) {                                                        \
        va_list ap;                                                                                \
        long long sum = 0;                                                                         \
        va_start(ap, n);                                                                           \
        for (int i = 0; i < n; i++) sum = sum * 1000 + (char)va_arg(ap, int);                      \
        va_end(ap);                                                                                \
        return sum;                                                                                \
    }                                                                                              \
    long long prefix##va_pointer_sum(int n, va_list *ap) {                                         \
        long long sum = 0;                                                                         \
        for (int i = 0; i < n; i++) sum = sum * 10 + va_arg(*ap, int);                             \
        return sum;                                                                                \
    }                                                                                              \
    long long prefix##wchar_take(wchar_t c) { return c; }                                          \
    wchar_t prefix##wchar_ret(int v) { return (wchar_t)v; }                                        \
    long long prefix##chars_sum(const struct types_chars *s) { return TYPES_CHARS_SUM(s); }        \
    void prefix##chars_fill(struct types_chars *s, int seed) { TYPES_CHARS_FILL(s, seed); }        \
    long long prefix##wide_sum(const struct types_wide *s) { return TYPES_WIDE_SUM(s); }           \
    void prefix##wide_fill(struct types_wide *s, int seed) { TYPES_WIDE_FILL(s, seed); }           \
    long long prefix##bits_sum(const struct types_bits *b) { return TYPES_BITS_SUM(b); }           \
    void prefix##bits_fill(struct types_bits *b, int seed) { TYPES_BITS_FILL(b, seed); }           \
    long long prefix##more_sum(const struct types_more_bits *b) { return TYPES_MORE_SUM(b); }      \
    void prefix##more_fill(struct types_more_bits *b, int seed) { TYPES_MORE_FILL(b, seed); }      \
    long long prefix##layout_sum(const struct types_layout *l) { return TYPES_LAYOUT_SUM(l); }     \
    void prefix##layout_fill(struct types_layout *l, int seed) { TYPES_LAYOUT_FILL(l, seed); }

#define TYPES_DECLARATIONS(prefix)                               \
    long long prefix##char_take(char c);                         \
    char prefix##char_ret(int v);                                \
    long long prefix##char_va(int n, ...);                       \
    long long prefix##va_pointer_sum(int n, va_list *ap);        \
    long long prefix##wchar_take(wchar_t c);                     \
    wchar_t prefix##wchar_ret(int v);                            \
    long long prefix##chars_sum(const struct types_chars *s);    \
    void prefix##chars_fill(struct types_chars *s, int seed);    \
    long long prefix##wide_sum(const struct types_wide *s);      \
    void prefix##wide_fill(struct types_wide *s, int seed);      \
    long long prefix##bits_sum(const struct types_bits *b);      \
    void prefix##bits_fill(struct types_bits *b, int seed);      \
    long long prefix##more_sum(const struct types_more_bits *b); \
    void prefix##more_fill(struct types_more_bits *b, int seed); \
    long long prefix##layout_sum(const struct types_layout *l);  \
    void prefix##layout_fill(struct types_layout *l, int seed);

TYPES_DECLARATIONS(host_)

#endif
