#!/usr/bin/env python3
"""Regression tests for the correctness fixes (silent-miscompile class).

Two shapes of test:

  * differential -- the program is legal C, clang is the oracle, and both
    compilers must produce byte-identical output.  These guard against the
    fixes having broken something that used to work.
  * negative     -- the program is invalid or over a hard compiler limit, and
    CFabric must REJECT it with a specific diagnostic instead of compiling it
    into something that corrupts memory or miscompiles at run time.

Covered here:
  C1  128-bit liveness bitsets vs MAX_LOCALS=512  (>=128 flip-flops)
  C2  argument-count validation on direct / extern / indirect calls
  C3  global array & designator initializer bounds
  C4  local 2-D / struct-row initializer bounds
  C5  sizeof(expr) rollback of s_var_wire / consts / labels / locals
  C6  cf_type_size() uint32 wrap, and the data-arena add that used to wrap
  C7  self-tail-call indexing param_types[16] with nargs up to 64
  C8  pnames[16] written before the "too many parameters" guard
  C9  32-deep break/continue stack with no bounds check
  C10 #error / unknown directives silently ignored, #if stack overflow
  LN  diagnostic line numbers after #include
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
CF_X64 = os.path.join(ROOT, "cfabric-x64")


def run(cmd, cwd=None, timeout=300):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=timeout)


def oracle(path, td, tag):
    """Compile+run with clang; return stdout, or None if clang rejects it."""
    ref = os.path.join(td, "ref_" + tag)
    r = run(["clang", "-O1", "-std=c99", path, "-o", ref])
    if r.returncode != 0:
        return None
    return run([ref], td).stdout


# --------------------------------------------------------------------------
# Legal programs: must match clang exactly.
# --------------------------------------------------------------------------
def differential_cases():
    out = {}

    out["tentative_global_address_initializer"] = r"""
        #include <stdio.h>
        int value;
        int *pointer = &value;
        int values[2];
        int *element = &values[1];
        int value = 7;
        int values[2] = {11, 13};
        int main(void) {
            printf("%d %d %d %d\n", pointer == &value, *pointer,
                   element == &values[1], *element);
            return 0;
        }
    """

    out["extern_global_address_initializer"] = r"""
        #include <stdio.h>
        extern int value;
        static int *pointer = &value;
        int value = 7;

        typedef int (*Handler)(void);
        static int handler(void) { return 29; }
        extern Handler handlers[2];
        static Handler *selected = &handlers[1];
        Handler handlers[2] = {0, handler};

        int main(void) {
            printf("%d %d %d\n", pointer == &value, *pointer, (*selected)());
            return 0;
        }
    """

    out["inline_assembly_barrier"] = r"""
        #include <stdio.h>
        static int input(int *n) { return (*n)++; }
        int main(int argc, char **argv) {
            int n = 3;
            __asm__ volatile ("" :: "r"(input(&n)), "r"(argv) : "memory");
            if (argc > 2) {
        #ifdef __aarch64__
                __asm__ __volatile__ ("brk #45");
        #elif defined(__x86_64__)
                __asm__ ("int3");
        #endif
            }
            printf("%d\n", n);
            return 0;
        }
    """

    out["postfix_qualifiers"] = """
        #include <stdio.h>
        typedef struct Value { int n; } Value;
        typedef Value const *volatile ValuePtr;
        enum Count { COUNT = 7 };
        int read_value(struct Value const *v) { return v->n; }
        int main(void) {
            Value value = { COUNT };
            ValuePtr p = &value;
            enum Count const count = COUNT;
            int (*volatile read)(Value const *) = read_value;
            printf("%d %d\\n", read(p), count);
            return 0;
        }
    """

    nlocals = 24
    locals_decl = "; ".join(f"int n{i} = {i}" for i in range(nlocals))
    locals_sum = " + ".join(f"n{i}" for i in range(nlocals))
    out["indexed_local_shadowing"] = f"""
        #include <stdio.h>
        int main(void) {{
            {locals_decl};
            int value = 5, result = 0;
            {{
                int value = 11;
                {{
                    int value = 13;
                    result += value;
                }}
                result += value;
            }}
            {{
                int value = 17;
                result += value;
            }}
            printf("%d %d %d\\n", result, value, {locals_sum});
            return 0;
        }}
    """

    out["call_and_subscript_assignment"] = r"""
        #include <stdio.h>
        typedef struct { int value; } Entry;
        static Entry table[2];
        static Entry *entries(int *calls) { ++*calls; return table; }
        static int add_one(int n) { return n + 1; }
        int main(void) {
            int calls = 0, index = 0;
            entries(&calls)[index = 1].value += add_one(add_one(3));
            int numbers[2] = {4, 5};
            int *cursor = numbers;
            cursor++[0] += 2;
            int result = entries(&calls)[index].value;
            printf("%d %d %d %d %d\n", result, index, numbers[0], cursor[0], add_one(calls));
            return 0;
        }
    """
    out["variadic_macros"] = """
        #include <stdio.h>
        #define VALUE 13
        #define PRINT(...) printf(__VA_ARGS__)
        #define FORWARD(fmt, ...) PRINT(fmt, __VA_ARGS__)
        #define OPTIONAL(fmt, ...) printf(fmt, ## __VA_ARGS__)
        #define STRINGIFY(...) #__VA_ARGS__
        #define SELECT(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p,q,r,...) r
        #define ALIAS OPTIONAL
        #define PICK(first, ...) first
        #define INDIRECT() PICK(ALIAS, PRINT)
        int main(void) {
            FORWARD("%d %d %d\\n", VALUE, (1, 2), 3);
            OPTIONAL("empty\\n");
            OPTIONAL("%d\\n", VALUE);
            PRINT("%s\\n", STRINGIFY(a, b));
            PRINT("%s\\n", STRINGIFY());
            PRINT("%d\\n", SELECT(0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,17,0));
            ALIAS("alias\\n");
            INDIRECT()("%d\\n", VALUE);
            return 0;
        }
    """

    out["macro_numeric_tokens"] = """
        #include <stdio.h>
        #define L (100 + 1)
        #define e2 23
        #define HEX(abc, f) (0xabc + .5f + abc + f)
        #if 4L != 4
        #error a numeric suffix was expanded in a directive
        #endif
        int main(void) {
            printf("%ld %d %d\\n", 1L << 31, (int)1e2, (int)HEX(1, 2));
            return 0;
        }
    """

    out["preprocessor_defined_tokens"] = r"""
        #include <stdio.h>
        #define undefined 7
        #define pre_defined 3
        #define defined_name 9
        #define ALIAS absent
        #if undefined != 7 || pre_defined != 3 || defined_name != 9
        #error defined inside an identifier must not be rewritten
        #endif
        #if !defined ALIAS || defined(absent) || !defined (undefined)
        #error defined tests the original macro name
        #endif
        int main(void) { printf("%d\n", undefined + pre_defined + defined_name); return 0; }
    """

    out["preprocessor_integer_conditions"] = r"""
        #include <stdio.h>
        #if -1 < 1U || (1 ? -1 : 0U) < 0 || (0 ? 1U : -1) < 0
        #error unsigned comparison or conditional conversion failed
        #endif
        #if (~0ULL >> 63) != 1 || (0xFFFFFFFFFFFFFFFF >> 63) != 1 || (-1 >> 1U) != -1
        #error shift signedness must come from the left operand
        #endif
        #if ((0ULL - 1) / 3) != 0x5555555555555555ULL || (-7 / 3) != -2 || (-7 % 3) != -1
        #error integer division or remainder is incorrect
        #endif
        #if 0 && (1 / 0)
        #error && failed to short-circuit
        #elif (1 || (1 / 0)) && (1 ? 1 : (1 / 0)) && '\x64' == 'd' && ((0U || 1U) - 2) < 0
        #define CONDITION_RESULT 42
        #else
        #error conditional evaluation failed
        #endif
        int main(void) { printf("%d\n", CONDITION_RESULT); return 0; }
    """

    out["count_leading_zeros"] = """
        int main(void) {
            for (int i = 0; i < 32; i++) {
                volatile unsigned int value = 1U << i;
                if (__builtin_clz(value) != 31 - i) return 1;
            }
            for (int i = 0; i < 64; i++) {
                volatile unsigned long long value = 1ULL << i;
                if (__builtin_clzll(value) != 63 - i ||
                    __builtin_clzl((unsigned long)value) != 63 - i) return 2;
            }
            return 0;
        }
    """

    out["hexadecimal_floating_literals"] = """
        #define p63 9
        static double high = 0x1p63;
        static float fraction = 0X.Ap-3F;
        static long double wide = 0x1.8P+1L;
        int main(void) {
            return high != 9223372036854775808.0 || fraction != 0.078125f ||
                   wide != 3.0L || 0x20e5 != 8421 || 0x1.ep+2 != 7.5;
        }
    """

    out["dynamic_stack_allocations"] = """
        #if defined(__aarch64__)
        #include <alloca.h>
        #include <stdarg.h>
        #include <stdint.h>
        static long sum(long a, long b, long c, long d, long e, long f, long g,
                        long h, long i, long j, long k, long l) {
            return a + b + c + d + e + f + g + h + i + j + k + l;
        }
        static long probe(size_t n, ...) {
            char fixed[1024];
            volatile unsigned char *p = alloca(n);
            volatile unsigned char *q = alloca(n + 11);
            if (p == q || (((uintptr_t)p | (uintptr_t)q) & 15)) return -1;
            fixed[1023] = p[0] = 4;
            p[n - 1] = 5;
            q[0] = 6;
            q[n + 10] = 7;
            va_list ap;
            va_start(ap, n);
            long value = va_arg(ap, long);
            va_end(ap);
            long (*volatile call)(long, long, long, long, long, long, long, long, long, long, long, long) = sum;
            return call(1,2,3,4,5,6,7,8,9,10,11,value) + fixed[1023] + p[0] + p[n-1] + q[0] + q[n+10];
        }
        static int recurse(int n, int *previous) {
            if (previous && *previous != n + 1) return 1;
            int *local = alloca(sizeof(*local) + n);
            *local = n;
            if (n) return recurse(n - 1, local);
            return local == previous;
        }
        int main(void) { return probe(511, 12L) != 104 || probe(8191, 13L) != 105 || recurse(6, 0); }
        #else
        int main(void) { return 0; }
        #endif
    """

    out["goto_inside_counted_loop"] = """
        int main(void) {
            int sum = 0, i = 1;
            goto entry;
            for (i = 0; i < 3; i++) {
                sum += 10;
            entry:
                sum += i;
            }
            return sum != 13;
        }
    """

    out["switch_labels_inside_counted_loops"] = """
        static int case_entry(int selector) {
            int sum = 0, i = 1;
            switch (selector) {
            case 0:
                for (i = 0; i < 4; i++) {
                    sum++;
                case 1:
                    sum += 2;
                }
            }
            return sum;
        }
        static int default_entry(int selector) {
            int sum = 0, i = 1;
            switch (selector) {
            case 0:
                for (i = 0; i < 8; i++) {
                    sum++;
                default:
                    sum += 2;
                }
            }
            return sum;
        }
        int main(void) {
            return case_entry(0) != 12 || case_entry(1) != 8 ||
                   default_entry(0) != 24 || default_entry(1) != 20;
        }
    """

    out["switch_case_ranges"] = """
        #include <stdio.h>
        static int signed_range(int x) {
            switch (x) { case -4 ... 6: return 1; case 7: return 2; default: return 0; }
        }
        static int unsigned_range(unsigned long x) {
            switch (x) {
            case 0x7fffffffffffffffUL ... 0x8000000000000001UL: return 3;
            default: return 0;
            }
        }
        int main(void) {
            for (int i = -5; i <= 8; ++i) printf("%d", signed_range(i));
            for (unsigned long i = 0x7ffffffffffffffeUL; i < 0x8000000000000003UL; ++i)
                printf("%d", unsigned_range(i));
            return 0;
        }
    """

    out["macro_token_boundaries"] = """
        #include <stdio.h>
        #define ERR_UND -1
        #define NEGATE(x) -x
        #define PLUS() +
        #define ID() a
        #define PASTE(l, r) l ## r
        static int table[2] = {[-ERR_UND] = 4};
        int main(void) {
            int a = 2, b = 3;
            int sum = ID()PLUS()+b;
            PASTE(-, -)a;
            printf("%d %d %d %d\\n", table[1], NEGATE(-5), sum, a);
            return 0;
        }
    """

    out["empty_token_paste_operands"] = """
        #define DECL(a) int a ## run(void);
        #define TRIPLE(a, b, c) a ## b ## c
        #define SEPARATE(a, b) +a ## b
        DECL()
        static int any_name(void) { return 4; }
        int run(void) { return TRIPLE(any, , _name)() + TRIPLE(, , any_name)(); }
        int main(void) { return run() != 8 || SEPARATE(, +) 5 != 5; }
    """

    out["multiline_macro_comments"] = """
        #include <stdio.h>
        #define PACK(declaration) declaration __attribute__((packed))
        PACK(
        struct Record {
            char byte; // Keep collecting the outer invocation.
            PACK(struct { char tag; // This comment is in a nested invocation.
                          int value; }) fields;
        });
        int main(void) {
            struct Record record = {0, {0, 17}};
            printf("%zu %d\\n", sizeof(record), record.fields.value);
            return 0;
        }
    """

    enum_names = ",\n".join(f"ITEM_{i}" for i in range(70000))
    out["large_enum_table"] = (
        "enum {\n" + enum_names + "\n};\n"
        "enum { SUMMARY = ITEM_3 + ITEM_65537 + ITEM_69999 };\n"
        "int main(void) { return ITEM_69999 != 69999 || SUMMARY != 135539; }\n"
    )

    out["large_inline_caller"] = (
        "static int next(int n) { return n + 1; }\n"
        "int wide(int *value) {\n" + "    *value = next(*value);\n" * 4800 +
        "    return *value;\n}\n"
        "int main(void) { int value = 5; return wide(&value) != 4805; }\n"
    )

    out["integer_format_macros"] = """
        #include <inttypes.h>
        #include <stdio.h>
        int main(void) {
            printf("%" PRIu8 " %" PRId16 " %" PRIx32 " %" PRIu64 " %" PRIXPTR "\\n",
                   (uint8_t)255, (int16_t)-32768, UINT32_C(0xff012345), UINT64_C(0x100000000), (uintptr_t)255);
            return 0;
        }
    """

    out["braced_string_initializers"] = """
        #include <stdio.h>
        static char global[] = { "one" "two", };
        struct Name { char text[8]; };
        static struct Name name = { .text = { "three" } };
        int main(void) {
            char local[] = { "four" };
            struct Name nested = { { "five" } };
            printf("%zu %zu %s %s %s %s %s\\n", sizeof(global), sizeof(local), global,
                   name.text, local, nested.text, (char[]){"six"});
            return 0;
        }
    """

    cases = "\n".join(f"case {i}: return {i + 1};" for i in range(750))
    out["large_nested_switch_labels"] = (
        "int large(int n) { switch (n) {\n" + cases +
        "\ndefault: return -1; } }\n"
        "int nested(unsigned n) { switch (n) {\n"
        "case 1: switch (n) { case 1: return 5; default: return 6; }\n"
        "case 2: if (n > 4) { case 3: return 7; } else { default: return 9; }\n"
        "case -1: return 11; } }\n"
        "int main(void) { return large(749) != 750 || large(750) != -1 || nested(1) != 5 ||\n"
        "    nested(2) != 9 || nested(3) != 7 || nested(100) != 9 || nested(~0u) != 11; }\n"
    )

    out["static_record_literals"] = """
        #include <stdio.h>
        typedef struct { int value; const char *name; } Record;
        #define RECORD(n, s) (Record){.value = (n), .name = (s)}
        static Record file[] = { RECORD(1, "one"), RECORD(2, "two") };
        static struct { Record nested[2]; } grouped = { { RECORD(3, "three"), RECORD(4, "four") } };
        int main(void) {
            static const Record local = RECORD(5, "five");
            printf("%d %s %d %s %d %s\\n", file[1].value, file[1].name,
                   grouped.nested[1].value, grouped.nested[1].name, local.value, local.name);
            return 0;
        }
    """

    out["nested_array_dimensions"] = """
        #include <stdio.h>
        typedef int Row[4];
        typedef Row Plane[3];
        static Plane global[2] = { [1][2][3] = 57 };
        struct Cube { int data[2][3][4]; };
        static int get(int data[][3][4]) { return data[1][2][3]; }
        int main(void) {
            struct Cube cube = { .data[1][2][3] = 91 };
            int (*ptr)[2][3][4] = &cube.data;
            int (**indirect)[2][3][4] = &ptr;
            printf("%zu %zu %d %d %d\\n", sizeof(global), sizeof(**indirect), get(global),
                   get(cube.data), (**indirect)[1][2][3]);
            return 0;
        }
    """

    out["directives_in_multiline_calls"] = """
        #include <stdio.h>
        #define OPEN (
        int main(void) {
            int value = OPEN 17 + 5);
            printf("value "
        #ifdef OPEN
                   "is %d\\n",
        #else
                   "was %d\\n",
        #endif
                   value);
            return 0;
        }
    """

    out["grouped_cast_with_postfix_operand"] = """
        typedef struct { int size; } Item;
        typedef struct { void *data; } Handle;
        #define ITEM(handle) ((Item *) (handle)->data)
        int main(void) {
            Item item = { 19 };
            Handle handle = { &item };
            Handle *p = &handle;
            if ((ITEM(p)->size) != 19) return 1;
            (ITEM(p)->size) = 37;
            int *field = &(*(&p))->data == &p->data ? &((Item *)p->data)->size : 0;
            return !field || *field != 37;
        }
    """

    chain = "".join(f"#define VALUE_{i} (VALUE_{i - 1} + 1)\n" for i in range(1, 50))
    out["macro_argument_prescan"] = "#define VALUE_0 3\n" + chain + """
        #include <stdio.h>
        #define TARGET ARM
        #define TARGET_ARM 45
        #define CAT(a, b) a ## b
        #define NAME(arch) CAT(TARGET_, arch)
        #define PLUS_ONE(x) ((x) + 1)
        #define STRING(x) #x
        #define SELF SELF
        int main(void) {
            int SELF = 13;
            printf("%d %d %d %d %s\\n", NAME(TARGET), VALUE_49,
                   PLUS_ONE(PLUS_ONE(1)), SELF, STRING(TARGET));
            return 0;
        }
    """

    out["quoted_line_splices"] = r'''
        #include <stdio.h>
        #define TEXT "alpha\
beta"
        int main(void) {
            int symbol = '\
Z';
            printf("prefix\
suffix %s %c\n", TEXT, symbol);
            return 0;
        }
    '''

    out["multiline_comment_in_definition"] = r'''
        #define BELOW(x) ((x) /* Continue the directive after
                                   this block comment. */ \
                          < (12 + 5))
        int main(void) { return !BELOW(16) || BELOW(17); }
    '''

    out["macro_call_after_newline"] = """
        #define ADD(x, y) ((x) + (y))
        #define SELECT ADD
        int main(void) {
            return SELECT

                   (22, 7) != 29;
        }
    """

    out["source_line_macro"] = """
        #include <stdio.h>
        #define LOCATION() __LINE__
        #if !defined(__LINE__) || __LINE__ < 2
        #error missing source line
        #endif
        int main(void) {
            int first = LOCATION();
            printf("%d %d %d\\n", first, LOCATION(), __LINE__);
            return 0;
        }
    """

    out["gnu_statement_expression"] = """
        #include <stdio.h>
        #define COMPUTE(x) ({ int temporary = (x); if (temporary > 2) temporary += 9; temporary * 2; })
        int main(void) {
            int temporary = 7;
            int input = 3;
            int result = COMPUTE(input++) + COMPUTE(2);
            (void)({ int unused = ++temporary; });
            printf("%d %d %d\\n", result, temporary, input);
            return 0;
        }
    """

    strings = ",\n".join(f'"{i:02d}{"x" * 4000}"' for i in range(40))
    out["large_string_pool"] = (
        "static const char *table[] = {\n" + strings + "\n};\n"
        "int main(void) { return table[0][0] != '0' || table[39][0] != '3' ||\n"
        "    table[39][1] != '9' || table[39][4001] != 'x' || table[39][4002] != 0; }\n"
    )

    out["static_subobject_addresses"] = """
        #include <stddef.h>
        typedef struct { char pad; int values[4]; } Row;
        static Row rows[2] = { [1].values[3] = 67 };
        static int *element = (int *)&(rows[1].values[3]);
        static const char *name = ("filled");
        static Row *end = rows + sizeof(rows) / sizeof(rows[0]);
        static int *last = (rows[1].values + 4) - 1;
        static char *field = ((char *) &rows[1]) + offsetof(Row, values[3]);
        static const char *suffix = "filled" + 1;
        static const char *choice = (sizeof(int) == 4 ? "correct" + 1 : "wrong");
        static const char *empty = 1 ? (const char *)0 : "wrong";
        int main(void) {
            return element != &rows[1].values[3] || *element != 67 || name[0] != 'f' ||
                   end - rows != 2 || last != element || field != (char *)element || suffix[0] != 'i' ||
                   choice[0] != 'o' || empty != 0 ||
                   (char *)element - (char *)rows != sizeof(Row) + offsetof(Row, values[3]);
        }
    """

    out["flexible_array"] = """
        #include <stdio.h>
        #include <stdlib.h>
        typedef struct Entry {
            char tag;
            struct Entry *forward[];
        } Entry;
        struct Matrix { char tag; int values[][2]; };
        int main(void) {
            Entry a = { 'x' };
            Entry *b = malloc(sizeof(Entry) + 2 * sizeof(Entry *));
            b->forward[1] = &a;
            struct Matrix *m = malloc(sizeof(struct Matrix) + 2 * sizeof(int));
            m->values[0][1] = 123;
            printf("%lu %lu %c %d\\n", (unsigned long)sizeof(*b),
                   (unsigned long)sizeof(*m), b->forward[1]->tag, m->values[0][1]);
            free(m);
            free(b);
            return 0;
        }
    """

    out["compound_literals"] = """
        #include <stdio.h>
        typedef struct Point { long x, y; } Point;
        static Point *origin = &(Point){ .y = 7 };
        static int *file_arrays[] = { (int[]){3, 5}, (int[2]){11, 13} };
        static Point make_point(long n) { return (Point){ n, n + 1 }; }
        int main(void) {
            Point p = make_point(20);
            int *a = (int[]){ [2] = 9, (1, 4) };
            int *i = &(int){ 12 };
            int k = 1;
            size_t n = sizeof (int[]){ k++, k + 1 };
            printf("%ld %ld %ld %d %d %d %d %d %zu\\n",
                   p.x, (Point){ p.y, 0 }.x, origin->y, file_arrays[0][1] + file_arrays[1][0],
                   a[0], a[2], a[3], *i + k, n);
            return 0;
        }
    """

    out["declaration_attributes"] = """
        #include <stdio.h>
        #include <stdint.h>
        #define PACKED(decl) decl __attribute__((__packed__))
        PACKED(typedef struct { char tag; unsigned long value; }) Record;
        struct __attribute__((aligned(16))) Aligned { char tag; int value; };
        struct Field { char tag; int value __attribute__((packed)); };
        struct AlignedMembers { char tag; char __attribute__((aligned(8))) left[2], right; };
        typedef __attribute__((aligned(1))) unsigned int U32;
        static char global_pad[3];
        static char global __attribute__((aligned(16))) = 17;
        static int f(int n, int spare __attribute__((unused))) __attribute__((unused));
        static inline __attribute__((unused)) int f(int n, int spare) { return n + 1; }
        int main(void) {
            Record r = { .tag = 'x', .value = 0x1234 };
            struct Aligned a = { 'y', 3 };
            struct Field field = { 'z', 11 };
            struct AlignedMembers members;
            U32 spare[3] __attribute__((__unused__));
            char lead[3] = { 't' };
            __attribute__((aligned(16))) char aligned[3] = { 'x' };
            __attribute__((aligned(16))) static const char group[3] = { 's' };
            global_pad[2] = lead[0];
            printf("%zu/%td %zu/%zu %zu/%td %zu %lu %d %d\\n",
                   sizeof(r), (char *)&r.value - (char *)&r, sizeof(a), (size_t)((uintptr_t)&a % 16),
                   sizeof(field), (char *)&field.value - (char *)&field, _Alignof(U32),
                   r.value, a.value, f(field.value, 0));
            printf("%zu %zu %zu %d\\n", (size_t)((uintptr_t)&global % 16),
                   (size_t)((uintptr_t)aligned % 16), (size_t)((uintptr_t)group % 16),
                   global_pad[2] + aligned[0] + group[0] + global);
            printf("%zu %td %td\\n", sizeof(members), members.left - (char *)&members,
                   &members.right - (char *)&members);
            return 0;
        }
    """

    out["bit_fields"] = """
        #include <stdio.h>
        struct Bits { char pre; unsigned : 3; _Bool yes : 1; signed n : 5;
                      unsigned : 0; unsigned u : 6; char post; };
        struct __attribute__((packed)) Wide { unsigned a : 3; unsigned long b : 64; char c; };
        union Word { unsigned bit : 3; unsigned raw; };
        static struct Bits g = { .pre = 'g', .yes = 7, .n = -13, .u = 22, .post = 'h' };
        static struct Wide large = { 7, 0xabcdef0123456789UL, 'A' };
        int main(void) {
            struct Bits x = { 'x', 1, -3, 10, 'y' };
            int n = ++x.n;
            x.u += 7;
            x.yes = 4;
            large.b ^= 0x1000000000000001UL;
            union Word w = { .raw = 0xff };
            int changed = (w.bit = x.u);
            printf("%zu/%zu %td %d %d %d %c %d\\n", sizeof(x), _Alignof(struct Bits),
                   (char *)&x.post - (char *)&x, x.yes, n, x.u, x.post, changed);
            printf("%d %d %u %u %zu %u %lx %c\\n",
                   g.yes, g.n, g.u, w.raw, sizeof(large), large.a, large.b, large.c);
            return 0;
        }
    """

    out["gnu_dispatch"] = """
        #include <stdio.h>
        static int run(int n) {
            static const void *const targets[] = {
                [0 ... 7] = &&common, [2 ... 4] = &&twice, [3] = &&thrice
            };
            const int bias = n + 4;
            int total = 0;
            void *entry = &&dispatch;
            goto *entry;
        common:
            total += bias;
            goto dispatch;
        twice:
            total += 2 * bias;
            goto dispatch;
        thrice:
            total += 3 * bias;
        dispatch:
            if (n >= 0) goto *targets[n--];
            return total + sizeof &&dispatch;
        }
        static int table[] = { [1 ... 5] = 9, [3] = 0, [6] = 17 };
        int main(void) {
            int a[] = { [2 ... 5] = 7, 11 };
            int rows[3][2] = { [1 ... 2] = {13, 17} };
            printf("%d %d %d %d %d %d %d\\n", run(7), a[0], a[2] + a[5], a[6],
                   rows[1][0] + rows[2][1], table[3], table[6]);
            return 0;
        }
    """

    out["stdint_constants"] = """
        #include <stdint.h>
        #include <stdio.h>
        #if UINT32_C(0x80000000) != 2147483648
        #error fixed-width literal failed preprocessing
        #endif
        #if !defined(UINTPTR_MAX) || INTPTR_MAX < INT64_MAX || INTPTR_MIN > INT64_MIN
        #error incorrect pointer-width limits on this target
        #endif
        static int8_t c[] = { INT8_C(-1), INT8_C(127) };
        int main(void) {
            printf("%zu %zu %zu %lx %d\\n", sizeof(INT8_C(1)), sizeof(UINT32_C(0xffffffff)),
                   sizeof(INT64_C(1)), (unsigned long)UINT64_C(0xfedcba9876543210), c[0] + c[1]);
            return 0;
        }
    """

    out["assert_and_function_name"] = """
        #include <assert.h>
        #include <stdio.h>
        static int checked(void) {
            int n = 0;
            assert(++n == 1);
            printf("%s %zu %d\\n", __FUNCTION__, sizeof(__func__), n);
            return n;
        }
        #define NDEBUG
        #include <assert.h>
        int main(void) {
            int n = checked();
            assert(++n == 2);
            printf("%s %d\\n", __func__, n);
            return 0;
        }
    """

    out["function_typedefs"] = """
        #include <stdio.h>
        typedef int (Binary)(int, int), Other(int, int), Pair[2];
        static Binary plus;
        static int (plus)(int, int);
        static int plus(int a, int b) { return a + b; }
        static int apply(Binary (first), Other *((second))) {
            return first(2, 3) + second(5, 7);
        }
        int main(void) {
            Binary *fn = plus;
            Pair data = { 10, 15 };
            printf("%d %d\\n", apply(fn, plus), plus(data[0], data[1]));
            return 0;
        }
    """

    out["aggregate_brace_elision"] = r"""
        #include <stdio.h>
        struct Entry { char name[4]; int id; };
        static struct Entry items[] = { "ab", 7, "cd", 9 };
        static int grid[][2] = { 1, 2, 3 };
        int main(void) {
            int local[][2] = { 4, 5, 6 };
            struct Entry original = { "hi", 11 };
            struct Entry copied[] = { original, "lo", 13 };
            struct { long reference[3]; int extra; } empty = { 0 };
            printf("%zu %s %d %d %d %zu %d %zu %s %d %ld\n",
                   sizeof(items), items[1].name, items[1].id, grid[1][0], grid[1][1],
                   sizeof(local), local[1][0], sizeof(copied), copied[0].name, copied[1].id,
                   empty.reference[2]);
            return 0;
        }
    """

    out["nested_initializer_designators"] = r"""
        #include <stdio.h>
        struct Cell { int first, second; };
        struct Grid {
            union { struct Cell cells[3]; int raw[6]; } data;
            int tail;
        };
        static struct Grid global = { .data.cells[2].first = 11, 12, 13 };
        int main(void) {
            struct Grid stack[] = {
                [1].data.cells[2].first = 21, 22, 23,
                { .data.cells[1].second = 31, .tail = 33 }
            };
            printf("%d %d %d %d %d %d %zu %d %d\n", global.data.cells[2].first,
                   global.data.cells[2].second, global.tail,
                   stack[1].data.cells[2].first, stack[1].data.cells[2].second, stack[1].tail,
                   sizeof(stack) / sizeof(stack[0]), stack[2].data.cells[1].second, stack[2].tail);
            return 0;
        }
    """

    out["anonymous_members"] = """
        #include <stdio.h>
        typedef struct Entry {
            char lead;
            union {
                unsigned long number;
                struct { unsigned bits : 5; unsigned short high; };
            };
            char tail;
        } Entry;
        static Entry saved = { .lead = 'g', .bits = 5, .high = 310, .tail = 'h' };
        int main(void) {
            Entry a = { 'x', { 42 }, 'y' };
            Entry b = { .bits = 7, .high = 200, .tail = 'z' };
            Entry *p = &a;
            p->number += 1;
            ++b.high;
            printf("%zu/%zu %td %lu %u %u %u %u %c\\n",
                   sizeof(a), _Alignof(Entry), (char *)&a.high - (char *)&a,
                   p->number, b.bits, b.high, saved.bits, saved.high, saved.tail);
            return 0;
        }
    """

    out["large_header_prototypes"] = "\n".join(
        [f"int slot{i}(int);" for i in range(1400)] +
        ["int (*dispatch)(int) = slot1399;",
         "int slot1399(int n) { return n + 4; }",
         "int main(void) { return dispatch(38) != 42; }"])

    out["large_records"] = "\n".join(
        [f"struct Type{i} {{ int field; }};" for i in range(300)] +
        ["struct Wide {", *(f"  int member{i};" for i in range(150)), "};",
         "struct Wide data = { .member149 = 9 };",
         "int main(void) { struct Type299 last = {33};",
         "return last.field + data.member149 != 42 || sizeof(data) != 600; }"])

    out["cast_addresses_in_initializers"] = """
        #include <stdio.h>
        static int values[] = {7, 8, 9};
        static void *middle = (void *)&values[1];
        static const int *const first = (const int *)(void *)values;
        static const char *text = (const char *)"abc";
        static int *zero = (int *)0;
        int main(void) {
            printf("%d %d %c %d\\n", *(int *)middle, *first, text[1], zero == 0);
            return 0;
        }
    """

    out["offsetof_designators"] = """
        #include <stddef.h>
        #include <stdio.h>
        struct Entry { char lead; unsigned short n; };
        struct Table { int tag; union { struct Entry entry[2]; char raw[8]; }; };
        enum { Offset = offsetof(struct Table, entry[1].n) };
        static size_t stored = offsetof(struct Table, raw[3]);
        int main(void) {
            printf("%d %zu %zu\\n", Offset, stored, offsetof(struct Table, entry));
            return 0;
        }
    """

    out["many_function_signatures"] = "\n".join(
        ["#include <stdio.h>"]
        + [f"struct Record{i} {{ int value; }}; typedef int (*Callback{i})(struct Record{i} *);"
           for i in range(300)]
        + ["int read(struct Record299 *record) { return record->value; }",
           "int main(void) { struct Record299 record = {42}; Callback299 fn = read;",
           'printf("%d\\n", fn(&record)); return 0; }'])

    out["many_function_definitions"] = "\n".join(
        ["#include <stdio.h>"]
        + [f"static inline int value{i}(void) {{ return {i}; }}" for i in range(1100)]
        + ['int main(void) { printf("%d\\n", value0() + value1099()); return 0; }'])

    out["zero_prefixed_octal_escape"] = r"""
        #include <stdio.h>
        int main(void) {
            unsigned char bytes[] = "\0012\000\0377";
            printf("%d %d %d %d %d %d %zu\n", '\0', '\001', '\077', bytes[0],
                   bytes[2], bytes[3], sizeof(bytes));
            return 0;
        }
    """

    out["pointer_to_function_pointer"] = r"""
        #include <stdio.h>
        typedef int (*Callback)(int);
        int inc(int n) { return n + 1; }
        int main(void) {
            Callback callback = inc;
            Callback *slot = &callback;
            Callback loaded = *slot;
            printf("%d %d\n", loaded(41), (*slot)(8));
            return 0;
        }
    """

    out["compiler_type_macros_and_bool_typedef"] = r"""
        #include <stdio.h>
        typedef __SIZE_TYPE__ Size;
        typedef __PTRDIFF_TYPE__ Difference;
        typedef __UINTPTR_TYPE__ Address;
        typedef __INTPTR_TYPE__ SignedAddress;
        typedef _Bool bool;
        struct Flags { ; bool on; ; };
        int main(void) {
            struct Flags flags = {23};
            printf("%zu %zu %d %d %d\n", sizeof(Size), sizeof(Address),
                   (Difference)-1 < 0, (SignedAddress)-1 < 0, flags.on);
            return 0;
        }
    """

    out["escaped_backtick"] = r"""
        #include <stdio.h>
        int main(void) {
            printf("%d %d\n", '\`', "\`"[0]);
            return 0;
        }
    """

    out["universal_string_escapes"] = r"""
        #include <stdio.h>
        #define GLYPH "\u25EF"
        int main(void) {
            char bytes[] = GLYPH "\u00A2" "\U0001F600";
            puts(bytes);
            printf("%zu\n", sizeof(bytes));
            return 0;
        }
    """

    out["sizeof_constant_operands"] = r"""
        #include <stdio.h>
        static unsigned short numbers[] = {7, 8, 9};
        extern long returns_long(void);
        enum { count = sizeof numbers / sizeof((numbers)[0]) };
        static int packed_bytes = sizeof(returns_long()) + sizeof("a" "bc");
        int main(void) {
            printf("%d %d %zu %zu\n", count, packed_bytes, sizeof(("abc")), sizeof "abc"[0]);
            return 0;
        }
    """

    out["constant_conditional_precedence"] = r"""
        #include <stdio.h>
        typedef char size_check[(sizeof(long) >= sizeof(int)) ? 1 : -1];
        enum {
            precedence = 1 | 2 & 4 ^ 8,
            logic = (0 || 9 && 2) ? 2 * 4 + 1 : 7,
            unsigned_compare = -1 < 1u,
            nested = 0 ? 2 : 1 ? 3 : 4
        };
        static unsigned word = (1 ? -1 : 0u) >> 30;
        int main(void) {
            printf("%zu %d %d %d %d %u\n", sizeof(size_check), precedence,
                   logic, unsigned_compare, nested, word);
            return 0;
        }
    """

    out["classify_floating_values"] = r"""
        #include <math.h>
        #include <stdio.h>
        static float special[] = { INFINITY, -INFINITY, NAN };
        int main(void) {
            volatile double zero = 0.0;
            double values[] = { -1.0 / zero, zero / zero, 3.0 };
            int i = 0;
            int inf = !!isinf(values[i++]);
            printf("%d %d %d %d %d %d\n", inf, !!isnan(values[1]),
                   !!isnan(values[0]), !!isinf(values[1]), !!isinf((float)values[2]), i);
            printf("%d %d %d\n", !!signbit(values[0]), !!signbit(-0.0f), !!signbit(zero));
            printf("%d %d %d %zu\n", !!isinf(special[0]), !!signbit(special[1]),
                   !!isnan(special[2]), sizeof(NAN));
            return 0;
        }
    """

    out["parameter_hides_typedef"] = r"""
        #include <stdio.h>
        typedef char buffer[32];
        static int f(int *buffer) {
            buffer++;
            return (buffer && *buffer) ? *buffer : 0;
        }
        int main(void) {
            int values[] = {41, 42};
            printf("%d %zu\n", f(values), sizeof(buffer));
            return 0;
        }
    """

    out["assignment_in_grouped_ternary"] = r"""
        #include <stdio.h>
        static int value = 1;
        static int *pointer(void) { return &value; }
        int main(void) {
            int result = value ? (*(&value) = value + 1, *(&value) < 6) : 7;
            (*pointer()) = value + 2;
            printf("%d %d\n", result, value);
            return 0;
        }
    """

    out["nested_lvalues"] = """
        #include <stdio.h>
        int main(void) {
            int a[] = {4, 7};
            int *p = a;
            int first = (*(p))++;
            int second = (((*p)))++;
            int *q = &((a[1]));
            (*(int *)((void *)q))++;
            --*(q);
            printf("%d %d %d %d %zu\\n", first, second, *p, *q, sizeof((*p + 1)));
            return 0;
        }
    """

    # C1: >128 simultaneously-live flip-flops in a loop.  The liveness bitsets
    # were only 128 bits wide while MAX_LOCALS is 512, so slot >=128 indexed
    # one word past the end and corrupted the neighbouring basic block.
    n = 200
    lines = ["#include <stdio.h>", "int main(void) {", "  volatile int sink = 0;"]
    for i in range(n):
        lines.append("  int v%d = %d;" % (i, i))
    lines.append("  for (int r = 0; r < 5; r++) {")
    for i in range(n):
        lines.append("    v%d = v%d * 2 + r;" % (i, i))
    lines.append("  }")
    for i in range(n):
        lines.append("    sink += v%d;" % i)
    lines.append('  printf("%d\\n", sink); return 0; }')
    out["flipflops_200"] = "\n".join(lines)

    # C5: sizeof's operand used to be rolled back only at node_count, leaving
    # s_var_wire[] pointing at a node id the next emit_node() reused.
    out["sizeof_side_effect"] = (
        "#include <stdio.h>\n"
        "int main(void){ int a[4]; int i = 0;\n"
        '  printf("%u %d\\n", (unsigned)sizeof(a[i++]), i);\n'
        "  char c[8]; int j = 0;\n"
        '  printf("%u %d\\n", (unsigned)sizeof(c[j++]), j);\n'
        "  int k = 5;\n"
        '  printf("%u %d\\n", (unsigned)sizeof(*&k), k);\n'
        '  printf("%u %u %d\\n", (unsigned)sizeof(k++ << (2 + 3)), (unsigned)sizeof((a)), k);\n'
        "  return 0; }")

    # C7: a variadic self-tail-call passes more than 16 arguments.
    out["vartail_24"] = (
        "#include <stdio.h>\n"
        "static int depth;\n"
        "int walk(const char *fmt, ...) {\n"
        "    depth++;\n"
        "    if (depth > 3) { printf(fmt, 1,2,3,4,5,6,7,8,9,10,11,12,"
        "13,14,15,16,17,18,19,20,21,22,23,24); return depth; }\n"
        "    return walk(fmt, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,"
        "17,18,19,20,21,22,23,24);\n"
        "}\n"
        'int main(void){ depth = 0; printf("r=%d\\n", walk("x")); return 0; }')

    # C7: a self-tail-call whose arguments spill past the register file used to
    # crash (SIGBUS) on every backend, because OP_CORE_TAIL lowers to a bare `b`
    # and never releases the outgoing stack area OP_ARG reserved.  The tail
    # optimization now declines these, so this must simply produce clang's answer.
    out["tail_12_args"] = (
        "#include <stdio.h>\n"
        "static int d;\n"
        "int f(int a,int b,int c,int e,int g,int h,int i,int j,int k,int l,int m,int n) {\n"
        "    d++;\n"
        "    if (d > 3) return a+b+c+e+g+h+i+j+k+l+m+n;\n"
        "    return f(a,b,c,e,g,h,i,j,k,l,m,n);\n"
        "}\n"
        'int main(void){ d=0; printf("%d\\n", f(1,2,3,4,5,6,7,8,9,10,11,12)); return 0; }')

    # ...and the same shape without the tail optimization (control case).
    out["rec_12_args"] = (
        "#include <stdio.h>\n"
        "static int d;\n"
        "int f(int a,int b,int c,int e,int g,int h,int i,int j,int k,int l,int m,int n) {\n"
        "    d++;\n"
        "    if (d > 3) return a+b+c+e+g+h+i+j+k+l+m+n;\n"
        "    return f(a,b,c,e,g,h,i,j,k,l,m,n) + 0;\n"
        "}\n"
        'int main(void){ d=0; printf("%d\\n", f(1,2,3,4,5,6,7,8,9,10,11,12)); return 0; }')

    # C9: deep-but-legal nesting must still compile and run.
    for d in (8, 20, 30):
        s = ["#include <stdio.h>", "int main(void){ volatile int x=0;"]
        for i in range(d):
            s.append("  " * i + "for (int i%d=0;i%d<1;i%d++) {" % (i, i, i))
        s.append("  " * d + "x++;")
        for i in range(d - 1, -1, -1):
            s.append("  " * i + "}")
        s.append('  printf("%d\\n", x); return 0;}')
        out["nest_%d" % d] = "\n".join(s)

    # Legal array initializers must keep working after C3/C4.
    out["legal_inits"] = (
        "#include <stdio.h>\n"
        "int g[3] = {1,2,3};\n"
        "int m[2][3] = {{1,2,3},{4,5,6}};\n"
        "int u[] = {7,8,9,10};\n"
        "int d[4] = {[0]=11,[3]=14};\n"
        "struct P { int a, b; } sp = {5,6};\n"
        "int main(void){\n"
        '  printf("%d %d %d %d\\n", g[2], m[1][0], u[3], d[3]);\n'
        '  int lm[2][3] = {{1,2,3},{4,5,6}};\n'
        '  int ld[4] = {[0]=11,[3]=14};\n'
        '  printf("%d %d %d %d\\n", lm[1][0], lm[0][2], ld[0], ld[3]);\n'
        '  printf("%d %d\\n", sp.a, sp.b);\n'
        "  return 0; }")

    out["lseek_wide_offset"] = """
        #include <fcntl.h>
        #include <stdio.h>
        #include <unistd.h>
        int main(void) {
            int fd = open("lseek.tmp", O_CREAT | O_TRUNC | O_RDWR, 0600);
            if (fd < 0) return 1;
            off_t offset = 0x100000007LL;
            off_t position = lseek(fd, offset, SEEK_SET);
            off_t current = lseek(fd, 0, SEEK_CUR);
            close(fd);
            unlink("lseek.tmp");
            return position != offset || current != offset;
        }
    """

    out["alignof_types"] = """
        #include <stdalign.h>
        #include <stdio.h>
        typedef __attribute__((aligned(1))) unsigned short Unaligned;
        struct Slot { char tag; long data; };
        enum { SlotAlign = __alignof(struct Slot), SmallAlign = _Alignof(Unaligned) };
        int slots[alignof(void *)];
        static int value = __alignof__(int);
        int main(void) {
            printf("%d %d %zu %d %zu\\n", SlotAlign, SmallAlign, sizeof(slots),
                   value, alignof(struct Slot));
            return 0;
        }
    """

    out["aligned_typedef"] = """
        #include <stdint.h>
        #include <stdio.h>
        #define R_ALIGNED(x) __attribute__((aligned(x)))
        typedef R_ALIGNED(1) uint16_t uut16;
        typedef uint32_t uut32 R_ALIGNED(1);
        struct Record { char tag; uut16 words[4]; uut32 tail; };
        struct Pointer { char tag; uut16 *ptr; };
        static struct Record record = {0, {1, 2, 3, 0x3456}, 0x789abcde};
        int main(void) {
            printf("%zu %zu %u %u\\n", sizeof(record), sizeof(struct Pointer),
                   (unsigned)record.words[3], (unsigned)record.tail);
            return 0;
        }
    """

    # C2: a legal unspecified-parameter list (`int f()`) must still accept args.
    out["empty_param_list"] = (
        "#include <stdio.h>\n"
        "int add();\n"
        "int main(void){ printf(\"%d\\n\", add(1,2)); return 0; }\n"
        "int add(int a, int b){ return a + b; }")

    # C2: variadic callees take any number of args at or above the fixed count.
    out["legal_variadic"] = (
        "#include <stdio.h>\n"
        "int main(void){ printf(\"%d %d %d\\n\", 1, 2, 3); return 0; }")

    # strlen of a literal is folded; strlen of a variable must not be.
    out["strlen_literal_fold"] = (
        "#include <stdio.h>\n#include <string.h>\n"
        "int main(void){ const char *s = \"world!\"; "
        "printf(\"%d %d %d\\n\", (int)strlen(\"hello\"), (int)strlen(s), (int)strlen(\"\")); "
        "return 0; }")
    return out


# --------------------------------------------------------------------------
# Invalid programs: must be rejected with the right diagnostic.
# --------------------------------------------------------------------------
def negative_cases():
    """name -> (source, substring the diagnostic must contain)"""
    out = {}
    out["unsupported_inline_assembly"] = (
        'int main(void) { __asm__("arbitrary instruction"); return 0; }',
        "unsupported inline assembly")

    # C2: too few / too many arguments against a real prototype.
    out["arity_too_few"] = (
        "int add(int a, int b){ return a+b; }\n"
        "int main(void){ return add(1); }\n",
        "expects 2 argument(s), got 1")
    out["arity_too_many"] = (
        "int add(int a, int b){ return a+b; }\n"
        "int main(void){ return add(1,2,3); }\n",
        "expects 2 argument(s), got 3")
    out["arity_extern"] = (
        "void *memset(void *, int, unsigned long);\n"
        "int main(void){ memset(0, 1); return 0; }\n",
        "expects 3 argument(s), got 2")
    out["arity_indirect"] = (
        "int f(int a, int b){ return a+b; }\n"
        "int main(void){ int (*fp)(int,int) = f; return fp(1); }\n",
        "indirect call")
    out["arity_variadic_low"] = (
        "int printf(const char *, ...);\n"
        "int main(void){ printf(); return 0; }\n",
        "at least 1 argument")

    # C3: global array / designator initializers that run past the object.
    out["glob_excess"] = ("int g[2] = {1,2,3};\nint main(void){return 0;}\n",
                          "excess elements in array initializer")
    out["glob_designator"] = ("int g[2] = {[100] = 1};\nint main(void){return 0;}\n",
                              "excess elements in array initializer")
    out["glob_neg_designator"] = ("int g[2] = {[-1] = 1};\nint main(void){return 0;}\n",
                                  "negative array designator")
    out["nested_out_of_bounds_designator"] = (
        "struct { int a[2]; } g = { .a[2] = 5 }; int main(void) { return 0; }",
        "excess elements in array initializer")

    # C4: local 2-D row initializers that run past the outer array.
    out["local_row_excess"] = (
        "int main(void){ int a[2][3] = {{1},{2},{3}}; return a[1][0]; }\n",
        "excess elements in array initializer")
    out["local_struct_row_excess"] = (
        "typedef struct { int a, b; } P;\n"
        "int main(void){ P p[2] = {{1,2},{3,4},{5,6}}; return p[0].a; }\n",
        "excess elements in array initializer")

    # C6: an array whose byte size wraps uint32_t.
    out["type_too_large"] = ("int big[0x40000000];\nint main(void){return 0;}\n",
                             "type is too large")

    # C8: reject a parameter list that exceeds the argument index range.
    params = ", ".join("int p%d" % i for i in range(128))
    out["too_many_params"] = (
        "int f(%s){ return p0; }\nint main(void){ return 0; }\n" % params,
        "too many parameters")

    # C9: a 33rd nested loop overruns the break/continue stack.
    def nest(d):
        s = ["int main(void){ volatile int x=0;"]
        for i in range(d):
            s.append("  " * i + "for (int i%d=0;i%d<1;i%d++) {" % (i, i, i))
        s.append("  " * d + "x++;")
        for i in range(d - 1, -1, -1):
            s.append("  " * i + "}")
        s.append("return x;}")
        return "\n".join(s) + "\n"
    out["nest_33"] = (nest(33), "nested loops/switches exceed 32")
    out["nest_40"] = (nest(40), "nested loops/switches exceed 32")

    # C10: directives that used to be silently swallowed.
    out["hash_error"] = (
        "#include <stdio.h>\n#error this build must fail\nint main(void){return 0;}\n",
        "#error this build must fail")
    out["hash_error_dead"] = (
        "#if 0\n#error should not fire\n#endif\nint main(void){return 0;}\n",
        None)  # must COMPILE: a #error in a dead branch stays dead
    out["unknown_directive"] = (
        "#frobnicate 1\nint main(void){return 0;}\n",
        "unknown preprocessing directive '#frobnicate'")
    out["include_no_form"] = (
        '#include SOMETHING\nint main(void){return 0;}\n',
        "#include expects")
    deep_if = "#if 1\n" * 40 + "#endif\n" * 40 + "int main(void){return 0;}\n"
    out["deep_if"] = (deep_if, "nested #if exceeds")

    # ...but the directives we deliberately ignore must keep working.
    out["pragma_once_ok"] = (
        "#pragma once\n#line 5\n#warning whatever\n"
        "int main(void){return 0;}\n",
        None)
    out["null_directive_ok"] = ("#\nint main(void){return 0;}\n", None)

    # Zero-malloc mode: an expansion beyond the static scratch slice is a clear
    # diagnostic, not a heap allocation. --grow-buffers accepts the same input.
    out["macro_expansion_overflow"] = (
        "#define REPEAT(x) " + "x " * 17 + "\n"
        'const char *s = REPEAT("' + "a" * 3000 + '");\n'
        "int main(void){return 0;}\n",
        "static capacity")
    return out


# --------------------------------------------------------------------------
# Diagnostic line numbers (LN)
# --------------------------------------------------------------------------
def line_number_cases():
    """(name, source, expected 1-based line of the BADTOKEN)"""
    open("/tmp/cf_hdr.h", "w").write("int a;\nint b;\n")
    open("/tmp/cf_hdr2.h", "w").write("int c;\n#include \"/tmp/cf_hdr.h\"\nint d;\n")
    return [
        ("plain", ["int main(void){ return BADTOKEN; }"]),
        ("stdio", ["#include <stdio.h>", "int main(void){ return BADTOKEN; }"]),
        ("blank", ["#include <stdio.h>", "",
                   "int main(void){ return BADTOKEN; }"]),
        ("local_hdr", ['#include "/tmp/cf_hdr.h"',
                       "int main(void){ return BADTOKEN; }"]),
        ("two_hdrs", ['#include "/tmp/cf_hdr.h"', '#include "/tmp/cf_hdr.h"',
                      "int main(void){ return BADTOKEN; }"]),
        ("nested_hdr", ['#include "/tmp/cf_hdr2.h"',
                        "int main(void){ return BADTOKEN; }"]),
        ("multiline_macro", ["#define F(a,b) \\", "  ((a)+(b))",
                             "int main(void){ return F(1,BADTOKEN); }"]),
        ("dead_region", ["#include <stdio.h>", "#if 0", "int d1;", "#endif",
                         "int main(void){ return BADTOKEN; }"]),
        ("block_comment", ["#include <stdio.h>", "/* a", "b", "c */",
                           "int main(void){ return BADTOKEN; }"]),
        ("defines", ["#include <stdio.h>", "#define A 1", "#define B 2", "",
                     "int main(void){ return BADTOKEN; }"]),
    ]


# --------------------------------------------------------------------------
# --overflow-checks: signed overflow must trap (SIGTRAP), defined arithmetic
# (unsigned wrap, in-range results) must not.
# --------------------------------------------------------------------------
def overflow_cases():
    """(name, source, traps) -- traps means the process must die on SIGTRAP."""
    def binop(ty, a, b, op):
        return ("#include <stdio.h>\n"
                "int main(void) {\n"
                "    volatile %s x = %s, y = %s;\n"
                "    %s r = x %s y;\n"
                "    printf(\"%%lld\\n\", (long long)r);\n"
                "    return 0;\n"
                "}\n" % (ty, a, b, ty, op))

    def neg(ty, a):
        return ("#include <stdio.h>\n"
                "int main(void) {\n"
                "    volatile %s x = %s;\n"
                "    %s r = -x;\n"
                "    printf(\"%%lld\\n\", (long long)r);\n"
                "    return 0;\n"
                "}\n" % (ty, a, ty))

    def wide_shift(op, count_type, count, want):
        return (f"int main(void) {{ volatile unsigned x = 8; "
                f"volatile {count_type} n = {count}; "
                f"return ({op}) != {want}; }}\n")

    def incdec(ty, a, expr):
        return ("#include <stdio.h>\n"
                "int main(void) {\n"
                "    volatile %s x = %s;\n"
                "    %s;\n"
                "    printf(\"%%lld\\n\", (long long)x);\n"
                "    return 0;\n"
                "}\n" % (ty, a, expr))

    return [
        ("i32_add_max", binop("int", "2147483647", "1", "+"), True),
        ("i32_add_ok",  binop("int", "2147483646", "1", "+"), False),
        ("i32_sub_min", binop("int", "-2147483647 - 1", "1", "-"), True),
        ("i32_mul_max", binop("int", "2147483647", "2", "*"), True),
        ("i32_mul_ok",  binop("int", "-100000", "3", "*"), False),
        ("i32_neg_min", neg("int", "-2147483647 - 1"), True),
        ("i32_neg_ok",  neg("int", "2147483647"), False),
        ("i32_div_min_neg1", binop("int", "-2147483647 - 1", "-1", "/"), True),
        ("i32_mod_min_neg1", binop("int", "-2147483647 - 1", "-1", "%"), True),
        ("i32_div_ok",  binop("int", "-2147483648", "2", "/"), False),
        ("i64_div_min_neg1", binop("long long", "-9223372036854775807LL - 1", "-1", "/"), True),
        ("i64_mod_min_neg1", binop("long long", "-9223372036854775807LL - 1", "-1", "%"), True),
        ("i32_div_zero", binop("int", "1", "0", "/"), True),
        ("i32_mod_zero", binop("int", "1", "0", "%"), True),
        ("u32_div_zero", binop("unsigned", "1u", "0u", "/"), True),
        ("i32_shl_32",  binop("int", "1", "32", "<<"), True),
        ("i32_shl_31",  binop("int", "1", "31", "<<"), True),
        ("i32_shl_negative_lhs", binop("int", "-1", "1", "<<"), True),
        ("i32_shl_30_ok", binop("int", "1", "30", "<<"), False),
        ("i32_shl_large_lhs", binop("int", "1073741824", "2", "<<"), True),
        ("i32_shl_neg", binop("int", "1", "-1", "<<"), True),
        ("i64_shl_64",  binop("long long", "1LL", "64", "<<"), True),
        ("i64_shl_63",  binop("long long", "1LL", "63", "<<"), True),
        ("i64_shl_wrapped_zero", binop("long long", "4611686018427387904LL", "2", "<<"), True),
        ("i64_shl_zero_ok", binop("long long", "0", "63", "<<"), False),
        ("i64_shl_max_ok", binop("long long", "9223372036854775807LL", "0", "<<"), False),
        ("i32_shleq_negative", incdec("int", "-1", "x <<= 1"), True),
        ("i32_shr_negative_ok", binop("int", "-8", "1", ">>"), False),
        ("u32_shr_32",  binop("unsigned", "8u", "32u", ">>"), True),
        ("u32_shl_wide", wide_shift("x << n", "unsigned long long", "4294967296ULL", 8), True),
        ("u32_shr_wide_neg", wide_shift("x >> n", "long long", "-4294967296LL", 8), True),
        ("u32_shleq_wide", wide_shift("x <<= n", "unsigned long long", "4294967297ULL", 16), True),
        ("u32_shreq_wide_ok", wide_shift("x >>= n", "long long", "1LL", 4), False),
        ("i64_add_max", binop("long long", "9223372036854775807LL", "1", "+"), True),
        ("i64_sub_min", binop("long long", "-9223372036854775807LL - 1", "1", "-"), True),
        ("i64_mul_max", binop("long long", "9223372036854775807LL", "2", "*"), True),
        ("i64_mul_ok",  binop("long long", "1000000000LL", "1000000000LL", "*"), False),
        ("i64_neg_min", neg("long long", "-9223372036854775807LL - 1"), True),
        ("i32_postinc_max", incdec("int", "2147483647", "x++"), True),
        ("i32_preinc_max",  incdec("int", "2147483647", "++x"), True),
        ("i32_predec_min",  incdec("int", "-2147483647 - 1", "--x"), True),
        ("i32_preinc_ok",   incdec("int", "41", "++x"), False),
        ("i8_postinc_narrow", incdec("signed char", "127", "x++"), True),
        ("signed_cast_wide", "int main(void) { volatile long long x = 2147483648LL; return (int)x; }", True),
        ("signed_cast_lower", "int main(void) { volatile int x = -129; return (signed char)x; }", True),
        ("signed_cast_ok", "int main(void) { volatile int x = -128; return (signed char)x != -128; }", False),
        ("signed_init_wide", "int main(void) { volatile int x = 128; signed char y = x; return y; }", True),
        ("signed_store", "int main(void) { volatile int x = 128; volatile signed char y; y = x; return y; }", True),
        ("signed_field_store",
         "int main(void) { volatile int x = 4; struct { signed int n:3; } v; v.n = x; return v.n; }", True),
        ("signed_unsigned64",
         "int main(void) { volatile unsigned long long x = 9223372036854775808ULL; long long y = x; return y; }", True),
        ("signed_arg",
         "int check(short n) { return n; } int main(void) { volatile int x = 32768; return check(x); }", True),
        ("signed_return",
         "short narrow(int n) { return n; } int main(void) { volatile int x = -32769; return narrow(x); }", True),
        ("skipped_signed_checks", """
            enum { value = 0 && ((-1 << 1) || (int)2147483648LL || 1 / 0) };
            int main(void) {
                volatile int take = 0, x = -1;
                volatile long long y = 2147483648LL;
                return value || (take && ((x << 1) || (int)y));
            }""", False),
        ("unsigned_conversion_ok",
         "int main(void) { volatile int x = -1; unsigned char y = x; return y != 255; }", False),
        # unsigned wraps by definition: never a trap
        ("u32_shl_top_ok", wide_shift("x << n", "unsigned", "31u", 0), False),
        ("u32_add_wrap", binop("unsigned", "4294967295u", "1u", "+"), False),
        ("u64_add_wrap", binop("unsigned long long", "18446744073709551615ULL", "1ULL", "+"), False),
    ]


def memory_access_cases():
    return (
        ("volatile_global", "volatile int value; int main(void) { int x = value; (void)value; return x + value; }",
         ["MEM_LD", "MEM_LD", "MEM_LD"]),
        ("volatile_local", "int main(void) { volatile int value = 1; value = 3; return value - 3; }",
         ["MEM_ST", "MEM_ST", "MEM_LD"]),
        ("volatile_pointer_layers", """
            typedef volatile int Element;
            static int value;
            int main(void) {
                Element *volatile p = &value;
                Element *volatile *pp = &p;
                (void)(*(*pp));
                (void)&(*p);
                return 0;
            }
        """, ["MEM_ST", "MEM_LD", "MEM_LD", "MEM_LD"]),
        ("volatile_qualified_member", """
            struct Pair { int x, y; };
            volatile struct Pair pair;
            int main(void) { pair.x = 2; (void)pair.x; (void)pair.y; return 0; }
        """, ["MEM_ST", "MEM_LD", "MEM_LD"]),
        ("volatile_conditional", """
            volatile int value;
            int main(int argc, char **argv) { return argc == 1 ? 0 : value; }
        """, ["BRZ", "MEM_LD"]),
        ("barrier_load_elimination", """
            int value;
            int main(void) {
                int before = value;
                __asm__ volatile("" ::: "memory");
                return before + value;
            }
        """, ["MEM_LD", "COMPILER_BARRIER", "MEM_LD"]),
        ("barrier_store_forwarding", """
            int value;
            int main(void) {
                value = 7;
                __asm__ volatile("" ::: "memory");
                return value;
            }
        """, ["MEM_ST", "COMPILER_BARRIER", "MEM_LD"]),
        ("barrier_loop_store_forwarding", """
            int values[32];
            int main(int argc, char **argv) {
                int count = argc & 31;
                for (int i = 1; i < count; i++) {
                    __asm__ volatile("" ::: "memory");
                    values[i] = values[i - 1] + 1;
                }
                return 0;
            }
        """, ["COMPILER_BARRIER", "MEM_LD", "MEM_ST"]),
    )


def main():
    print("\n=== Correctness-fix regressions ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric not built")
        return 0
    have_clang = shutil.which("clang") is not None
    fails = 0
    checked = 0
    with tempfile.TemporaryDirectory() as td:
        for name, source, expected in memory_access_cases():
            got = run([CF, "--emit-only", "--netlist", "-e", source], cwd=td)
            ops = re.findall(r"\bw\d+\s+(MEM_LD|MEM_ST|BRZ|MUX|VLOAD|VSTORE|COMPILER_BARRIER)\b", got.stderr)
            checked += 1
            if got.returncode != 0 or ops != expected:
                print("  [FAIL] %s: expected %r, got %r (rc=%d)"
                      % (name, expected, ops, got.returncode))
                fails += 1

        # --- differential ---
        for name, src in sorted(differential_cases().items()):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            if have_clang:
                want = oracle(path, td, name)
                if want is None:
                    print("  [SKIP] %s: oracle rejected the source" % name)
                    continue
            else:
                want = None
            for label, argv in (("arm64", [CF, path]),
                                ("x64", [CF_X64, path])):
                if not os.path.exists(argv[0]):
                    continue
                got = run(argv, cwd=td)
                checked += 1
                if got.returncode != 0:
                    print("  [FAIL] %s [%s]: rc=%d err=%r"
                          % (name, label, got.returncode,
                             (got.stderr or got.stdout).strip()[:160]))
                    fails += 1
                elif want is not None and got.stdout != want:
                    print("  [FAIL] %s [%s]: got=%r want=%r"
                          % (name, label, got.stdout[:80], want[:80]))
                    fails += 1

        # --- negative ---
        for name, (src, expect) in sorted(negative_cases().items()):
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            got = run([CF, path], cwd=td)
            checked += 1
            out = (got.stdout + got.stderr)
            if expect is None:
                # must compile cleanly
                if got.returncode != 0:
                    print("  [FAIL] %s: expected success, got rc=%d %r"
                          % (name, got.returncode, out.strip()[:160]))
                    fails += 1
            else:
                if got.returncode == 0:
                    print("  [FAIL] %s: expected rejection, but it compiled"
                          % name)
                    fails += 1
                elif expect not in out:
                    print("  [FAIL] %s: diagnostic %r does not contain %r"
                          % (name, out.strip()[:160], expect))
                    fails += 1

        # --- diagnostic line numbers ---
        for name, lines in line_number_cases():
            src = "\n".join(lines) + "\n"
            path = os.path.join(td, "ln_" + name + ".c")
            open(path, "w").write(src)
            want = next(i + 1 for i, l in enumerate(lines) if "BADTOKEN" in l)
            got = run([CF, path], cwd=td)
            checked += 1
            m = re.search(r"line (\d+)", got.stdout + got.stderr)
            if not m:
                print("  [FAIL] ln_%s: no line number in %r"
                      % (name, (got.stdout + got.stderr).strip()[:160]))
                fails += 1
            elif int(m.group(1)) != want:
                print("  [FAIL] ln_%s: reported line %s, expected %d"
                      % (name, m.group(1), want))
                fails += 1

        # --- --overflow-checks ---
        first_src = None
        for name, src, traps in overflow_cases():
            path = os.path.join(td, "ov_" + name + ".c")
            open(path, "w").write(src)
            if first_src is None:
                first_src = path
            for label, base in (("arm64", CF), ("x64", CF_X64)):
                if not os.path.exists(base):
                    continue
                got = run([base, "--overflow-checks", path], cwd=td)
                checked += 1
                if traps and got.returncode != -5:
                    print("  [FAIL] ov_%s [%s]: expected SIGTRAP, rc=%d %r"
                          % (name, label, got.returncode,
                             (got.stderr or got.stdout).strip()[:120]))
                    fails += 1
                elif not traps and got.returncode != 0:
                    print("  [FAIL] ov_%s [%s]: expected success, rc=%d %r"
                          % (name, label, got.returncode,
                             (got.stderr or got.stdout).strip()[:120]))
                    fails += 1
        # Without the flag an overflowing add still wraps, as before.
        if first_src is not None:
            got = run([CF, first_src], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] overflow check changed default semantics: rc=%d"
                      % got.returncode)
                fails += 1
        wasm = os.path.join(td, "ov.wasm")
        got = run([CF, "--wasm", "--overflow-checks", "-o", wasm, "-e",
                   "int shift(int value, int count) { return value << count; }"
                   "int narrow(int value) { return (signed char)value; }"], cwd=td)
        checked += 1
        if got.returncode != 0:
            print("  [FAIL] wasm overflow-check compile: rc=%d %r"
                  % (got.returncode, (got.stderr or got.stdout).strip()[:120]))
            fails += 1
        elif shutil.which("node"):
            got = run(["node", "-e", """
                const bytes = require('fs').readFileSync(process.argv[1]);
                const {shift, narrow} = new WebAssembly.Instance(new WebAssembly.Module(bytes), {}).exports;
                const traps = fn => {
                    try { fn(); } catch (error) { return error instanceof WebAssembly.RuntimeError; }
                    return false;
                };
                if (shift(1n, 30n) !== 1073741824n || narrow(-128n) !== -128n ||
                    !traps(() => shift(-1n, 1n)) || !traps(() => shift(1n, 31n)) ||
                    !traps(() => narrow(128n))) process.exit(1);
            """, wasm], cwd=td)
            checked += 1
            if got.returncode != 0:
                print("  [FAIL] wasm overflow-check runtime: rc=%d %r" % (got.returncode, got.stderr))
                fails += 1
        for source, diagnostic in (
            ("enum { value = 1u << 4294967296ULL };", "shift count out of range"),
            ("enum { value = -1 << 1 };", "signed left shift out of range"),
            ("enum { value = 1 << 31 };", "signed left shift out of range"),
            ("long long value = 1LL << 63;", "signed left shift out of range"),
            ("int value = 2147483647 + 1;", "signed integer overflow"),
            ("int value = (-2147483647 - 1) / -1;", "signed integer overflow"),
            ("unsigned value = 1u % 0u;", "division by zero"),
            ("enum { value = (signed char)128 };", "integer conversion out of range"),
            ("signed char value = 128;", "integer conversion out of range"),
            ("struct { signed int n:3; } value = {4};", "integer conversion out of range"),
            ("int shift(int value) { return value << 1.5; }", "shift requires integer operands"),
        ):
            got = run([CF, "--overflow-checks", "--emit-only", "-e",
                       source + " int main(void) { return 0; }"], cwd=td)
            checked += 1
            if got.returncode != 1 or diagnostic not in got.stderr:
                print("  [FAIL] invalid constant %r: rc=%d %r" % (source, got.returncode, got.stderr))
                fails += 1
        for extra, source in (
            (["--lang=vala"], "int main () { return 0; }"),
            (["--lang=vala", "--checked-views"], "int main () { return 0; }"),
            (["--checked"], "long long checked(void) { return 0; }"),
        ):
            got = run([CF, "--overflow-checks", "--emit-only", *extra, "-e", source], cwd=td)
            checked += 1
            if got.returncode != 1 or "requires the ordinary C frontend" not in got.stderr:
                print("  [FAIL] unsupported overflow-check mode %r: rc=%d %r" % (extra, got.returncode, got.stderr))
                fails += 1

    if fails:
        print("  %d correctness-fix failure(s) (%d checks)" % (fails, checked))
        return 1
    print("  [PASS] all correctness-fix regressions (%d checks)" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main())
