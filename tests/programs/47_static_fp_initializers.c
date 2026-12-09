/* Static initializers that convert between integer and floating-point
 * types, or compute in floating point: the constant evaluator must give
 * what the same expression gives at run time. */
#include <stdio.h>
#include <string.h>

static double d_cast = (double)1.5;
static double d_sum = 1.5 + 1;
static double d_quotient = 3 / 2.0;
static double d_u64 = (double)0xffffffffffffffffULL;
static double d_u64_tie = (double)0x8000000000000400ULL;
static double d_i64 = (double)-9223372036854775807LL;
static float f_u64 = (float)0xf000000000000800ULL;
static float f_round = (float)0x1000001;
static float f_from_double = (float)3.141592653589793;
static double d_ternary = 1 ? 2.5f : 1;
static double d_negative = -(0.5 * 3);
static int i_trunc = (int)-2.75;
static int i_ternary = 0.0 ? 1 : 2;
static unsigned u_big = 3e9;
static unsigned long long u64_big = 1.5e19;
static unsigned long long u64_float = (unsigned long long)13835058055282163712.0f;
static long long i64_low = (long long)-9223372036854775808.0;
static _Bool b_fraction = 0.25;
static _Bool b_zero = -0.0;
static signed char c_trunc = (signed char)-128.75;
static unsigned short us_trunc = 65535.5;
static int i_compare = (1.5 > 1) + (2.0 == 2) * 2 + (0.1f < 0.1) * 4;

static void show_f64(const char *name, double v) {
    unsigned long long b = 0;
    memcpy(&b, &v, 8);
    printf("%s %016llx\n", name, b);
}

static void show_f32(const char *name, float v) {
    unsigned int b = 0;
    memcpy(&b, &v, 4);
    printf("%s %08x\n", name, b);
}

int main(void) {
    show_f64("d_cast", d_cast);
    show_f64("d_sum", d_sum);
    show_f64("d_quotient", d_quotient);
    show_f64("d_u64", d_u64);
    show_f64("d_u64_tie", d_u64_tie);
    show_f64("d_i64", d_i64);
    show_f32("f_u64", f_u64);
    show_f32("f_round", f_round);
    show_f32("f_from_double", f_from_double);
    show_f64("d_ternary", d_ternary);
    show_f64("d_negative", d_negative);
    printf("i_trunc %d\n", i_trunc);
    printf("i_ternary %d\n", i_ternary);
    printf("u_big %u\n", u_big);
    printf("u64_big %llu\n", u64_big);
    printf("u64_float %llu\n", u64_float);
    printf("i64_low %lld\n", i64_low);
    printf("b_fraction %d\n", b_fraction);
    printf("b_zero %d\n", b_zero);
    printf("c_trunc %d\n", c_trunc);
    printf("us_trunc %u\n", us_trunc);
    printf("i_compare %d\n", i_compare);
    return 0;
}
