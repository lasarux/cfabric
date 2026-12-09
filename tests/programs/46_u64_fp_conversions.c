/* unsigned long long <-> float/double at and above 2^63, where a signed
 * conversion gives the wrong answer: at run time through values the
 * compiler cannot see, and folded from constants.  Rounding cases sit on
 * both sides of a tie, so the low-bit handling of large values shows too. */
#include <stdio.h>
#include <string.h>

static void show_f64(double v) {
    unsigned long long b = 0;
    memcpy(&b, &v, 8);
    printf("%016llx\n", b);
}

static void show_f32(float v) {
    unsigned int b = 0;
    memcpy(&b, &v, 4);
    printf("%08x\n", b);
}

static volatile unsigned long long s_ints[] = {
    0, 1, 12345, 0x7fffffffffffffffULL, 0x8000000000000000ULL, 0x8000000000000001ULL,
    0x8000000000000400ULL, 0x8000000000000401ULL, 0x8000000000000c00ULL,
    0x8000008000000000ULL, 0x8000008000000001ULL, 0x8000018000000000ULL,
    0xc000000000000000ULL, 0xf000000000000800ULL, 0xfffffffffffff800ULL,
    0xfffffffffffffbffULL, 0xffffff7fffffffffULL, 0xffffffffffffffffULL,
};

static volatile double s_doubles[] = {
    0.0, 0.75, 1.0, 9223372036854774784.0, 9223372036854775808.0,
    9223372036854777856.0, 13835058055282163712.0, 17293822569102706688.0,
    18446744073709549568.0,
};

static volatile float s_floats[] = {
    0.0f, 0.75f, 1.0f, 9223371487098961920.0f, 9223372036854775808.0f,
    9223373136366403584.0f, 13835058055282163712.0f, 17293822569102706688.0f,
    18446742974197923840.0f,
};

int main(void) {
    for (unsigned i = 0; i < sizeof(s_ints) / sizeof(s_ints[0]); i++) {
        unsigned long long v = s_ints[i];
        show_f64((double)v);
        show_f32((float)v);
    }
    for (unsigned i = 0; i < sizeof(s_doubles) / sizeof(s_doubles[0]); i++)
        printf("%016llx\n", (unsigned long long)s_doubles[i]);
    for (unsigned i = 0; i < sizeof(s_floats) / sizeof(s_floats[0]); i++)
        printf("%016llx\n", (unsigned long long)s_floats[i]);

    unsigned long long big = 0xf000000000000800ULL, all = 0xffffffffffffffffULL;
    unsigned long long tie = 0x8000000000000400ULL;
    double d = 13835058055282163712.0;
    float f = 13835058055282163712.0f;
    show_f64((double)big);
    show_f32((float)big);
    show_f64((double)all);
    show_f32((float)all);
    show_f64((double)tie);
    printf("%016llx\n", (unsigned long long)d);
    printf("%016llx\n", (unsigned long long)f);
    return 0;
}
