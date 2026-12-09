/* Tests for the embeddable image API (include/cf_image.h).
 *
 * Every image is mapped into memory this program allocates itself, at a base
 * it picks far from its own code, and written through a second mapping of
 * the same pages, as an embedder on a W^X system would do. */
#define _GNU_SOURCE
#include "cf_image.h"
#include "conversions.h"
#include "narrow.h"
#include "types.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifdef _WIN32
#include <malloc.h>
#include <windows.h>
#include <psapi.h>
#else
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define HAVE_PTRAUTH 1
#endif
#endif

#ifdef _MSC_VER
#include <intrin.h>
#define THREAD_LOCAL __declspec(thread)
#else
#define THREAD_LOCAL __thread
#endif

static int popcount64(unsigned long long value) {
    int count = 0;
    for (; value; value &= value - 1) count++;
    return count;
}

/* ---- Threads, locks and the watchdog ------------------------------------- */

#ifdef _WIN32
typedef HANDLE Thread;
typedef volatile LONG Lock;
#define LOCK_INIT 0

typedef struct {
    void *(*func)(void *);
    void *arg;
} ThreadStart;

static DWORD WINAPI thread_trampoline(LPVOID p) {
    ThreadStart start = *(ThreadStart *)p;
    free(p);
    start.func(start.arg);
    return 0;
}

static int start_thread(Thread *thread, void *(*func)(void *), void *arg, size_t stack_size) {
    ThreadStart *start = malloc(sizeof(*start));
    start->func = func;
    start->arg = arg;
    *thread = CreateThread(NULL, stack_size, thread_trampoline, start, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    return *thread ? 0 : -1;
}

static void join_thread(Thread thread) {
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}

static void lock(Lock *l) {
    while (InterlockedCompareExchange(l, 1, 0) != 0) Sleep(0);
}

static void unlock(Lock *l) {
    InterlockedExchange(l, 0);
}

static DWORD WINAPI watchdog_main(LPVOID seconds) {
    Sleep((DWORD)(uintptr_t)seconds * 1000u);
    fprintf(stderr, "watchdog: timed out\n");
    ExitProcess(124);
    return 0;
}

static void start_watchdog(unsigned seconds) {
    CloseHandle(CreateThread(NULL, 0, watchdog_main, (LPVOID)(uintptr_t)seconds, 0, NULL));
}
#else
typedef pthread_t Thread;
typedef pthread_mutex_t Lock;
#define LOCK_INIT PTHREAD_MUTEX_INITIALIZER

static int start_thread(Thread *thread, void *(*func)(void *), void *arg, size_t stack_size) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_size);
    int result = pthread_create(thread, &attr, func, arg);
    pthread_attr_destroy(&attr);
    return result;
}

static void join_thread(Thread thread) {
    pthread_join(thread, NULL);
}

static void lock(Lock *l) {
    pthread_mutex_lock(l);
}

static void unlock(Lock *l) {
    pthread_mutex_unlock(l);
}

static void start_watchdog(unsigned seconds) {
    alarm(seconds);
}
#endif

/* The address a code pointer refers to, without its arm64e signature. */
static uint8_t *code_address(const void *p) {
#ifdef HAVE_PTRAUTH
    return ptrauth_strip((void *)p, ptrauth_key_function_pointer);
#else
    return (uint8_t *)p;
#endif
}

static int s_failures, s_checks;
static uintptr_t s_nest_stack_low;

#define CHECK(cond) check((cond), #cond, __LINE__)
#define CHECK_EQ_INT(actual, expected) check_int((long long)(actual), (long long)(expected), #actual, __LINE__)

static void check(int ok, const char *what, int line) {
    s_checks++;
    if (!ok) {
        s_failures++;
        fprintf(stderr, "FAIL line %d: %s\n", line, what);
    }
}

static void check_int(long long actual, long long expected, const char *what, int line) {
    s_checks++;
    if (actual != expected) {
        s_failures++;
        fprintf(stderr, "FAIL line %d: %s = %lld, expected %lld\n", line, what, actual, expected);
    }
}

/* ---- Host symbols offered to images --------------------------------------- */

int host_value = 7;
static int host_calls;

static int host_mul(int a, int b) {
    host_calls++;
    return a * b;
}

static int host_sum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    int total = 0;
    for (int i = 0; i < n; i++) total += va_arg(ap, int);
    va_end(ap);
    return total;
}

static double host_dsum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    double total = 0;
    for (int i = 0; i < n; i++) total += va_arg(ap, double);
    va_end(ap);
    return total;
}

static long long host_mixed(const char *tag, ...) {
    va_list ap;
    va_start(ap, tag);
    long long a = va_arg(ap, int);
    double b = va_arg(ap, double);
    long long c = va_arg(ap, long long);
    const char *d = va_arg(ap, const char *);
    va_end(ap);
    return (long long)strlen(tag) * 100000 + a * 1000 + (long long)(b * 10) + c + (long long)strlen(d);
}

static int host_apply(int (*f)(int, int), int a, int b) {
    return f(a, b);
}

typedef struct {
    long a, b, c;
} Big;

static long host_apply_big(Big (*f)(long), long x) {
    Big big = f(x);
    return big.a + big.b + big.c;
}

/* 1 when the stack pointer was 16-byte aligned at the call to this function. */
static int host_aligned(void) {
#if defined(_MSC_VER) && defined(_M_X64)
    return ((uintptr_t)_AddressOfReturnAddress() + 8) % 16 == 0;
#elif defined(__x86_64__)
    return (uintptr_t)__builtin_frame_address(0) % 16 == 0;
#else
    return 1;
#endif
}

struct pair16 { long long a, b; };

/* n pairs of (int, double) after a named double. */
static double host_vmix(double first, int n, ...) {
    va_list ap;
    va_start(ap, n);
    double total = first;
    for (int i = 0; i < n; i++) {
        total += va_arg(ap, int) * 10;
        total += va_arg(ap, double);
    }
    va_end(ap);
    return total;
}

/* Seven named ints, then a struct that starts in the last register. */
static long long host_vstraddle(int a, int b, int c, int d, int e, int f, int g, ...) {
    va_list ap;
    va_start(ap, g);
    struct pair16 p = va_arg(ap, struct pair16);
    int tail = va_arg(ap, int);
    va_end(ap);
    return a + b + c + d + e + f + g + p.a * 1000 + p.b * 100000 + tail;
}

typedef struct {
    const char *name;
    void *address;
} HostSymbol;

static const HostSymbol s_host_symbols[] = {
    { "host_value", &host_value },
    { "host_mul", (void *)host_mul },
    { "host_sum", (void *)host_sum },
    { "host_dsum", (void *)host_dsum },
    { "host_mixed", (void *)host_mixed },
    { "snprintf", (void *)snprintf },
    { "vsnprintf", (void *)vsnprintf },
    { "strlen", (void *)strlen },
    { "memcpy", (void *)memcpy },
    { "memset", (void *)memset },
    { "malloc", (void *)malloc },
    { "free", (void *)free },
    { "qsort", (void *)qsort },
    { "host_aligned", (void *)host_aligned },
    { "host_vmix", (void *)host_vmix },
    { "host_vstraddle", (void *)host_vstraddle },
#ifndef _WIN32
    { "setjmp", (void *)setjmp },
    { "longjmp", (void *)longjmp },
#endif
    { "host_apply", (void *)host_apply },
    { "host_apply_big", (void *)host_apply_big },
};

static void *resolve(const char *name, void *user_data) {
    (void)user_data;
    for (size_t i = 0; i < sizeof(s_host_symbols) / sizeof(s_host_symbols[0]); i++)
        if (!strcmp(s_host_symbols[i].name, name)) return s_host_symbols[i].address;
    return NULL;
}

/* ---- Headers served to images ---------------------------------------------- */

typedef struct {
    const char *path;
    const char *text;
} Header;

static const Header s_headers[] = {
    { "magic.h", "#define MAGIC 1234\nstatic inline int twice(int x) { return 2 * x; }\n" },
    { "sub/outer.h", "#include \"inner.h\"\n#define OUTER (INNER + 1)\n" },
    { "sub/inner.h", "#define INNER 41\n" },
    { "sys/thing.h", "#define THING 5\n" },
    { "broken.h", "int broken(void) { return }\n" },
    { "self.h", "#include \"self.h\"\n" },
    { "three.h", "#define ONE 1\n#define TWO 2\nint three(void);\n" },
    { "sub/bad_line2.h", "int fine(void);\nint broken(void) { return }\n" },
    { "sub/bad_pp.h", "\n\n#if 1 +\n#endif\n" },
    { "sub/bad_end.h", "int a;\nint unfinished = 1 +" },
};

/* Headers shared with the test program are read from its source tree. */
static const char *s_shared_dir = "../tests/embed";

typedef struct {
    const char *name;
    char *text;
} SharedHeader;

static SharedHeader s_shared_headers[] = { { "abi_shapes.h", NULL }, { "narrow.h", NULL }, { "types.h", NULL },
                                             { "conversions.h", NULL } };

static const char *shared_header(SharedHeader *h, size_t *length) {
    if (!h->text) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", s_shared_dir, h->name);
        FILE *f = fopen(path, "rb");
        if (!f) return NULL;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        h->text = calloc(1, (size_t)size + 1u);
        if (h->text && fread(h->text, 1, (size_t)size, f) != (size_t)size) h->text[0] = '\0';
        fclose(f);
        if (!h->text) return NULL;
    }
    *length = strlen(h->text);
    return h->text;
}

static const char *load_header(const char *path, size_t *length, void *user_data) {
    (void)user_data;
    for (size_t i = 0; i < sizeof(s_shared_headers) / sizeof(s_shared_headers[0]); i++)
        if (!strcmp(path, s_shared_headers[i].name)) return shared_header(&s_shared_headers[i], length);
    for (size_t i = 0; i < sizeof(s_headers) / sizeof(s_headers[0]); i++) {
        if (!strcmp(s_headers[i].path, path)) {
            *length = strlen(s_headers[i].text);
            return s_headers[i].text;
        }
    }
    return NULL;
}

/* ---- Mapping ----------------------------------------------------------------- */

typedef struct {
    CfImage *image;
    uint8_t *exec;
    size_t size;
} Mapped;

static size_t page_size(void) {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
#else
    return (size_t)sysconf(_SC_PAGESIZE);
#endif
}

static int far_from_host(const void *p) {
    uintptr_t a = (uintptr_t)p;
    uintptr_t refs[3] = { (uintptr_t)&host_value, (uintptr_t)host_mul, (uintptr_t)snprintf };
    for (int i = 0; i < 3; i++) {
        uintptr_t d = a > refs[i] ? a - refs[i] : refs[i] - a;
        if (d < (UINT64_C(5) << 30)) return 0;
    }
    return 1;
}

static Lock s_map_lock = LOCK_INIT;

/* Reserves `size` bytes far away from this program and returns a second,
 * writable view of the same pages in *alias. */
static uint8_t *map_pages(size_t size, uint8_t **alias) {
    static const uintptr_t hints[] = {
        UINT64_C(0x600000000000), UINT64_C(0x300000000000), UINT64_C(0x5000000000),
        UINT64_C(0x3000000000), UINT64_C(0x1800000000),
    };
    static uintptr_t next_offset;
    lock(&s_map_lock);
    uintptr_t offset = next_offset;
    next_offset = (next_offset + UINT64_C(0x1000000)) % UINT64_C(0x100000000);
    unlock(&s_map_lock);
    for (size_t h = 0; h < sizeof(hints) / sizeof(hints[0]); h++) {
        void *hint = (void *)(hints[h] + offset);
#if defined(_WIN32)
        /* Windows lets one view be writable and then executable. */
        void *exec = VirtualAlloc(hint, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!exec) continue;
        if (!far_from_host(exec)) {
            VirtualFree(exec, 0, MEM_RELEASE);
            continue;
        }
        *alias = exec;
#elif defined(__APPLE__)
        void *exec = mmap(hint, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (exec == MAP_FAILED) continue;
        if (!far_from_host(exec)) {
            munmap(exec, size);
            continue;
        }
        mach_vm_address_t view = 0;
        vm_prot_t cur, max;
        kern_return_t kr = mach_vm_remap(mach_task_self(), &view, size, 0, VM_FLAGS_ANYWHERE,
                                         mach_task_self(), (mach_vm_address_t)(uintptr_t)exec,
                                         FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS || mprotect((void *)(uintptr_t)view, size, PROT_READ | PROT_WRITE) != 0) {
            munmap(exec, size);
            return NULL;
        }
        mprotect(exec, size, PROT_NONE);
        *alias = (uint8_t *)(uintptr_t)view;
#else
        int fd = memfd_create("cf-image", 0);
        if (fd < 0 || ftruncate(fd, (off_t)size) != 0) return NULL;
        void *exec = mmap(hint, size, PROT_NONE, MAP_SHARED, fd, 0);
        if (exec == MAP_FAILED || !far_from_host(exec)) {
            if (exec != MAP_FAILED) munmap(exec, size);
            close(fd);
            continue;
        }
        void *view = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (view == MAP_FAILED) {
            munmap(exec, size);
            return NULL;
        }
        *alias = view;
#endif
        return exec;
    }
    return NULL;
}

static void unmap_pages(uint8_t *exec, uint8_t *alias, size_t size) {
#ifdef _WIN32
    (void)alias;
    (void)size;
    VirtualFree(exec, 0, MEM_RELEASE);
#else
    if (alias) munmap(alias, size);
    munmap(exec, size);
#endif
}

static void drop_alias(uint8_t *exec, uint8_t *alias, size_t size) {
    if (alias != exec) unmap_pages(alias, NULL, size);
}

static int protect(uint8_t *base, const CfImageSegment *segment) {
    if (!segment->size) return 0;
#ifdef _WIN32
    DWORD prot = PAGE_NOACCESS, old;
    if (segment->protection & CF_IMAGE_PROT_EXEC)
        prot = (segment->protection & CF_IMAGE_PROT_WRITE) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    else if (segment->protection & CF_IMAGE_PROT_WRITE)
        prot = PAGE_READWRITE;
    else if (segment->protection & CF_IMAGE_PROT_READ)
        prot = PAGE_READONLY;
    return VirtualProtect(base + segment->offset, segment->size, prot, &old) ? 0 : -1;
#endif
#ifndef _WIN32
    int prot = 0;
    if (segment->protection & CF_IMAGE_PROT_READ) prot |= PROT_READ;
    if (segment->protection & CF_IMAGE_PROT_WRITE) prot |= PROT_WRITE;
    if (segment->protection & CF_IMAGE_PROT_EXEC) prot |= PROT_EXEC;
    return mprotect(base + segment->offset, segment->size, prot);
#endif
}

static THREAD_LOCAL char s_last_error[512];

static CfImageResolveFunc s_resolve = resolve;

static int map_image(CfImage *image, Mapped *out) {
    size_t size = cf_image_get_size(image);
    s_last_error[0] = '\0';
    if (cf_image_get_alignment(image) < page_size() || size % page_size()) return -1;
    uint8_t *alias = NULL;
    uint8_t *exec = map_pages(size, &alias);
    if (!exec) {
        snprintf(s_last_error, sizeof(s_last_error), "cannot map %zu bytes far from the host", size);
        return -1;
    }
    char *error = NULL;
    if (cf_image_relocate(image, alias, (uintptr_t)exec, s_resolve, NULL, &error) != 0) {
        snprintf(s_last_error, sizeof(s_last_error), "%s", error ? error : "(no message)");
        cf_image_free_error(error);
        unmap_pages(exec, alias != exec ? alias : NULL, size);
        return -1;
    }
    drop_alias(exec, alias, size);
    CfImageSegment segments[CF_IMAGE_SEGMENT_COUNT];
    cf_image_get_segments(image, segments);
    for (int i = 0; i < CF_IMAGE_SEGMENT_COUNT; i++)
        if (protect(exec, &segments[i]) != 0) return -1;
#if defined(_WIN32)
    FlushInstructionCache(GetCurrentProcess(), exec, segments[CF_IMAGE_SEGMENT_TEXT].size);
    size_t table_offset;
    size_t table_count = cf_image_get_function_table(image, &table_offset);
    if (table_count && !RtlAddFunctionTable((PRUNTIME_FUNCTION)(void *)(exec + table_offset), (DWORD)table_count,
                                            (DWORD64)(uintptr_t)exec))
        return -1;
#elif defined(__APPLE__)
    sys_icache_invalidate(exec, segments[CF_IMAGE_SEGMENT_TEXT].size);
#else
    __builtin___clear_cache((char *)exec, (char *)exec + segments[CF_IMAGE_SEGMENT_TEXT].size);
#endif
    out->image = image;
    out->exec = exec;
    out->size = size;
    return 0;
}

static CfImage *compile_with_flags(const char *source, unsigned flags, char **error) {
    static const CfImageDefine defines[] = { { "VALUE", "77" }, { "FLAG", NULL } };
    static const char *const dirs[] = { "", "sys" };
    CfImageOptions options = {
        .defines = defines, .define_count = 2,
        .include_dirs = dirs, .include_dir_count = 2,
        .load_header = load_header, .load_header_data = NULL,
        .page_size = page_size() > 16384 ? page_size() : 16384,
        .flags = flags,
    };
    return cf_image_compile(source, &options, error);
}

static CfImage *compile(const char *source, char **error) {
    return compile_with_flags(source, 0, error);
}

static int load_with_flags(const char *source, unsigned flags, Mapped *out) {
    char *error = NULL;
    CfImage *image = compile_with_flags(source, flags, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        return -1;
    }
    if (map_image(image, out) != 0) {
        fprintf(stderr, "map failed: %s\n", s_last_error);
        cf_image_free(image);
        return -1;
    }
    return 0;
}

static int load(const char *source, Mapped *out) {
    return load_with_flags(source, 0, out);
}

static void unload(Mapped *m) {
#ifdef _WIN32
    size_t table_offset;
    if (cf_image_get_function_table(m->image, &table_offset))
        RtlDeleteFunctionTable((PRUNTIME_FUNCTION)(void *)(m->exec + table_offset));
#endif
    unmap_pages(m->exec, NULL, m->size);
    cf_image_free(m->image);
    m->image = NULL;
}

#define SYM(m, type, name) ((type)cf_image_find_symbol((m)->image, name))

/* ---- Sources ---------------------------------------------------------------- */

static const char s_basic[] =
    "#include \"magic.h\"\n"
    "#include \"sub/outer.h\"\n"
    "#include <thing.h>\n"
    "int add(int a, int b) { return a + b; }\n"
    "int counter_value = 5;\n"
    "int zeroed[64];\n"
    "int bump(void) {\n"
    "    static int calls;\n"
    "    calls++;\n"
    "    counter_value += 10;\n"
    "    zeroed[calls] = calls;\n"
    "    return calls * 1000 + counter_value;\n"
    "}\n"
    "const char *greeting(void) { return \"hello, image\"; }\n"
    "int macros(void) { return MAGIC + twice(OUTER) + THING + VALUE + FLAG; }\n"
    "static int hidden_helper(int x) { return x + 1; }\n"
    "int use_hidden(int x) { return hidden_helper(x) * 3; }\n";

static const char s_tables[] =
    "static int sq(int x) { return x * x; }\n"
    "static int neg(int x) { return -x; }\n"
    "int triple(int x) { return 3 * x; }\n"
    "int (*const ops[])(int) = { sq, neg, triple };\n"
    "static int values[] = { 10, 20, 30 };\n"
    "int *ptrs[] = { &values[0], &values[2] };\n"
    "const char *names[] = { \"zero\", \"one\", \"two\" };\n"
    "struct entry { const char *name; int (*fn)(int); int *slot; };\n"
    "static struct entry entries[] = { { \"sq\", sq, &values[1] }, { \"triple\", triple, 0 } };\n"
    "int apply(int i, int x) { return ops[i](x); }\n"
    "int deref(int i) { return *ptrs[i]; }\n"
    "const char *name_of(int i) { return names[i]; }\n"
    "int entry_call(int i, int x) { return entries[i].fn(x) + (entries[i].slot ? *entries[i].slot : 0); }\n"
    "typedef int (*op_fn)(int);\n"
    "op_fn pick(int i) { return ops[i]; }\n"
    "int classify(int x) {\n"
    "    switch (x) {\n"
    "    case 0: return 11; case 1: return 22; case 2: return 33; case 3: return 44;\n"
    "    case 4: return 55; case 5: return 66; case 6: return 77; case 7: return 88;\n"
    "    case 8: return 99; case 9: return 110; case 10: return 121; case 11: return 132;\n"
    "    default: return -1;\n"
    "    }\n"
    "}\n"
    "double scale(double x) { return x * 2.5 + 0.125; }\n"
    "float fscale(float x) { return x * 1.5f - 0.25f; }\n"
    "static const double weights[] = { 0.5, 0.25, 0.125 };\n"
    "double weigh(int i, double x) { return weights[i] * x + 1e10; }\n"
    "struct pt { int x, y; };\n"
    "struct big { long a, b, c, d; };\n"
    "struct vec3 { double x, y, z; };\n"
    "struct pt pt_add(struct pt a, struct pt b) { struct pt r = { a.x + b.x, a.y + b.y }; return r; }\n"
    "struct big big_twice(struct big v) { v.a *= 2; v.b *= 2; v.c *= 2; v.d *= 2; return v; }\n"
    "double dot(struct vec3 a, struct vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }\n"
    "struct vec3 cross_z(void) { struct vec3 r = { 0.5, -1.5, 2.25 }; return r; }\n"
    "long long sum_array(const int *v, int n) { long long t = 0; for (int i = 0; i < n; i++) t += v[i] * 3; return t; }\n";

static const char s_externs[] =
    "#include <stdio.h>\n"
    "#include <stdarg.h>\n"
    "extern int host_value;\n"
    "extern int host_mul(int a, int b);\n"
    "extern int host_sum(int n, ...);\n"
    "extern double host_dsum(int n, ...);\n"
    "extern long long host_mixed(const char *tag, ...);\n"
    "int *host_value_ptr = &host_value;\n"
    "int (*mul_ptr)(int, int) = host_mul;\n"
    "int use_far(int a) { host_value += a; return host_mul(host_value, 2); }\n"
    "int *addr_of_host_value(void) { return &host_value; }\n"
    "void *addr_of_host_mul(void) { return (void *)host_mul; }\n"
    "int via_ptr(int a, int b) { return mul_ptr(a, b) + *host_value_ptr; }\n"
    "int call_sum(void) { return host_sum(9, 1, 2, 3, 4, 5, 6, 7, 8, 9); }\n"
    "double call_dsum(void) { return host_dsum(10, 0.5, 1.5, 2.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0); }\n"
    "long long call_mixed(void) { return host_mixed(\"tag\", 7, 2.5, 100000000000LL, \"four\"); }\n"
    "int format(char *buf, unsigned long size) { return snprintf(buf, size, \"%d-%s-%.2f-%lld\", 42, \"x\", 1.5, 123456789012LL); }\n"
    "int vsum(int n, ...) { va_list ap; va_start(ap, n); int t = 0; for (int i = 0; i < n; i++) t += va_arg(ap, int); va_end(ap); return t; }\n"
    "double vdsum(int n, ...) { va_list ap; va_start(ap, n); double t = 0; for (int i = 0; i < n; i++) t += va_arg(ap, double); va_end(ap); return t; }\n"
    "int vformat(char *buf, unsigned long size, const char *fmt, ...) { va_list ap; va_start(ap, fmt);\n"
    "    int n = vsnprintf(buf, size, fmt, ap); va_end(ap); return n; }\n"
    "int vformat_late(int a1, int a2, int a3, int a4, int a5, int a6, int a7, int a8, char *buf, const char *fmt, ...) {\n"
    "    va_list ap; va_start(ap, fmt); int n = vsnprintf(buf, 64, fmt, ap); va_end(ap);\n"
    "    return n + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8; }\n"
    "int vsum_late(int a1, int a2, int a3, int a4, int a5, int a6, int a7, int n, ...) {\n"
    "    va_list ap; va_start(ap, n); int t = a1 + a2 + a3 + a4 + a5 + a6 + a7;\n"
    "    for (int i = 0; i < n; i++) t += va_arg(ap, int) * 100; va_end(ap); return t; }\n"
    "extern int maybe_there(void) __attribute__((weak));\n"
    "int has_maybe(void) { return maybe_there != 0; }\n";

static const char s_shared[] =
    "int shared = SHARED_INIT;\n"
    "int get(void) { return shared; }\n"
    "void set(int v) { shared = v; }\n";

/* ---- Tests ------------------------------------------------------------------ */

static void test_basic(void) {
    Mapped m;
    if (load(s_basic, &m) != 0) {
        CHECK(!"basic image loads");
        return;
    }
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "add")(40, 2), 42);
    int (*bump)(void) = SYM(&m, int (*)(void), "bump");
    int *counter = SYM(&m, int *, "counter_value");
    CHECK(counter != NULL);
    CHECK_EQ_INT(*counter, 5);
    CHECK_EQ_INT(bump(), 1015);
    CHECK_EQ_INT(bump(), 2025);
    *counter = 100;
    CHECK_EQ_INT(bump(), 3110);
    int *zeroed = SYM(&m, int *, "zeroed");
    CHECK_EQ_INT(zeroed[0], 0);
    CHECK_EQ_INT(zeroed[3], 3);
    CHECK_EQ_INT(zeroed[63], 0);
    const char *(*greeting)(void) = SYM(&m, const char *(*)(void), "greeting");
    CHECK(strcmp(greeting(), "hello, image") == 0);
    CHECK((uint8_t *)greeting() >= m.exec && (uint8_t *)greeting() < m.exec + m.size);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "macros")(), 1234 + 84 + 5 + 77 + 1);
    CHECK_EQ_INT(SYM(&m, int (*)(int), "use_hidden")(4), 15);
    CHECK(cf_image_find_symbol(m.image, "hidden_helper") == NULL);
    CHECK(cf_image_find_symbol(m.image, "twice") == NULL);
    CHECK(cf_image_find_symbol(m.image, "nope") == NULL);

    CfImageSegment s[CF_IMAGE_SEGMENT_COUNT];
    cf_image_get_segments(m.image, s);
    CHECK(s[0].offset == 0 && s[0].size > 0 && s[0].protection == (CF_IMAGE_PROT_READ | CF_IMAGE_PROT_EXEC));
    CHECK(s[1].offset >= s[0].size && s[1].protection == CF_IMAGE_PROT_READ);
    CHECK(s[2].offset >= s[1].offset + s[1].size && s[2].protection == (CF_IMAGE_PROT_READ | CF_IMAGE_PROT_WRITE));
    CHECK(s[2].offset + s[2].size == m.size);
    CHECK((uint8_t *)counter >= m.exec + s[2].offset && (uint8_t *)counter < m.exec + m.size);
    CHECK(code_address(bump) >= m.exec && code_address(bump) < m.exec + s[0].size);
    unload(&m);
}

typedef struct {
    int functions, data, bad;
    const Mapped *m;
} SymbolCount;

static void count_symbol(const char *name, CfImageSymbolKind kind, void *address, void *user_data) {
    SymbolCount *c = user_data;
    if (kind == CF_IMAGE_SYMBOL_FUNCTION) c->functions++;
    else c->data++;
    if (strcmp(name, "hidden_helper") == 0 || strcmp(name, "twice") == 0 || name[0] == '_') {
        fprintf(stderr, "  unexpected symbol %s\n", name);
        c->bad++;
    }
    if (code_address(address) < c->m->exec || code_address(address) >= c->m->exec + c->m->size) c->bad++;
}

static void test_symbols(void) {
    Mapped m;
    if (load(s_basic, &m) != 0) {
        CHECK(!"symbols image loads");
        return;
    }
    SymbolCount c = { 0, 0, 0, &m };
    cf_image_enumerate_symbols(m.image, count_symbol, &c);
    CHECK_EQ_INT(c.functions, 5);
    CHECK_EQ_INT(c.data, 2);
    CHECK_EQ_INT(c.bad, 0);
    int (*add)(int, int) = SYM(&m, int (*)(int, int), "add");
    cf_image_drop_metadata(m.image);
    CHECK(cf_image_find_symbol(m.image, "add") == NULL);
    CHECK_EQ_INT(add(1, 2), 3);
    CHECK(cf_image_get_size(m.image) == m.size);
    char *error = NULL;
    CHECK(cf_image_relocate(m.image, m.exec, (uintptr_t)m.exec, resolve, NULL, &error) == -1);
    CHECK(error != NULL);
    cf_image_free_error(error);
    unload(&m);
}

static void test_tables(void) {
    Mapped m;
    if (load(s_tables, &m) != 0) {
        CHECK(!"tables image loads");
        return;
    }
    int (*apply)(int, int) = SYM(&m, int (*)(int, int), "apply");
    CHECK_EQ_INT(apply(0, 7), 49);
    CHECK_EQ_INT(apply(1, 7), -7);
    CHECK_EQ_INT(apply(2, 7), 21);
    CHECK_EQ_INT(SYM(&m, int (*)(int), "deref")(0), 10);
    CHECK_EQ_INT(SYM(&m, int (*)(int), "deref")(1), 30);
    CHECK(strcmp(SYM(&m, const char *(*)(int), "name_of")(2), "two") == 0);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "entry_call")(0, 5), 45);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "entry_call")(1, 5), 15);
    int (*(*pick)(int))(int) = SYM(&m, int (*(*)(int))(int), "pick");
    CHECK((void *)pick(2) == cf_image_find_symbol(m.image, "triple"));
    void **ops = SYM(&m, void **, "ops");
    CHECK(ops[2] == cf_image_find_symbol(m.image, "triple"));
    int (*classify)(int) = SYM(&m, int (*)(int), "classify");
    for (int i = -3; i < 15; i++) CHECK_EQ_INT(classify(i), (i >= 0 && i < 12) ? (i + 1) * 11 : -1);
    double (*scale)(double) = SYM(&m, double (*)(double), "scale");
    CHECK(scale(4.0) == 10.125);
    float (*fscale)(float) = SYM(&m, float (*)(float), "fscale");
    CHECK(fscale(3.0f) == 4.25f);
    double (*weigh)(int, double) = SYM(&m, double (*)(int, double), "weigh");
    CHECK(weigh(2, 8.0) == 1e10 + 1.0);
    int arr[37];
    long long expect = 0;
    for (int i = 0; i < 37; i++) {
        arr[i] = i * i - 50;
        expect += arr[i] * 3;
    }
    CHECK_EQ_INT(SYM(&m, long long (*)(const int *, int), "sum_array")(arr, 37), expect);
    unload(&m);
}

/* ---- Aggregates by value (abi_shapes.h) ---------------------------------------- */

#define SELF host_
#define OTHER host_
#define ABI_SHAPES_VA_IN_IMAGE
#include "abi_shapes.h"
#undef SELF
#undef OTHER

#define SHAPE_SYMBOLS(K, T) \
    { "host_make_" #T, (void *)host_make_##T }, { "host_sum_" #T, (void *)host_sum_##T }, \
    { "host_mix_" #T, (void *)host_mix_##T }, { "host_late_" #T, (void *)host_late_##T }, \
    { "host_spill_" #T, (void *)host_spill_##T }, { "host_edge_" #T, (void *)host_edge_##T }, \
    { "host_echo_" #T, (void *)host_echo_##T }, { "host_va_" #T, (void *)host_va_##T },

static const HostSymbol s_shape_symbols[] = { ABI_SHAPES(SHAPE_SYMBOLS) };

static void *resolve_shapes(const char *name, void *user_data) {
    for (size_t i = 0; i < sizeof(s_shape_symbols) / sizeof(s_shape_symbols[0]); i++)
        if (!strcmp(s_shape_symbols[i].name, name)) return s_shape_symbols[i].address;
    return resolve(name, user_data);
}

static const char s_shapes_image[] =
    "#define SELF img_\n"
    "#define OTHER host_\n"
    "#define ABI_SHAPES_DECLARE_OTHER\n"
    "#define ABI_SHAPES_VA_IN_IMAGE\n"
    "#include \"abi_shapes.h\"\n";

static Mapped s_shapes;

static int load_shapes(const char *source) {
    char *error = NULL;
    CfImage *image = compile(source, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        return -1;
    }
    s_resolve = resolve_shapes;
    int mapped = map_image(image, &s_shapes);
    s_resolve = resolve;
    if (mapped != 0) {
        fprintf(stderr, "map failed: %s\n", s_last_error);
        cf_image_free(image);
        return -1;
    }
    return 0;
}

/* The same work done four ways must agree with the host's own result:
 * image to host directly and through pointers, host to image through the
 * image's table and through pointers from the symbol table. */
#define CHECK_SHAPE(K, T) \
    do { \
        Mapped *m = &s_shapes; \
        struct ops_##T no_va = host_ops_##T; \
        no_va.va = NULL; \
        struct ops_##T from_symbols = { \
            SYM(m, K T (*)(int), "img_make_" #T), SYM(m, long long (*)(K T), "img_sum_" #T), \
            SYM(m, void *, "img_mix_" #T), SYM(m, void *, "img_late_" #T), \
            SYM(m, void *, "img_spill_" #T), SYM(m, void *, "img_edge_" #T), \
            SYM(m, K T (*)(int, K T, double), "img_echo_" #T), \
            SYM(m, void *, "img_va_" #T), \
        }; \
        const struct ops_##T *img_ops = SYM(m, const struct ops_##T *, "img_ops_" #T); \
        long long (*drive)(int) = SYM(m, long long (*)(int), "img_drive_" #T); \
        long long (*drive_ptr)(int, const struct ops_##T *) = \
            SYM(m, long long (*)(int, const struct ops_##T *), "img_drive_ptr_" #T); \
        if (!img_ops || !drive || !drive_ptr || !from_symbols.make || !from_symbols.echo) { \
            check(0, "image defines the " #T " functions", __LINE__); \
            break; \
        } \
        long long (*self_va)(int) = SYM(m, long long (*)(int), "img_self_va_" #T); \
        check(self_va != NULL && from_symbols.va != NULL, #T ": image defines va", __LINE__); \
        for (int seed = 1; seed < 40; seed += 19) { \
            if (self_va) check(self_va(seed) == host_self_va_##T(seed), #T ": image va_arg", __LINE__); \
            long long all = host_drive_##T(seed), part = host_drive_ptr_##T(seed, &no_va); \
            check(drive(seed) == all, #T ": image calls host", __LINE__); \
            check(drive_ptr(seed, &host_ops_##T) == all, #T ": image calls host pointers", __LINE__); \
            check(host_drive_ptr_##T(seed, img_ops) == (img_ops->va ? all : part), \
                  #T ": host calls image table", __LINE__); \
            check(host_drive_ptr_##T(seed, &from_symbols) == (from_symbols.va ? all : part), \
                  #T ": host calls image symbols", __LINE__); \
            check(drive_ptr(seed, img_ops) == (img_ops->va ? all : part), \
                  #T ": image calls own table", __LINE__); \
        } \
    } while (0);

/* Gum's cmodule_should_support_varargs, reduced: a static variadic
 * function that only its own image calls, with struct variadic arguments. */
static const char s_static_va[] =
    "#include <stdarg.h>\n"
    "struct m { unsigned long long a, b; };\n"
    "struct l { unsigned long long a, b; unsigned char c; };\n"
    "static long long special(const char *f, ...) {\n"
    "    va_list ap; long long h = 0; va_start(ap, f);\n"
    "    for (; *f; f++) {\n"
    "        if (*f == 's') { h = h * 1000 + (unsigned char)va_arg(ap, int); }\n"
    "        else if (*f == 'l') { struct l v = va_arg(ap, struct l); h = h * 1000000 + v.a * 10000 + v.b * 100 + v.c; }\n"
    "        else { struct m v = va_arg(ap, struct m); h = h * 10000 + v.a * 100 + v.b; }\n"
    "    }\n"
    "    va_end(ap); return h; }\n"
    "long long say(void) { struct m m = { 1, 2 }; struct l l = { 3, 4, 5 }; return special(\"slsm\", 42, l, 24, m); }\n";

static void expect_rejected(const char *source, const char *message) {
    char *error = NULL;
    CfImage *image = compile(source, &error);
    check(image == NULL && error != NULL && strstr(error, message) != NULL, message, __LINE__);
    if (error) printf("  %s\n", error);
    cf_image_free(image);
    cf_image_free_error(error);
}

static void test_shapes(void) {
    if (load_shapes(s_shapes_image) != 0) {
        CHECK(!"shapes image loads");
        return;
    }
    ABI_SHAPES(CHECK_SHAPE)
    unload(&s_shapes);

    Mapped m;
    if (load(s_static_va, &m) == 0) {
        CHECK_EQ_INT(SYM(&m, long long (*)(void), "say")(), 420304050240102LL);
        unload(&m);
    } else {
        CHECK(!"static variadic image loads");
    }
    expect_rejected("struct s { int a; };\n"
                    "static int vs(struct s x, ...) { return x.a; }\n"
                    "int g(void) { struct s v = { 1 }; return vs(v, v); }\n",
                    "are not supported");
    expect_rejected("struct s { int a; };\n"
                    "int vf(struct s x, ...) { return x.a; }\n",
                    "cannot be called from outside the image");
    expect_rejected("struct s { int a; };\n"
                    "static struct s vg(int n, ...) { struct s r = { n }; return r; }\n"
                    "typedef struct s (*vg_fn)(int, ...);\n"
                    "vg_fn get(void) { return vg; }\n",
                    "cannot be called from outside the image");
#if defined(__aarch64__) && !defined(__APPLE__)
    {
        expect_rejected("struct q { long double x; };\n"
                        "extern struct q hq(struct q v);\n"
                        "int f(void) { struct q a = { 1 }; return (int)hq(a).x; }\n",
                        "long double");
    }
#endif
}

/* ---- Narrow integers (narrow.h) ------------------------------------------------- */

#define NARROW_SYMBOLS(name, type, size, value, bits) \
    { "host_take_" #name, (void *)host_take_##name }, { "host_ret_" #name, (void *)host_ret_##name }, \
    { "host_dirty_" #name, (void *)host_dirty_##name }, { "host_garbage_" #name, (void *)host_dirty_##name }, \
    { "host_va_" #name, (void *)host_va_##name },

static const HostSymbol s_narrow_symbols[] = { NARROW_TYPES(NARROW_SYMBOLS) };

static void *resolve_narrow(const char *name, void *user_data) {
    for (size_t i = 0; i < sizeof(s_narrow_symbols) / sizeof(s_narrow_symbols[0]); i++)
        if (!strcmp(s_narrow_symbols[i].name, name)) return s_narrow_symbols[i].address;
    return resolve(name, user_data);
}

static const char s_narrow[] =
    "#include <stdarg.h>\n"
    "#include \"narrow.h\"\n"
    "int apply(int i, int x) { if (i < 0) return 100; return x; }\n"
    "int is_neg(int i) { return i < 0; }\n"
    "int gt(int x, int i) { return x > i; }\n"
    "int zero_gt(int i) { return 0 > i; }\n"
    "int le_m1(int i) { return i <= -1; }\n"
    "static long long op0(void) { return 10; }\n"
    "static long long op1(void) { return 11; }\n"
    "static long long op2(void) { return 12; }\n"
    "static long long (*const ops[3])(void) = { op0, op1, op2 };\n"
    "long long pick(int i) { return ops[i + 1](); }\n"
    "long long index_neg(int i) { static const long long t[4] = { 1, 2, 3, 4 }; return t[i + 2]; }\n"
    "#define IMG(name, type, size, value, bits) \\\n"
    "    type host_garbage_##name(void); \\\n"
    "    long long take_##name(type v) { return v; } \\\n"
    "    int neg_##name(type v) { return v < 0; } \\\n"
    "    long long ret_##name(void) { return host_ret_##name(); } \\\n"
    "    long long garbage_##name(void) { return host_garbage_##name(); } \\\n"
    "    long long dirty_##name(void) { return ((type (*)(void))host_dirty_##name)(); } \\\n"
    "    long long via_##name(type (*f)(void)) { return f(); } \\\n"
    "    long long pass_##name(void) { return host_take_##name((type)(value)); } \\\n"
    "    long long va_out_##name(void) { return host_va_##name(2, (type)(value), (type)(value)); } \\\n"
    "    long long va_in_##name(int n, ...) { \\\n"
    "        va_list ap; long long sum = 0; va_start(ap, n); \\\n"
    "        for (int i = 0; i < n; i++) sum = sum * 1000 + (long long)(type)va_arg(ap, int); \\\n"
    "        va_end(ap); return sum; }\n"
    "NARROW_TYPES(IMG)\n";

#define CHECK_NARROW(name, type, size, value, bits) \
    do { \
        uint64_t dirty = NARROW_DIRTY(size, bits); \
        long long want = (long long)(type)(value); \
        check(SYM(&m, long long (*)(type), "take_" #name)((type)(value)) == want, #name ": typed argument", \
              __LINE__); \
        check(SYM(&m, long long (*)(uint64_t), "take_" #name)(dirty) == want, #name ": dirty argument", \
              __LINE__); \
        check(SYM(&m, int (*)(uint64_t), "neg_" #name)(dirty) == (want < 0), #name ": dirty compare", __LINE__); \
        check(SYM(&m, long long (*)(void), "ret_" #name)() == want, #name ": host result", __LINE__); \
        check(SYM(&m, long long (*)(void), "garbage_" #name)() == want, #name ": dirty host result", __LINE__); \
        check(SYM(&m, long long (*)(void), "dirty_" #name)() == want, #name ": dirty pointer result", __LINE__); \
        check(SYM(&m, long long (*)(void *), "via_" #name)((void *)host_dirty_##name) == want, \
              #name ": dirty callback result", __LINE__); \
        check(SYM(&m, long long (*)(void *), "via_" #name)((void *)host_ret_##name) == want, \
              #name ": callback result", __LINE__); \
        check(SYM(&m, long long (*)(void), "pass_" #name)() == want, #name ": argument to host", __LINE__); \
        check(SYM(&m, long long (*)(void), "va_out_" #name)() == want * 1000 + want, #name ": variadic to host", \
              __LINE__); \
        check(SYM(&m, long long (*)(int, ...), "va_in_" #name)(2, (type)(value), (type)(value)) == \
                  want * 1000 + want, #name ": variadic from host", __LINE__); \
        check(SYM(&m, long long (*)(int, ...), "va_in_" #name)(2, dirty, dirty) == want * 1000 + want, \
              #name ": dirty variadic from host", __LINE__); \
    } while (0);

static void test_narrow(void) {
    char *error = NULL;
    CfImage *image = compile(s_narrow, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"narrow image compiles");
        return;
    }
    Mapped m;
    s_resolve = resolve_narrow;
    int mapped = map_image(image, &m);
    s_resolve = resolve;
    if (mapped != 0) {
        CHECK(!"narrow image maps");
        cf_image_free(image);
        return;
    }
    uint64_t minus_one = UINT64_C(0xFFFFFFFF);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "apply")(-1, 3), 100);
    CHECK_EQ_INT(SYM(&m, int (*)(uint64_t, int), "apply")(minus_one, 3), 100);
    CHECK_EQ_INT(SYM(&m, int (*)(uint64_t), "is_neg")(minus_one), 1);
    CHECK_EQ_INT(SYM(&m, int (*)(int, uint64_t), "gt")(3, minus_one), 1);
    CHECK_EQ_INT(SYM(&m, int (*)(uint64_t), "zero_gt")(minus_one), 1);
    CHECK_EQ_INT(SYM(&m, int (*)(uint64_t), "le_m1")(minus_one), 1);
    CHECK_EQ_INT(SYM(&m, long long (*)(uint64_t), "pick")(minus_one), 10);
    CHECK_EQ_INT(SYM(&m, long long (*)(uint64_t), "index_neg")(minus_one), 2);
    NARROW_TYPES(CHECK_NARROW)
    unload(&m);
}

/* ---- Arguments on the stack ------------------------------------------------------- */

#define STACKED_PARAMS \
    int a, int b, int c, int d, int e, int f, int g, int h, double p, double q, double r, double s, double t, \
    double u, double v, double w, signed char sc, unsigned short us, float fl, short ss, unsigned char uc, int i
#define STACKED_ARGS 1, 2, 3, 4, 5, 6, 7, 8, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, -3, 500, 2.5f, -12, 200, 11
#define STACKED_SUM \
    long long sum = a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h; \
    sum = sum * 31 + (long long)(p + 2 * q + 3 * r + 4 * s + 5 * t + 6 * u + 7 * v + 8 * w); \
    sum = sum * 31 + sc; \
    sum = sum * 31 + us; \
    sum = sum * 31 + (long long)(fl * 2); \
    sum = sum * 31 + ss; \
    sum = sum * 31 + uc; \
    sum = sum * 31 + i;
#define STRINGIFY_STACKED(...) #__VA_ARGS__
#define STACKED_SOURCE(...) STRINGIFY_STACKED(__VA_ARGS__)

static long long host_stacked(STACKED_PARAMS) {
    STACKED_SUM
    return sum;
}

static long long host_stacked_va(STACKED_PARAMS, ...) {
    va_list ap;
    va_start(ap, i);
    STACKED_SUM
    sum = sum * 31 + va_arg(ap, int);
    sum = sum * 31 + (long long)(va_arg(ap, double) * 4);
    sum = sum * 31 + va_arg(ap, long long);
    va_end(ap);
    return sum;
}

static const HostSymbol s_stacked_symbols[] = {
    { "host_stacked", (void *)host_stacked },
    { "host_stacked_va", (void *)host_stacked_va },
};

static void *resolve_stacked(const char *name, void *user_data) {
    for (size_t i = 0; i < sizeof(s_stacked_symbols) / sizeof(s_stacked_symbols[0]); i++)
        if (!strcmp(s_stacked_symbols[i].name, name)) return s_stacked_symbols[i].address;
    return resolve(name, user_data);
}

static const char s_stacked[] =
    "#include <stdarg.h>\n"
    "extern long long host_stacked(" STACKED_SOURCE(STACKED_PARAMS) ");\n"
    "extern long long host_stacked_va(" STACKED_SOURCE(STACKED_PARAMS) ", ...);\n"
    "long long stacked(" STACKED_SOURCE(STACKED_PARAMS) ") { " STACKED_SOURCE(STACKED_SUM) " return sum; }\n"
    "long long stacked_va(" STACKED_SOURCE(STACKED_PARAMS) ", ...) {\n"
    "    va_list ap;\n"
    "    va_start(ap, i);\n"
    "    " STACKED_SOURCE(STACKED_SUM) "\n"
    "    sum = sum * 31 + va_arg(ap, int);\n"
    "    sum = sum * 31 + (long long)(va_arg(ap, double) * 4);\n"
    "    sum = sum * 31 + va_arg(ap, long long);\n"
    "    va_end(ap);\n"
    "    return sum;\n"
    "}\n"
    "long long call_stacked(void) { return host_stacked(" STACKED_SOURCE(STACKED_ARGS) "); }\n"
    "long long call_stacked_va(void) { return host_stacked_va(" STACKED_SOURCE(STACKED_ARGS) ", -7, 0.75, 1LL << 40); }\n";

/* Scalars past the argument registers, which Darwin arm64 packs by size. */
static void test_stacked(void) {
    char *error = NULL;
    CfImage *image = compile(s_stacked, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"stacked image compiles");
        return;
    }
    Mapped m;
    s_resolve = resolve_stacked;
    int mapped = map_image(image, &m);
    s_resolve = resolve;
    if (mapped != 0) {
        CHECK(!"stacked image maps");
        cf_image_free(image);
        return;
    }
    long long expected = host_stacked(STACKED_ARGS);
    long long expected_va = host_stacked_va(STACKED_ARGS, -7, 0.75, 1LL << 40);
    CHECK_EQ_INT(SYM(&m, long long (*)(STACKED_PARAMS), "stacked")(STACKED_ARGS), expected);
    CHECK_EQ_INT(SYM(&m, long long (*)(STACKED_PARAMS, ...), "stacked_va")(STACKED_ARGS, -7, 0.75, 1LL << 40),
                 expected_va);
    CHECK_EQ_INT(SYM(&m, long long (*)(void), "call_stacked")(), expected);
    CHECK_EQ_INT(SYM(&m, long long (*)(void), "call_stacked_va")(), expected_va);
    unload(&m);
}

/* ---- Implementation-defined types (types.h) ---------------------------------------- */

#define TYPES_SYMBOL(name) { "host_" #name, (void *)host_##name },

static const HostSymbol s_types_symbols[] = {
    TYPES_SYMBOL(char_take) TYPES_SYMBOL(char_ret) TYPES_SYMBOL(char_va) TYPES_SYMBOL(va_pointer_sum)
    TYPES_SYMBOL(wchar_take)
    TYPES_SYMBOL(wchar_ret) TYPES_SYMBOL(chars_sum) TYPES_SYMBOL(chars_fill) TYPES_SYMBOL(wide_sum)
    TYPES_SYMBOL(wide_fill) TYPES_SYMBOL(bits_sum) TYPES_SYMBOL(bits_fill) TYPES_SYMBOL(more_sum)
    TYPES_SYMBOL(more_fill) TYPES_SYMBOL(layout_sum) TYPES_SYMBOL(layout_fill)
};

static void *resolve_types(const char *name, void *user_data) {
    for (size_t i = 0; i < sizeof(s_types_symbols) / sizeof(s_types_symbols[0]); i++)
        if (!strcmp(s_types_symbols[i].name, name)) return s_types_symbols[i].address;
    return resolve(name, user_data);
}

/* Each property as the host compiler has it, for the image to assert. */
#define HOST_TYPE_PROPERTIES(X) \
    X(CHAR_SIGNED, (char)-1 < 0) \
    X(CHAR_MIN, CHAR_MIN) \
    X(CHAR_MAX, CHAR_MAX) \
    X(WCHAR_SIZE, sizeof(wchar_t)) \
    X(WCHAR_SIGNED, (wchar_t)-1 < 0) \
    X(WCHAR_MIN, WCHAR_MIN) \
    X(WCHAR_MAX, WCHAR_MAX) \
    X(WINT_SIZE, sizeof(wint_t)) \
    X(WINT_SIGNED, (wint_t)-1 < 0) \
    X(LONG_SIZE, sizeof(long)) \
    X(PTR_SIZE, sizeof(void *)) \
    X(SIZE_T_SIZE, sizeof(size_t)) \
    X(PTRDIFF_SIZE, sizeof(ptrdiff_t)) \
    X(INTPTR_SIZE, sizeof(intptr_t)) \
    X(BOOL_SIZE, sizeof(_Bool)) \
    X(ENUM_SMALL_SIZE, sizeof(enum types_small)) \
    X(ENUM_SMALL_SIGNED, (enum types_small)-1 < 0) \
    X(ENUM_NEGATIVE_SIZE, sizeof(enum types_negative)) \
    X(ENUM_NEGATIVE_SIGNED, (enum types_negative)-1 < 0) \
    X(ENUM_HIGH_SIZE, sizeof(enum types_high)) \
    X(ENUM_HIGH_SIGNED, (enum types_high)-1 < 0) \
    X(LONG_LONG_SIZE, sizeof(long long)) \
    X(ALIGN_LONG_LONG, offsetof(struct { char c; long long v; }, v)) \
    X(ALIGN_DOUBLE, offsetof(struct { char c; double v; }, v)) \
    X(VA_LIST_SIZE, sizeof(va_list)) \
    X(SIZEOF_CHARS, sizeof(struct types_chars)) \
    X(OFFSET_CHARS_S, offsetof(struct types_chars, s)) \
    X(OFFSET_CHARS_E, offsetof(struct types_chars, e)) \
    X(SIZEOF_WIDE, sizeof(struct types_wide)) \
    X(OFFSET_WIDE_W, offsetof(struct types_wide, w)) \
    X(OFFSET_WIDE_S, offsetof(struct types_wide, s)) \
    X(OFFSET_WIDE_V, offsetof(struct types_wide, v)) \
    X(SIZEOF_BITS, sizeof(struct types_bits)) \
    X(OFFSET_BITS_I, offsetof(struct types_bits, i)) \
    X(SIZEOF_MORE_BITS, sizeof(struct types_more_bits)) \
    X(OFFSET_MORE_BITS_C, offsetof(struct types_more_bits, c)) \
    X(SIZEOF_LAYOUT, sizeof(struct types_layout)) \
    X(OFFSET_LAYOUT_LL, offsetof(struct types_layout, ll)) \
    X(OFFSET_LAYOUT_D, offsetof(struct types_layout, d)) \
    X(OFFSET_LAYOUT_B, offsetof(struct types_layout, b)) \
    X(OFFSET_LAYOUT_E, offsetof(struct types_layout, e)) \
    X(OFFSET_LAYOUT_C4, offsetof(struct types_layout, c4))

#define TYPE_PROPERTY_COUNT(key, expr) +1
#define TYPE_PROPERTY_ASSERT(key, expr) "_Static_assert((" #expr ") == HOST_" #key ", \"" #key "\");\n"

static const char s_types[] =
    "#include <limits.h>\n"
    "#include <stdarg.h>\n"
    "#include <stddef.h>\n"
    "#include <stdint.h>\n"
    "#include <string.h>\n"
    "#include \"types.h\"\n"
    "#if defined(__CHAR_UNSIGNED__) == HOST_CHAR_SIGNED\n"
    "#error \"__CHAR_UNSIGNED__ disagrees with the host\"\n"
    "#endif\n"
    HOST_TYPE_PROPERTIES(TYPE_PROPERTY_ASSERT)
    "TYPES_FUNCTIONS(img_)\n"
    "long long char_ops(int v) {\n"
    "    char c = (char)v;\n"
    "    short t[512];\n"
    "    for (int i = 0; i < 512; i++) t[i] = (short)(i - 256);\n"
    "    short *mid = t + 256;\n"
    "    return (c < 0) * 1000000LL + (c >> 1) * 1000LL + mid[c];\n"
    "}\n"
    "long long char_to_host(int v) { return host_char_take((char)v) * 1000 + host_char_ret(v); }\n"
    "long long char_va_to_host(int v) { return host_char_va(2, (char)v, (char)(v + 1)); }\n"
    "long long wchar_to_host(int v) { return host_wchar_take((wchar_t)v) * 3 + host_wchar_ret(v); }\n"
    "long long va_split(int n, ...) {\n"
    "    va_list ap;\n"
    "    va_start(ap, n);\n"
    "    long long first = host_va_pointer_sum(n, &ap);\n"
    "    long long rest = va_arg(ap, int);\n"
    "    va_end(ap);\n"
    "    return first * 1000 + rest;\n"
    "}\n"
    "#define ROUNDTRIP(kind, type) \\\n"
    "    long long kind##_to_host(int seed) { type x; img_##kind##_fill(&x, seed); return host_##kind##_sum(&x); } \\\n"
    "    long long kind##_from_host(int seed) { type x; host_##kind##_fill(&x, seed); return img_##kind##_sum(&x); }\n"
    "ROUNDTRIP(chars, struct types_chars)\n"
    "ROUNDTRIP(wide, struct types_wide)\n"
    "ROUNDTRIP(bits, struct types_bits)\n"
    "ROUNDTRIP(more, struct types_more_bits)\n"
    "ROUNDTRIP(layout, struct types_layout)\n"
    "int plain_bit_field_signed(void) { struct { int x : 3; } s; memset(&s, 0xFF, sizeof(s)); return s.x < 0; }\n"
    "int enum_runtime_signed(void) { volatile enum types_small e = (enum types_small)-1; return e < 0; }\n";

static long long (*s_img_va_pointer_sum)(int n, va_list *ap);

static long long host_va_split(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long long first = s_img_va_pointer_sum(n, &ap);
    long long rest = va_arg(ap, int);
    va_end(ap);
    return first * 1000 + rest;
}

static long long host_char_ops(int v) {
    char c = (char)v;
    short t[512];
    for (int i = 0; i < 512; i++) t[i] = (short)(i - 256);
    short *mid = t + 256;
    return (c < 0) * 1000000LL + (c >> 1) * 1000LL + mid[(int)c];
}

#define CHECK_ROUNDTRIP(kind, type) \
    for (int seed = 0; seed < 4; seed++) { \
        type x, y; \
        memset(&x, 0, sizeof(x)); \
        memset(&y, 0, sizeof(y)); \
        host_##kind##_fill(&x, seed); \
        long long want = host_##kind##_sum(&x); \
        check(SYM(&m, long long (*)(int), #kind "_to_host")(seed) == want, #kind " from image to host", __LINE__); \
        check(SYM(&m, long long (*)(int), #kind "_from_host")(seed) == want, #kind " from host to image", __LINE__); \
        check(SYM(&m, long long (*)(const type *), "img_" #kind "_sum")(&x) == want, #kind " read by image", \
              __LINE__); \
        SYM(&m, void (*)(type *, int), "img_" #kind "_fill")(&y, seed); \
        check(memcmp(&x, &y, sizeof(x)) == 0, #kind " written by image", __LINE__); \
    }

static void test_types(void) {
    enum { COUNT = 0 HOST_TYPE_PROPERTIES(TYPE_PROPERTY_COUNT) };
    static char names[COUNT][32], values[COUNT][32];
    CfImageDefine defines[COUNT];
    int n = 0;
#define TYPE_PROPERTY_DEFINE(key, expr) \
    snprintf(names[n], sizeof(names[n]), "HOST_%s", #key); \
    snprintf(values[n], sizeof(values[n]), "%lld", (long long)(expr)); \
    defines[n].name = names[n]; \
    defines[n].value = values[n]; \
    n++;
    HOST_TYPE_PROPERTIES(TYPE_PROPERTY_DEFINE)
    CfImageOptions options = {
        .defines = defines, .define_count = COUNT,
        .include_dirs = (const char *const[]){ "" }, .include_dir_count = 1,
        .load_header = load_header,
        .page_size = page_size() > 16384 ? page_size() : 16384,
    };
    char *error = NULL;
    CfImage *image = cf_image_compile(s_types, &options, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"types image compiles");
        return;
    }
    Mapped m;
    s_resolve = resolve_types;
    int mapped = map_image(image, &m);
    s_resolve = resolve;
    if (mapped != 0) {
        CHECK(!"types image maps");
        cf_image_free(image);
        return;
    }
    for (int v = 0x70; v <= 0xFF; v++) {
        char c = (char)v;
        check(SYM(&m, long long (*)(char), "img_char_take")(c) == c, "char argument", __LINE__);
        check(SYM(&m, char (*)(int), "img_char_ret")(v) == c, "char result", __LINE__);
        check(SYM(&m, long long (*)(int), "char_ops")(v) == host_char_ops(v), "char operations", __LINE__);
        check(SYM(&m, long long (*)(int), "char_to_host")(v) == host_char_take(c) * 1000 + host_char_ret(v),
              "char to host", __LINE__);
        check(SYM(&m, long long (*)(int), "char_va_to_host")(v) == host_char_va(2, c, (char)(v + 1)),
              "char variadic to host", __LINE__);
        check(SYM(&m, long long (*)(int, ...), "img_char_va")(2, c, (char)(v + 1)) ==
                  host_char_va(2, c, (char)(v + 1)), "char variadic from host", __LINE__);
    }
    static const int wide_values[] = { 0x41, 0x7FFF, 0x8001, 0xFFFF, 0x10000, -1, -2 };
    for (size_t i = 0; i < sizeof(wide_values) / sizeof(wide_values[0]); i++) {
        int v = wide_values[i];
        wchar_t w = (wchar_t)v;
        check(SYM(&m, long long (*)(wchar_t), "img_wchar_take")(w) == host_wchar_take(w), "wchar_t argument",
              __LINE__);
        check(SYM(&m, wchar_t (*)(int), "img_wchar_ret")(v) == w, "wchar_t result", __LINE__);
        check(SYM(&m, long long (*)(int), "wchar_to_host")(v) == host_wchar_take(w) * 3 + host_wchar_ret(v),
              "wchar_t to host", __LINE__);
    }
    CHECK(SYM(&m, long long (*)(int, ...), "va_split")(2, 4, 5, 6) == 45006);
    s_img_va_pointer_sum = SYM(&m, long long (*)(int, va_list *), "img_va_pointer_sum");
    CHECK(host_va_split(3, 1, 2, 3, 7) == 123007);
    CHECK_ROUNDTRIP(chars, struct types_chars)
    CHECK_ROUNDTRIP(wide, struct types_wide)
    CHECK_ROUNDTRIP(bits, struct types_bits)
    CHECK_ROUNDTRIP(more, struct types_more_bits)
    CHECK_ROUNDTRIP(layout, struct types_layout)
    struct { int x : 3; } plain;
    memset(&plain, 0xFF, sizeof(plain));
    CHECK_EQ_INT(SYM(&m, int (*)(void), "plain_bit_field_signed")(), plain.x < 0);
    volatile enum types_small minus_one = (enum types_small)-1;
    CHECK_EQ_INT(SYM(&m, int (*)(void), "enum_runtime_signed")(), minus_one < 0);
    unload(&m);
}

/* ---- Wide character and string literals ------------------------------------------ */

static long long host_wide_hash(const wchar_t *s) {
    long long sum = 0;
    for (size_t i = 0; s[i]; i++) sum = sum * 31 + (long long)s[i];
    return sum;
}

/* The C library's and Windows' own, through wrappers: MSVC does not take
 * their addresses in constant initializers. */
static size_t host_wcslen(const wchar_t *s) {
    return wcslen(s);
}

#ifdef _WIN32
static int WINAPI host_lstrlenW(LPCWSTR s) {
    return lstrlenW(s);
}
#endif

static const HostSymbol s_wide_symbols[] = {
    { "host_wide_hash", (void *)host_wide_hash },
    { "wcslen", (void *)host_wcslen },
#ifdef _WIN32
    { "lstrlenW", (void *)host_lstrlenW },
#endif
};

static void *resolve_wide(const char *name, void *user_data) {
    for (size_t i = 0; i < sizeof(s_wide_symbols) / sizeof(s_wide_symbols[0]); i++)
        if (!strcmp(s_wide_symbols[i].name, name)) return s_wide_symbols[i].address;
    return resolve(name, user_data);
}

static const char s_wide[] =
    "#include <stddef.h>\n"
    "extern size_t wcslen(const wchar_t *s);\n"
    "extern long long host_wide_hash(const wchar_t *s);\n"
    "const wchar_t *g_pointer = L\"pointer \\u00e9\\U0001F600\";\n"
    "wchar_t g_array[] = L\"array\";\n"
    "wchar_t g_sized[8] = L\"ab\";\n"
    "const wchar_t g_concat[] = L\"wide\" \"narrow\" L\"\\x41\\101\" \"\\u00e9\";\n"
    "const wchar_t g_utf8[] = L\"\xc3\xa9\xf0\x9f\x98\x80\";\n"
    "unsigned short g_u16[] = u\"\\U0001F600x\";\n"
    "unsigned int g_u32[] = U\"\\U0001F600x\";\n"
    "char g_u8[] = u8\"\\u00e9\" \"!\";\n"
    "#define WIDEN2(x) L ## x\n"
    "#define WIDEN(x) WIDEN2(x)\n"
    "const wchar_t *g_pasted = WIDEN(\"pasted\");\n"
    "_Static_assert(sizeof(L\"ab\") == 3 * sizeof(wchar_t), \"sizeof L\");\n"
    "_Static_assert(sizeof(u\"ab\") == 6 && sizeof(U\"ab\") == 12, \"sizeof u and U\");\n"
    "_Static_assert(sizeof(L'a') == sizeof(wchar_t) && sizeof(u'a') == 2 && sizeof(U'a') == 4, \"sizeof chars\");\n"
    "_Static_assert(sizeof(g_concat) == 14 * sizeof(wchar_t), \"concatenation\");\n"
    "long long char_values(void) { return L'a' * 1000000LL + L'\\u00e9' * 1000 + u'\\x7fff' + U'\\U0001F600'; }\n"
    "int wide_negative(void) { return L'\\xffff' < 0; }\n"
    "int narrow_char(void) { return '\\xff'; }\n"
    "size_t pointer_length(void) { return wcslen(g_pointer); }\n"
    "size_t local_lengths(void) {\n"
    "    wchar_t buffer[] = L\"local\\u00e9\";\n"
    "    wchar_t padded[6] = L\"ab\";\n"
    "    const wchar_t *p = L\"lit\" L\"eral\";\n"
    "    return wcslen(buffer) * 10000 + wcslen(p) * 100 + wcslen(padded) * 10 + padded[5] + sizeof(buffer) / sizeof(wchar_t);\n"
    "}\n"
    "long long pass_literal(void) { return host_wide_hash(L\"pass\\U0001F600\"); }\n"
    "const wchar_t *get_literal(void) { return L\"get \\u00e9\"; }\n"
    "wchar_t index_literal(int i) { return L\"xyz\"[i]; }\n"
    "#ifdef _WIN32\n"
    "int __stdcall lstrlenW(const wchar_t *s);\n"
    "int windows_length(void) { return lstrlenW(L\"W api \\u00e9\\U0001F600\"); }\n"
    "#endif\n";

static void test_wide(void) {
    char *error = NULL;
    CfImage *image = compile(s_wide, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"wide image compiles");
        return;
    }
    Mapped m;
    s_resolve = resolve_wide;
    int mapped = map_image(image, &m);
    s_resolve = resolve;
    if (mapped != 0) {
        CHECK(!"wide image maps");
        cf_image_free(image);
        return;
    }
    static const wchar_t pointer[] = L"pointer \u00e9\U0001F600", concat[] = L"widenarrowAA\u00e9";
    CHECK(wcscmp(*SYM(&m, const wchar_t **, "g_pointer"), pointer) == 0);
    CHECK(memcmp(SYM(&m, const wchar_t *, "g_array"), L"array", sizeof(L"array")) == 0);
    static const wchar_t sized[8] = L"ab";
    CHECK(memcmp(SYM(&m, const wchar_t *, "g_sized"), sized, sizeof(sized)) == 0);
    CHECK(memcmp(SYM(&m, const wchar_t *, "g_concat"), concat, sizeof(concat)) == 0);
    CHECK(memcmp(SYM(&m, const wchar_t *, "g_utf8"), L"\u00e9\U0001F600", sizeof(L"\u00e9\U0001F600")) == 0);
    static const unsigned short u16[] = { 0xD83D, 0xDE00, 'x', 0 };
    static const unsigned int u32[] = { 0x1F600, 'x', 0 };
    static const char u8[] = { (char)0xC3, (char)0xA9, '!', 0 };
    CHECK(memcmp(SYM(&m, const unsigned short *, "g_u16"), u16, sizeof(u16)) == 0);
    CHECK(memcmp(SYM(&m, const unsigned int *, "g_u32"), u32, sizeof(u32)) == 0);
    CHECK(memcmp(SYM(&m, const char *, "g_u8"), u8, sizeof(u8)) == 0);
    CHECK(wcscmp(*SYM(&m, const wchar_t **, "g_pasted"), L"pasted") == 0);
    CHECK(SYM(&m, long long (*)(void), "char_values")() == 'a' * 1000000LL + 0xE9 * 1000 + 0x7FFF + 0x1F600);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "wide_negative")(), (wchar_t)0xFFFF < 0);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "narrow_char")(), '\xff');
    CHECK(SYM(&m, size_t (*)(void), "pointer_length")() == wcslen(pointer));
    CHECK(SYM(&m, size_t (*)(void), "local_lengths")() == 6 * 10000 + 7 * 100 + 2 * 10 + 0 + 7);
    CHECK(SYM(&m, long long (*)(void), "pass_literal")() == host_wide_hash(L"pass\U0001F600"));
    CHECK(wcscmp(SYM(&m, const wchar_t *(*)(void), "get_literal")(), L"get \u00e9") == 0);
    CHECK(SYM(&m, wchar_t (*)(int), "index_literal")(1) == L'y');
#ifdef _WIN32
    CHECK_EQ_INT(SYM(&m, int (*)(void), "windows_length")(), 9);
#endif
    unload(&m);
    expect_rejected("int f(void) { return L'ab'; }", "multi-character wide character literals");
    expect_rejected("int f(void) { return u'\\U0001F600'; }", "does not fit in a 16-bit character literal");
    expect_rejected("const void *p = L\"a\" u\"b\";", "different prefixes");
    expect_rejected("const void *p = u\"\\x10000\";", "escape sequence out of range");
    expect_rejected("const void *p = L\"\\x\";", "no following hex digits");
    expect_rejected("const void *p = L\"\xff\";", "invalid UTF-8");
}

/* ---- long double --------------------------------------------------------------- */

#if CONV_LONG_DOUBLE_UNSUPPORTED

#if CONV_HOST_LDBL_MANT_DIG == 113
#define UNSUPPORTED_LONG_DOUBLE "IEEE binary128"
#else
#define UNSUPPORTED_LONG_DOUBLE "x87's 80-bit format"
#endif

#define resolve_conversions resolve

static void test_long_double(void) {
    static const char *const rejected[][2] = {
        { "long double f(void) { return 1; }\n",
          "long double return value is not supported: this target's long double is " UNSUPPORTED_LONG_DOUBLE },
        { "double f(long double x) { return (double)x; }\n", "long double parameter" },
        { "typedef long double ld;\nextern void f(ld *p);\n", "long double parameter" },
        { "typedef long double (*fn)(int);\n", "long double return value" },
        { "struct s { char c; long double x; };\n", "long double struct or union member" },
        { "union u { long double x[2]; };\n", "long double struct or union member" },
        { "extern int printf(const char *, ...);\nvoid f(void) { long double x = 1; printf(\"%Lf\", x); }\n",
          "long double variadic argument" },
        { "extern int printf(const char *, ...);\nvoid f(void) { printf(\"%Lf\", 2.5L); }\n",
          "long double variadic argument" },
        { "extern int printf(const char *, ...);\nvoid f(double d) { long double x = d; printf(\"%Lf\", x * d); }\n",
          "long double variadic argument" },
        { "#include <stdarg.h>\ndouble f(int n, ...) { va_list ap; va_start(ap, n); double d = (double)va_arg(ap, long double); va_end(ap); return d; }\n",
          "long double va_arg type" },
    };
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++)
        expect_rejected(rejected[i][0], rejected[i][1]);

    char *error = NULL;
    CfImage *image = compile("double local(double x) { long double a = x, b = a * 3.0L; long double *p = &b; return (double)(*p + 1); }\n"
                             "struct s { char c; long double *p; };\n"
                             "int size(void) { return (int)sizeof(long double); }\n", &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"local long double compiles");
        return;
    }
    Mapped m;
    if (map_image(image, &m) != 0) {
        CHECK(!"local long double image maps");
        cf_image_free(image);
        return;
    }
    CHECK(SYM(&m, double (*)(double), "local")(2.5) == 8.5);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "size")(), 8);
    unload(&m);
}

#else

typedef struct {
    char c;
    long double x;
    int i;
} LongDoubleRecord;

static long double host_ld_scale(long double a, int n, long double b) {
    return a * n + b;
}

static long double host_ld_digits(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long double sum = 0;
    for (int i = 0; i < n; i++) sum = sum * 10 + va_arg(ap, long double);
    va_end(ap);
    return sum;
}

static long double host_ld_nine(long double a, long double b, long double c, long double d, long double e,
                                long double f, long double g, long double h, long double i) {
    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + 9 * i;
}

static long double host_ld_record(const LongDoubleRecord *r) {
    return r->c + r->x * 10 + r->i * 100;
}

#if LDBL_MANT_DIG == 113
/* The binary128 runtime that images call for long double arithmetic, from
 * libgcc; only their addresses are taken. */
#define QUAD_RUNTIME(X) \
    X(__addtf3) X(__subtf3) X(__multf3) X(__divtf3) X(__negtf2) X(__eqtf2) X(__netf2) X(__letf2) X(__getf2) \
    X(__extendsftf2) X(__extenddftf2) X(__trunctfsf2) X(__trunctfdf2) X(__fixtfdi) X(__fixunstfdi) \
    X(__floatditf) X(__floatunditf)
#define DECLARE_QUAD_RUNTIME(name) extern void name(void);
QUAD_RUNTIME(DECLARE_QUAD_RUNTIME)
#define QUAD_RUNTIME_SYMBOL(name) { #name, (void *)name },
#else
#define QUAD_RUNTIME(X)
#endif

static const HostSymbol s_long_double_symbols[] = {
    { "host_ld_scale", (void *)host_ld_scale },
    { "host_ld_digits", (void *)host_ld_digits },
    { "host_ld_nine", (void *)host_ld_nine },
    { "host_ld_record", (void *)host_ld_record },
    QUAD_RUNTIME(QUAD_RUNTIME_SYMBOL)
};

static void *resolve_long_double(const char *name, void *user_data) {
    for (size_t i = 0; i < sizeof(s_long_double_symbols) / sizeof(s_long_double_symbols[0]); i++)
        if (!strcmp(s_long_double_symbols[i].name, name)) return s_long_double_symbols[i].address;
    return resolve(name, user_data);
}

#define resolve_conversions resolve_long_double

static const char s_long_double[] =
    "#include <stdarg.h>\n"
    "typedef struct { char c; long double x; int i; } LongDoubleRecord;\n"
    "extern long double host_ld_scale(long double a, int n, long double b);\n"
    "extern long double host_ld_digits(int n, ...);\n"
    "extern long double host_ld_nine(long double a, long double b, long double c, long double d, long double e,\n"
    "                                long double f, long double g, long double h, long double i);\n"
    "extern long double host_ld_record(const LongDoubleRecord *r);\n"
    "long double scale(long double a, int n, long double b) { return a * n + b; }\n"
    "long double call_scale(void) { return host_ld_scale(1.5L, 3, 0.25L) + 1; }\n"
    "long double digits(int n, ...) {\n"
    "    va_list ap;\n"
    "    va_start(ap, n);\n"
    "    long double sum = 0;\n"
    "    for (int i = 0; i < n; i++) sum = sum * 10 + va_arg(ap, long double);\n"
    "    va_end(ap);\n"
    "    return sum;\n"
    "}\n"
    "long double mixed(int n, ...) {\n"
    "    va_list ap;\n"
    "    va_start(ap, n);\n"
    "    long double sum = 0;\n"
    "    for (int i = 0; i < n; i++) {\n"
    "        sum = sum * 10 + va_arg(ap, int);\n"
    "        sum = sum * 10 + va_arg(ap, long double);\n"
    "        sum = sum * 10 + va_arg(ap, double);\n"
    "    }\n"
    "    va_end(ap);\n"
    "    return sum;\n"
    "}\n"
    "long double named(int a, int b, int c, int d, int e, int f, int g, long double h, int n, ...) {\n"
    "    va_list ap;\n"
    "    va_start(ap, n);\n"
    "    long double sum = a + b + c + d + e + f + g + h;\n"
    "    for (int i = 0; i < n; i++) {\n"
    "        sum = sum * 10 + va_arg(ap, long double);\n"
    "        sum = sum * 10 + va_arg(ap, int);\n"
    "    }\n"
    "    va_end(ap);\n"
    "    return sum;\n"
    "}\n"
    "long double call_digits(void) { return host_ld_digits(10, 1.0L, 2.0L, 3.0L, 4.0L, 5.0L, 6.0L, 7.0L, 8.0L, 9.0L, 1.0L); }\n"
    "long double nine(long double a, long double b, long double c, long double d, long double e,\n"
    "                 long double f, long double g, long double h, long double i) {\n"
    "    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + 9 * i;\n"
    "}\n"
    "long double call_nine(void) { return host_ld_nine(1, 2, 3, 4, 5, 6, 7, 8, 9); }\n"
    "long double call_record(void) { LongDoubleRecord r = { 3, 4.5L, 6 }; return host_ld_record(&r); }\n"
    "void fill_record(LongDoubleRecord *r, long double x) { r->c = 7; r->x = x; r->i = 9; }\n"
    "long double precision(long double one) { return (one + 1e-25L) - one; }\n"
    "int size(void) { return (int)sizeof(long double); }\n";

static void test_long_double(void) {
    char *error = NULL;
    CfImage *image = compile(s_long_double, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"long double image compiles");
        return;
    }
    Mapped m;
    s_resolve = resolve_long_double;
    int mapped = map_image(image, &m);
    s_resolve = resolve;
    if (mapped != 0) {
        CHECK(!"long double image maps");
        cf_image_free(image);
        return;
    }
    volatile long double one = 1;
    CHECK(SYM(&m, long double (*)(long double, int, long double), "scale")(1.25L, 5, 0.5L) == 6.75L);
    CHECK(SYM(&m, long double (*)(void), "call_scale")() == 5.75L);
    CHECK(SYM(&m, long double (*)(int, ...), "digits")(10, 1.0L, 2.0L, 3.0L, 4.0L, 5.0L, 6.0L, 7.0L, 8.0L, 9.0L, 1.0L) ==
          1234567891.0L);
    CHECK(SYM(&m, long double (*)(int, ...), "mixed")(3, 1, 2.0L, 3.0, 4, 5.0L, 6.0, 7, 8.0L, 9.0) == 123456789.0L);
    CHECK(SYM(&m, long double (*)(int, int, int, int, int, int, int, long double, int, ...), "named")(
              1, 1, 1, 1, 1, 1, 1, 2.0L, 2, 3.0L, 4, 5.0L, 6) == 93456);
    CHECK(SYM(&m, long double (*)(void), "call_digits")() == 1234567891.0L);
    CHECK(SYM(&m, long double (*)(long double, long double, long double, long double, long double, long double,
                                  long double, long double, long double), "nine")(1, 2, 3, 4, 5, 6, 7, 8, 9) == 285);
    CHECK(SYM(&m, long double (*)(void), "call_nine")() == 285);
    CHECK(SYM(&m, long double (*)(void), "call_record")() == 3 + 45 + 600);
    LongDoubleRecord record = { 0, 0, 0 };
    SYM(&m, void (*)(LongDoubleRecord *, long double), "fill_record")(&record, 0.125L);
    CHECK(record.c == 7 && record.x == 0.125L && record.i == 9);
    CHECK(SYM(&m, long double (*)(long double), "precision")(one) == (one + 1e-25L) - one);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "size")(), (int)sizeof(long double));
    unload(&m);
}

#endif

/* ---- Conversions --------------------------------------------------------------- */

CONV_PAIRS(CONV_DECLARE_TABLES, host_)

static const char s_conversions[] =
    "#include \"conversions.h\"\n"
    "CONV_PAIRS(CONV_TABLES, img_)\n"
    "CONV_PAIRS(CONV_FUNCTIONS, img_)\n";

static int same_value(const uint8_t *a, const uint8_t *b, size_t size, int is_ld) {
    if (is_ld) {
        CONV_LD x, y;
        memcpy(&x, a, sizeof(x));
        memcpy(&y, b, sizeof(y));
        return x == y && !signbit(x) == !signbit(y);
    }
    return memcmp(a, b, size) == 0;
}

static void show_value(const char *label, const uint8_t *v, size_t size) {
    fprintf(stderr, " %s ", label);
    for (size_t i = size; i-- > 0;) fprintf(stderr, "%02x", v[i]);
}

/* Compares `count` results with the host's; `got` is one result at a time
 * when `run` is set. */
static void check_results(const char *name, const char *variant, const uint8_t *src, size_t from_size,
                          const uint8_t *want, const uint8_t *got, size_t count, size_t to_size, int to_ld,
                          void (*run)(const void *, void *)) {
    int ok = 1;
    for (size_t i = 0; i < count; i++) {
        uint8_t one[16];
        const uint8_t *g = got + i * to_size;
        if (run) {
            run(src + i * from_size, one);
            g = one;
        }
        if (!same_value(g, want + i * to_size, to_size, to_ld)) {
            ok = 0;
            fprintf(stderr, "conversion %s (%s) of value %zu:", name, variant, i);
            show_value("from", src + i * from_size, from_size);
            show_value("got", g, to_size);
            show_value("want", want + i * to_size, to_size);
            fprintf(stderr, "\n");
        }
    }
    check(ok, name, __LINE__);
}

static void check_conversion(const Mapped *m, const char *name, const void *src, size_t from_size,
                             const void *want, size_t count, size_t to_size, int to_ld) {
    char symbol[64];
    snprintf(symbol, sizeof(symbol), "img_run_%s", name);
    void (*run)(const void *, void *) = SYM(m, void (*)(const void *, void *), symbol);
    snprintf(symbol, sizeof(symbol), "img_fold_%s", name);
    void (*fold)(void *) = SYM(m, void (*)(void *), symbol);
    snprintf(symbol, sizeof(symbol), "img_tab_%s", name);
    const uint8_t *table = SYM(m, const uint8_t *, symbol);
    if (!run || !fold || !table) {
        check(0, name, __LINE__);
        return;
    }
    uint8_t folded[64 * 16];
    fold(folded);
    check_results(name, "run time", src, from_size, want, NULL, count, to_size, to_ld, run);
    check_results(name, "folded", src, from_size, want, folded, count, to_size, to_ld, NULL);
    check_results(name, "static", src, from_size, want, table, count, to_size, to_ld, NULL);
}

#define CONV_IS_LD_b 0
#define CONV_IS_LD_i8 0
#define CONV_IS_LD_u8 0
#define CONV_IS_LD_i16 0
#define CONV_IS_LD_u16 0
#define CONV_IS_LD_i32 0
#define CONV_IS_LD_u32 0
#define CONV_IS_LD_i64 0
#define CONV_IS_LD_u64 0
#define CONV_IS_LD_f32 0
#define CONV_IS_LD_f64 0
#define CONV_IS_LD_ld 1
#define CONV_COUNT(v, F, T) +1
#define CONV_CHECK(p, FN, F, TN, T, LIST)                                                       \
    check_conversion(&m, #FN "_" #TN, host_src_##FN##_##TN, sizeof(F), host_tab_##FN##_##TN, \
                     0 LIST(CONV_COUNT, F, T), sizeof(T), CONV_IS_LD_##TN);

static void test_conversions(void) {
    Mapped m;
    s_resolve = resolve_conversions;
    int loaded = load(s_conversions, &m);
    s_resolve = resolve;
    if (loaded != 0) {
        CHECK(!"conversions image loads");
        return;
    }
    CONV_PAIRS(CONV_CHECK, img_)
    unload(&m);
}

/* ---- Implicit imports ---------------------------------------------------------- */

/* The symbols an image asked its resolver for, space-separated. */
static char s_imports[256];

static void *resolve_recording(const char *name, void *user_data) {
    size_t used = strlen(s_imports);
    snprintf(s_imports + used, sizeof(s_imports) - used, "%s ", name);
    if (!strcmp(name, "sin")) return (void *)sin;
    if (!strcmp(name, "cos")) return (void *)cos;
    return resolve(name, user_data);
}

#ifndef _WIN32
/* A misaligned atomic access kills the process with the trap instruction,
 * BRK or UD2, writing nothing. */
static void check_misaligned_trap(int (*misaligned)(void *)) {
    int output[2];
    if (pipe(output) != 0) {
        CHECK(!"pipe");
        return;
    }
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    if (child == 0) {
        dup2(output[1], 1);
        dup2(output[1], 2);
        static int word[2];
        misaligned(word);
        _exit(0);
    }
    close(output[1]);
    char text[64];
    ssize_t length = read(output[0], text, sizeof(text));
    close(output[0]);
    int status = 0;
    CHECK(child > 0 && waitpid(child, &status, 0) == child);
#if defined(__x86_64__)
    const int trap = SIGILL;
#else
    const int trap = SIGTRAP;
#endif
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == trap);
    CHECK(length == 0);
}
#endif

/* Generated code imports only what the source names: checks trap bare, and
 * sin and cos of one value stay two calls. */
static const char s_implicit_imports[] =
    "extern double sin(double);\n"
    "extern double cos(double);\n"
    "double both(double x) { return sin(x) * 10 + cos(x); }\n"
    "int misaligned(void *p) { return __atomic_load_n((int *)((char *)p + 1), 5); }\n"
    "long long checked(long long *p, short *q) {\n"
    "    __atomic_store_n(q, 3, 5);\n"
    "    return __atomic_fetch_add(p, 2, 5) + __atomic_exchange_n(p, 7, 5) + __atomic_load_n(q, 5);\n"
    "}\n";

static void test_implicit_imports(void) {
    char *error = NULL;
    CfImage *image = compile(s_implicit_imports, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"implicit imports image compiles");
        return;
    }
    Mapped m;
    s_imports[0] = '\0';
    s_resolve = resolve_recording;
    int mapped = map_image(image, &m);
    s_resolve = resolve;
    if (mapped != 0) {
        CHECK(!"implicit imports image maps");
        cf_image_free(image);
        return;
    }
    check(!strcmp(s_imports, "sin cos ") || !strcmp(s_imports, "cos sin "), s_imports, __LINE__);
    CHECK(SYM(&m, double (*)(double), "both")(0.5) == sin(0.5) * 10 + cos(0.5));
    long long value = 40;
    short narrow = 0;
    CHECK(SYM(&m, long long (*)(long long *, short *), "checked")(&value, &narrow) == 40 + 42 + 3 && value == 7);
#ifndef _WIN32
    check_misaligned_trap(SYM(&m, int (*)(void *), "misaligned"));
#endif
    unload(&m);
}

/* ---- <ptrauth.h> ---------------------------------------------------------------- */

static const char s_ptrauth[] =
    "#include <ptrauth.h>\n"
    "#include <stddef.h>\n"
    "#define KEYED(name, key) \\\n"
    "    void *sign_##name(void *p, size_t d) { return ptrauth_sign_unauthenticated(p, key, d); }\\\n"
    "    void *auth_##name(void *p, size_t d) { return ptrauth_auth_data(p, key, d); }\\\n"
    "    void *strip_##name(void *p) { return ptrauth_strip(p, key); }\n"
    "KEYED(ia, ptrauth_key_asia)\n"
    "KEYED(ib, ptrauth_key_process_dependent_code)\n"
    "KEYED(da, ptrauth_key_asda)\n"
    "KEYED(db, ptrauth_key_process_dependent_data)\n"
    "size_t blend(void *p, unsigned v) { return ptrauth_blend_discriminator(p, v); }\n"
    "size_t string_discriminator(void) { return ptrauth_string_discriminator(\"frida\"); }\n"
    "#if __has_feature(ptrauth_intrinsics)\n"
    "static const size_t s_constant = ptrauth_string_discriminator(\"cmodule\");\n"
    "#else\n"
    "static const size_t s_constant = 0;\n"
    "#endif\n"
    "size_t constant_discriminator(void) { return s_constant; }\n"
    "size_t generic(size_t a, size_t b) { return ptrauth_sign_generic_data(a, b); }\n"
    "void *resign(void *p, size_t d) { return ptrauth_auth_and_resign(p, ptrauth_key_asia, d, ptrauth_key_asib, d + 1); }\n"
    "typedef int (*binary_fn)(int, int);\n"
    "static int add(int a, int b) { return a + b; }\n"
    "binary_fn signed_add(void) {\n"
    "    void *plain = ptrauth_strip((void *)add, ptrauth_key_function_pointer);\n"
    "    return (binary_fn)ptrauth_sign_unauthenticated(plain, ptrauth_key_function_pointer, 0);\n"
    "}\n"
    "binary_fn plain_add(void) { return (binary_fn)ptrauth_strip((void *)add, ptrauth_key_function_pointer); }\n"
    "int call_signed(binary_fn f) { return f(20, 22); }\n"
    "binary_fn authenticate_function(binary_fn f, size_t d) { return ptrauth_auth_function(f, ptrauth_key_asia, d); }\n"
    "int features(void) {\n"
    "    int r = 0;\n"
    "#if __has_feature(ptrauth_intrinsics)\n"
    "    r |= 1;\n"
    "#endif\n"
    "#if __has_feature(ptrauth_calls)\n"
    "    r |= 2;\n"
    "#endif\n"
    "#ifdef __arm64e__\n"
    "    r |= 4;\n"
    "#endif\n"
    "#if defined(__PTRAUTH__) && defined(__PTRAUTH_INTRINSICS__)\n"
    "    r |= 8;\n"
    "#endif\n"
    "    return r;\n"
    "}\n";

typedef void *(*PtrauthKeyed)(void *, size_t);
typedef int (*PtrauthBinary)(int, int);

static int load_ptrauth(Mapped *m, unsigned flags) {
    char *error = NULL;
    CfImage *image = compile_with_flags(s_ptrauth, flags, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        return -1;
    }
    s_imports[0] = '\0';
    s_resolve = resolve_recording;
    int mapped = map_image(image, m);
    s_resolve = resolve;
    if (mapped != 0) {
        cf_image_free(image);
        return -1;
    }
    check(s_imports[0] == '\0', s_imports, __LINE__);
    return 0;
}

/* A function of an image without pointer authentication, callable from
 * host code that has it. */
static void *unsigned_image_symbol(Mapped *m, const char *name) {
    void *p = cf_image_find_symbol(m->image, name);
#ifdef HAVE_PTRAUTH
    p = ptrauth_sign_unauthenticated(p, ptrauth_key_function_pointer, 0);
#endif
    return p;
}

/* Without pointer authentication every operation is an identity, and every
 * discriminator and signature zero. */
static void check_ptrauth_identities(Mapped *m) {
#define ISYM(type, name) ((type)unsigned_image_symbol(m, name))
    static const char *const keys[] = { "ia", "ib", "da", "db" };
    int object = 0;
    for (size_t k = 0; k < 4; k++) {
        char name[16];
        snprintf(name, sizeof(name), "sign_%s", keys[k]);
        CHECK(ISYM(PtrauthKeyed, name)(&object, 0x1234) == &object);
        snprintf(name, sizeof(name), "auth_%s", keys[k]);
        CHECK(ISYM(PtrauthKeyed, name)(&object, 0x1234) == &object);
        snprintf(name, sizeof(name), "strip_%s", keys[k]);
        CHECK(ISYM(void *(*)(void *), name)(&object) == &object);
    }
    CHECK(ISYM(size_t (*)(void *, unsigned), "blend")(&object, 0x42) == 0);
    CHECK(ISYM(size_t (*)(void), "string_discriminator")() == 0);
    CHECK(ISYM(size_t (*)(void), "constant_discriminator")() == 0);
    CHECK(ISYM(size_t (*)(size_t, size_t), "generic")(1, 2) == 0);
    CHECK(ISYM(PtrauthKeyed, "resign")(&object, 7) == &object);
    CHECK_EQ_INT(ISYM(int (*)(PtrauthBinary), "call_signed")(ISYM(PtrauthBinary (*)(void), "signed_add")()), 42);
    CHECK_EQ_INT(ISYM(int (*)(void), "features")(), 0);
#undef ISYM
}

#ifdef HAVE_PTRAUTH
static void *host_sign(int key, void *p, size_t d) {
    switch (key) {
    case 0: return ptrauth_sign_unauthenticated(p, ptrauth_key_asia, d);
    case 1: return ptrauth_sign_unauthenticated(p, ptrauth_key_asib, d);
    case 2: return ptrauth_sign_unauthenticated(p, ptrauth_key_asda, d);
    default: return ptrauth_sign_unauthenticated(p, ptrauth_key_asdb, d);
    }
}

static void *host_auth(int key, void *p, size_t d) {
    switch (key) {
    case 0: return ptrauth_auth_data(p, ptrauth_key_asia, d);
    case 1: return ptrauth_auth_data(p, ptrauth_key_asib, d);
    case 2: return ptrauth_auth_data(p, ptrauth_key_asda, d);
    default: return ptrauth_auth_data(p, ptrauth_key_asdb, d);
    }
}

/* The signal that ends a child process authenticating `pointer` with the
 * wrong discriminator, or 0 if it survives. */
static int ptrauth_failure_signal(PtrauthKeyed auth, void *pointer, size_t discriminator) {
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    if (child == 0) {
        volatile int *p = auth(pointer, discriminator);
        _exit(*p == 12345);
    }
    int status = 0;
    if (child <= 0 || waitpid(child, &status, 0) != child) return -1;
    return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

static void *host_auth_da(void *p, size_t d) {
    return ptrauth_auth_data(p, ptrauth_key_asda, d);
}

static void check_ptrauth_intrinsics(Mapped *m) {
    static const char *const keys[] = { "ia", "ib", "da", "db" };
    static int object;
    size_t discriminators[] = {
        0, 0x1234, ptrauth_blend_discriminator(&object, 0x42), ptrauth_string_discriminator("frida"),
    };
    void *pointer = &object;
    for (int k = 0; k < 4; k++) {
        char name[16];
        snprintf(name, sizeof(name), "sign_%s", keys[k]);
        PtrauthKeyed sign = SYM(m, PtrauthKeyed, name);
        snprintf(name, sizeof(name), "auth_%s", keys[k]);
        PtrauthKeyed auth = SYM(m, PtrauthKeyed, name);
        snprintf(name, sizeof(name), "strip_%s", keys[k]);
        void *(*strip)(void *) = SYM(m, void *(*)(void *), name);
        for (size_t i = 0; i < sizeof(discriminators) / sizeof(discriminators[0]); i++) {
            size_t d = discriminators[i];
            void *image_signed = sign(pointer, d), *host_signed = host_sign(k, pointer, d);
            check(image_signed == host_signed, "ptrauth sign", k * 10 + (int)i);
            check(host_auth(k, image_signed, d) == pointer, "ptrauth host auth", k * 10 + (int)i);
            check(auth(host_signed, d) == pointer, "ptrauth image auth", k * 10 + (int)i);
            check(strip(host_signed) == (k < 2 ? ptrauth_strip(host_signed, ptrauth_key_asia)
                                               : ptrauth_strip(host_signed, ptrauth_key_asda)) &&
                  strip(host_signed) == pointer, "ptrauth strip", k * 10 + (int)i);
        }
        int image_signal = ptrauth_failure_signal(auth, host_sign(k, pointer, 0x1234), 0x1235);
        int host_signal = ptrauth_failure_signal(host_auth_da, host_sign(2, pointer, 0x1234), 0x1235);
        check(image_signal > 0 && image_signal == host_signal, "ptrauth failure traps", k);
    }
    CHECK(SYM(m, size_t (*)(void *, unsigned), "blend")(&object, 0x42) == ptrauth_blend_discriminator(&object, 0x42));
    CHECK(SYM(m, size_t (*)(void), "string_discriminator")() == ptrauth_string_discriminator("frida"));
    CHECK(SYM(m, size_t (*)(void), "constant_discriminator")() == ptrauth_string_discriminator("cmodule"));
    CHECK(SYM(m, size_t (*)(size_t, size_t), "generic")(0x1111, 0x2222) == ptrauth_sign_generic_data(0x1111, 0x2222));
    void *resigned = SYM(m, PtrauthKeyed, "resign")(ptrauth_sign_unauthenticated(pointer, ptrauth_key_asia, 7), 7);
    CHECK(resigned == ptrauth_sign_unauthenticated(pointer, ptrauth_key_asib, 8));
    PtrauthBinary signed_add = SYM(m, PtrauthBinary (*)(void), "signed_add")();
    CHECK_EQ_INT(signed_add(1, 2), 3);
    CHECK_EQ_INT(SYM(m, int (*)(PtrauthBinary), "call_signed")(signed_add), 42);
    PtrauthBinary plain = SYM(m, PtrauthBinary (*)(void), "plain_add")();
    PtrauthBinary blended = ptrauth_sign_unauthenticated(plain, ptrauth_key_asia, 99);
    PtrauthBinary authenticated = SYM(m, PtrauthBinary (*)(PtrauthBinary, size_t), "authenticate_function")(blended, 99);
    CHECK(authenticated == signed_add);
    CHECK_EQ_INT(authenticated(40, 2), 42);
    CHECK_EQ_INT(SYM(m, int (*)(void), "features")(), 1 | 2 | 4 | 8);
}
#endif

static void test_ptrauth(void) {
    Mapped m;
    if (load_ptrauth(&m, 0) != 0) {
        CHECK(!"ptrauth image loads");
        return;
    }
#ifdef HAVE_PTRAUTH
    check_ptrauth_intrinsics(&m);
#else
    check_ptrauth_identities(&m);
#endif
    unload(&m);
#ifdef HAVE_PTRAUTH
    if (load_ptrauth(&m, CF_IMAGE_COMPILE_NO_PTRAUTH) != 0) {
        CHECK(!"ptrauth image without pointer authentication loads");
        return;
    }
    check_ptrauth_identities(&m);
    unload(&m);
#endif
}

/* ---- Atomic builtins ------------------------------------------------------------ */

#define ATOMIC_TYPES(X) \
    X(unsigned char, u8) X(unsigned short, u16) X(unsigned int, u32) X(unsigned long long, u64) \
    X(signed char, s8) X(int, s32)

#define ATOMIC_RMW_COUNT 34
#define ATOMIC_ACCESS_COUNT 7
#define ATOMIC_CAS_COUNT 6

static const char s_atomics[] =
    "#include <stdatomic.h>\n"
    "#define OPS(T, s) \\\n"
    "T rmw_##s(int op, T *p, T v) {\\\n"
    "    _Atomic(T) *a = (_Atomic(T) *)p;\\\n"
    "    T r = 0;\\\n"
    "    switch (op) {\\\n"
    "    case 0: return __atomic_fetch_add(p, v, __ATOMIC_RELAXED);\\\n"
    "    case 1: return __atomic_fetch_sub(p, v, __ATOMIC_ACQUIRE);\\\n"
    "    case 2: return __atomic_fetch_and(p, v, __ATOMIC_RELEASE);\\\n"
    "    case 3: return __atomic_fetch_or(p, v, __ATOMIC_ACQ_REL);\\\n"
    "    case 4: return __atomic_fetch_xor(p, v, __ATOMIC_SEQ_CST);\\\n"
    "    case 5: return __atomic_add_fetch(p, v, __ATOMIC_RELAXED);\\\n"
    "    case 6: return __atomic_sub_fetch(p, v, __ATOMIC_ACQUIRE);\\\n"
    "    case 7: return __atomic_and_fetch(p, v, __ATOMIC_RELEASE);\\\n"
    "    case 8: return __atomic_or_fetch(p, v, __ATOMIC_ACQ_REL);\\\n"
    "    case 9: return __atomic_xor_fetch(p, v, __ATOMIC_SEQ_CST);\\\n"
    "    case 10: return __sync_fetch_and_add(p, v);\\\n"
    "    case 11: return __sync_fetch_and_sub(p, v);\\\n"
    "    case 12: return __sync_fetch_and_and(p, v);\\\n"
    "    case 13: return __sync_fetch_and_or(p, v);\\\n"
    "    case 14: return __sync_fetch_and_xor(p, v);\\\n"
    "    case 15: return __sync_add_and_fetch(p, v);\\\n"
    "    case 16: return __sync_sub_and_fetch(p, v);\\\n"
    "    case 17: return __sync_and_and_fetch(p, v);\\\n"
    "    case 18: return __sync_or_and_fetch(p, v);\\\n"
    "    case 19: return __sync_xor_and_fetch(p, v);\\\n"
    "    case 20: return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL);\\\n"
    "    case 21: return __sync_lock_test_and_set(p, v);\\\n"
    "    case 22: __atomic_exchange(p, &v, &r, __ATOMIC_SEQ_CST); return r;\\\n"
    "    case 23: return atomic_fetch_add(a, v);\\\n"
    "    case 24: return atomic_fetch_sub_explicit(a, v, memory_order_relaxed);\\\n"
    "    case 25: return atomic_fetch_and(a, v);\\\n"
    "    case 26: return atomic_fetch_or(a, v);\\\n"
    "    case 27: return atomic_fetch_xor(a, v);\\\n"
    "    case 28: return atomic_exchange(a, v);\\\n"
    "    case 29: return *a += v;\\\n"
    "    case 30: return *a -= v;\\\n"
    "    case 31: return *a &= v;\\\n"
    "    case 32: return *a |= v;\\\n"
    "    case 33: return *a ^= v;\\\n"
    "    }\\\n"
    "    return 0;\\\n"
    "}\\\n"
    "T access_##s(int op, T *p, T v) {\\\n"
    "    _Atomic(T) *a = (_Atomic(T) *)p;\\\n"
    "    T r = 0;\\\n"
    "    switch (op) {\\\n"
    "    case 0: return __atomic_load_n(p, __ATOMIC_ACQUIRE);\\\n"
    "    case 1: __atomic_load(p, &r, __ATOMIC_SEQ_CST); return r;\\\n"
    "    case 2: return atomic_load(a);\\\n"
    "    case 3: __atomic_store_n(p, v, __ATOMIC_RELEASE); return 0;\\\n"
    "    case 4: __atomic_store(p, &v, __ATOMIC_SEQ_CST); return 0;\\\n"
    "    case 5: atomic_store_explicit(a, v, memory_order_relaxed); return 0;\\\n"
    "    case 6: __sync_lock_release(p); return 0;\\\n"
    "    }\\\n"
    "    return 0;\\\n"
    "}\\\n"
    "int cas_##s(int op, T *p, T *e, T v) {\\\n"
    "    _Atomic(T) *a = (_Atomic(T) *)p;\\\n"
    "    T want = *e;\\\n"
    "    switch (op) {\\\n"
    "    case 0: return __atomic_compare_exchange_n(p, e, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE);\\\n"
    "    case 1: while (!__atomic_compare_exchange_n(p, e, v, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))\\\n"
    "                if (*e != want) return 0;\\\n"
    "            return 1;\\\n"
    "    case 2: return __atomic_compare_exchange(p, e, &v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);\\\n"
    "    case 3: if (__sync_bool_compare_and_swap(p, want, v)) return 1; *e = *p; return 0;\\\n"
    "    case 4: return atomic_compare_exchange_strong(a, e, v);\\\n"
    "    case 5: { T old = __sync_val_compare_and_swap(p, want, v); *e = old; return old == want; }\\\n"
    "    }\\\n"
    "    return -1;\\\n"
    "}\\\n"
    "void hammer_##s(T *p, int n) {\\\n"
    "    for (int i = 0; i < n; i++) {\\\n"
    "        __atomic_fetch_add(p, 1, __ATOMIC_RELAXED);\\\n"
    "        __atomic_add_fetch(p, 2, __ATOMIC_SEQ_CST);\\\n"
    "        __sync_fetch_and_add(p, 3);\\\n"
    "        atomic_fetch_add((_Atomic(T) *)p, 4);\\\n"
    "        ++*(_Atomic(T) *)p;\\\n"
    "        *(_Atomic(T) *)p -= 1;\\\n"
    "        T e = __atomic_load_n(p, __ATOMIC_RELAXED);\\\n"
    "        while (!__atomic_compare_exchange_n(p, &e, (T)(e + 5), 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {}\\\n"
    "        __sync_sub_and_fetch(p, 6);\\\n"
    "        __atomic_fetch_sub(p, 1, __ATOMIC_RELEASE);\\\n"
    "    }\\\n"
    "}\n"
    "OPS(unsigned char, u8)\n"
    "OPS(unsigned short, u16)\n"
    "OPS(unsigned int, u32)\n"
    "OPS(unsigned long long, u64)\n"
    "OPS(signed char, s8)\n"
    "OPS(int, s32)\n"
    "void locked_add(unsigned char *lock, long long *counter, int n, int sync) {\n"
    "    for (int i = 0; i < n; i++) {\n"
    "        if (sync) {\n"
    "            while (__sync_lock_test_and_set(lock, 1)) {}\n"
    "            (*counter)++;\n"
    "            __sync_lock_release(lock);\n"
    "        } else {\n"
    "            while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE)) {}\n"
    "            (*counter)++;\n"
    "            __atomic_clear(lock, __ATOMIC_RELEASE);\n"
    "        }\n"
    "    }\n"
    "}\n"
    "int flags(void) {\n"
    "    static atomic_flag f = ATOMIC_FLAG_INIT;\n"
    "    unsigned char b = 0;\n"
    "    int r = atomic_flag_test_and_set(&f) * 1000 + atomic_flag_test_and_set_explicit(&f, memory_order_acquire) * 100;\n"
    "    atomic_flag_clear(&f);\n"
    "    r += atomic_flag_test_and_set(&f) * 10 + __atomic_test_and_set(&b, __ATOMIC_SEQ_CST);\n"
    "    r += b * 3;\n"
    "    __atomic_clear(&b, __ATOMIC_SEQ_CST);\n"
    "    return r + b * 7;\n"
    "}\n"
    "int fences(void) {\n"
    "    __atomic_thread_fence(__ATOMIC_SEQ_CST);\n"
    "    __atomic_signal_fence(__ATOMIC_ACQUIRE);\n"
    "    __sync_synchronize();\n"
    "    atomic_thread_fence(memory_order_release);\n"
    "    atomic_signal_fence(memory_order_seq_cst);\n"
    "    atomic_int x = 3;\n"
    "    return __atomic_always_lock_free(8, 0) + __atomic_is_lock_free(4, 0) * 2 + atomic_is_lock_free(&x) * 4 +\n"
    "           !__atomic_always_lock_free(16, 0) * 8 + (ATOMIC_INT_LOCK_FREE == 2) * 16 + kill_dependency(x) * 32;\n"
    "}\n";

/* The neighbours of an atomic object, which its operations must not touch. */
#define ATOMIC_FENCED(cell, fence) ((cell)[0] == (fence) && (cell)[2] == (fence) && (cell)[3] == (fence))

/* The operations of rmw_*: GCC's fetch_OP, OP_fetch, __sync_fetch_and_OP and
 * __sync_OP_and_fetch for add, sub, and, or and xor, three exchanges, then
 * C11's fetch_OP, exchange, and compound assignment. */
#define ATOMIC_EXPECT(T, s) \
    static T atomic_rmw_expect_##s(int op, T old, T v, T *object) { \
        int kind = op < 20 ? op % 5 : op < 23 ? 5 : op < 28 ? op - 23 : op == 28 ? 5 : op - 29; \
        int returns_new = (op >= 5 && op < 10) || (op >= 15 && op < 20) || op >= 29; \
        switch (kind) { \
        case 0: *object = (T)(old + v); break; \
        case 1: *object = (T)(old - v); break; \
        case 2: *object = (T)(old & v); break; \
        case 3: *object = (T)(old | v); break; \
        case 4: *object = (T)(old ^ v); break; \
        default: *object = v; break; \
        } \
        return returns_new ? *object : old; \
    } \
    static void check_atomics_##s(Mapped *m) { \
        T (*rmw)(int, T *, T) = SYM(m, T (*)(int, T *, T), "rmw_" #s); \
        T (*access)(int, T *, T) = SYM(m, T (*)(int, T *, T), "access_" #s); \
        int (*cas)(int, T *, T *, T) = SYM(m, int (*)(int, T *, T *, T), "cas_" #s); \
        T old = (T)0xF0E1D2C3B4A59687ULL, v = (T)0x1122334455667798ULL; \
        T fence = (T)0x5A5A5A5A5A5A5A5AULL; \
        for (int op = 0; op < ATOMIC_RMW_COUNT; op++) { \
            T cell[4] = { fence, old, fence, fence }, want_object; \
            T want = atomic_rmw_expect_##s(op, old, v, &want_object); \
            T got = rmw(op, &cell[1], v); \
            check(got == want && cell[1] == want_object && ATOMIC_FENCED(cell, fence), "atomic rmw " #s, op); \
        } \
        for (int op = 0; op < ATOMIC_ACCESS_COUNT; op++) { \
            T cell[4] = { fence, old, fence, fence }; \
            T got = access(op, &cell[1], v); \
            T want = op < 3 ? old : 0; \
            T want_object = op < 3 ? old : op < 6 ? v : 0; \
            check(got == want && cell[1] == want_object && ATOMIC_FENCED(cell, fence), "atomic access " #s, op); \
        } \
        for (int op = 0; op < ATOMIC_CAS_COUNT; op++) { \
            T cell[4] = { fence, old, fence, fence }, expected[4] = { fence, old, fence, fence }; \
            int ok = cas(op, &cell[1], &expected[1], v); \
            check(ok == 1 && cell[1] == v && expected[1] == old && ATOMIC_FENCED(cell, fence) && \
                  ATOMIC_FENCED(expected, fence), "atomic cas success " #s, op); \
            expected[1] = (T)(old + 1); \
            ok = cas(op, &cell[1], &expected[1], old); \
            check(ok == 0 && cell[1] == v && expected[1] == v && ATOMIC_FENCED(cell, fence) && \
                  ATOMIC_FENCED(expected, fence), "atomic cas failure " #s, op); \
        } \
    }
ATOMIC_TYPES(ATOMIC_EXPECT)

typedef struct {
    void (*hammer)(void *, int);
    void *object;
    int n;
} AtomicHammer;

static void *atomic_hammer_main(void *p) {
    AtomicHammer *h = p;
    h->hammer(h->object, h->n);
    return NULL;
}

typedef struct {
    void (*add)(unsigned char *, long long *, int, int);
    unsigned char *lock;
    long long *counter;
    int n, sync;
} AtomicLocked;

static void *atomic_locked_main(void *p) {
    AtomicLocked *l = p;
    l->add(l->lock, l->counter, l->n, l->sync);
    return NULL;
}

#define ATOMIC_HAMMER(T, s) \
    { \
        T object = 0; \
        AtomicHammer h = { (void (*)(void *, int))SYM(&m, void (*)(T *, int), "hammer_" #s), &object, n }; \
        Thread threads[2]; \
        for (int i = 0; i < 2; i++) CHECK(start_thread(&threads[i], atomic_hammer_main, &h, 1 << 20) == 0); \
        for (int i = 0; i < 2; i++) join_thread(threads[i]); \
        CHECK(object == (T)(2 * n * 8)); \
    }
#define ATOMIC_CHECK(T, s) check_atomics_##s(&m);


static void test_atomics(void) {
    char *error = NULL;
    CfImage *image = compile(s_atomics, &error);
    if (!image) {
        fprintf(stderr, "compile failed: %s\n", error ? error : "(no message)");
        cf_image_free_error(error);
        CHECK(!"atomics image compiles");
        return;
    }
    Mapped m;
    s_imports[0] = '\0';
    s_resolve = resolve_recording;
    int mapped = map_image(image, &m);
    s_resolve = resolve;
    if (mapped != 0) {
        CHECK(!"atomics image maps");
        cf_image_free(image);
        return;
    }
    check(s_imports[0] == '\0', s_imports, __LINE__);
    ATOMIC_TYPES(ATOMIC_CHECK)
    CHECK_EQ_INT(SYM(&m, int (*)(void), "flags")(), 100 + 3);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "fences")(), 1 + 2 + 4 + 8 + 16 + 3 * 32);
    const int n = 20000;
    ATOMIC_TYPES(ATOMIC_HAMMER)
    for (int sync = 0; sync < 2; sync++) {
        unsigned char lock = 0;
        long long counter = 0;
        AtomicLocked l = { SYM(&m, void (*)(unsigned char *, long long *, int, int), "locked_add"), &lock, &counter, n, sync };
        Thread threads[2];
        for (int i = 0; i < 2; i++) CHECK(start_thread(&threads[i], atomic_locked_main, &l, 1 << 20) == 0);
        for (int i = 0; i < 2; i++) join_thread(threads[i]);
        CHECK(counter == 2LL * n && lock == 0);
    }
    unload(&m);
}

/* ---- Instruction set baseline ------------------------------------------------------ */

static const char s_isa[] =
    "#include <math.h>\n"
    "int popc(unsigned long long x) { return __builtin_popcountll(x); }\n"
    "double fl(double x) { return floor(x); }\n"
    "float flf(float x) { return floorf(x); }\n"
    "void vmul(int *d, const int *s) { for (int i = 0; i < 64; i++) d[i] *= s[i]; }\n"
    "void vmin(int *d, const int *s) { for (int i = 0; i < 64; i++) if (s[i] < d[i]) d[i] = s[i]; }\n"
    "void vmax(int *d, const int *s) { for (int i = 0; i < 64; i++) if (s[i] > d[i]) d[i] = s[i]; }\n";

#if defined(__x86_64__) || defined(_M_X64)
/* Counts the x86-64 encodings past SSE2 that the backend can emit. */
static int count_extensions(const Mapped *m) {
    CfImageSegment segments[CF_IMAGE_SEGMENT_COUNT];
    cf_image_get_segments(m->image, segments);
    const uint8_t *p = m->exec + segments[CF_IMAGE_SEGMENT_TEXT].offset;
    size_t n = segments[CF_IMAGE_SEGMENT_TEXT].size;
    int count = 0;
    for (size_t i = 0; i + 4 < n; i++) {
        size_t j = i + ((p[i + 1] & 0xF0) == 0x40 ? 2 : 1);
        if (p[i] == 0xF3 && p[j] == 0x0F && p[j + 1] == 0xB8) count++;                       /* popcnt */
        if (p[i] == 0x66 && p[j] == 0x0F && p[j + 1] == 0x3A && (p[j + 2] == 0x0A || p[j + 2] == 0x0B))
            count++;                                                                         /* roundss/sd */
        if (p[i] == 0x66 && p[j] == 0x0F && p[j + 1] == 0x38 &&
            (p[j + 2] == 0x40 || p[j + 2] == 0x39 || p[j + 2] == 0x3D))
            count++;                                                                         /* pmulld/pminsd/pmaxsd */
    }
    return count;
}
#endif

static void check_isa_results(const Mapped *m) {
    static const unsigned long long words[] = { 0, 1, 0x8000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL,
                                                0x0123456789ABCDEFULL, 0xF0F0F0F00F0F0F0FULL };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        CHECK_EQ_INT(SYM(m, int (*)(unsigned long long), "popc")(words[i]), popcount64(words[i]));
    static const double values[] = { 0.0, -0.0, 0.5, -0.5, 1.0, -1.0, 1.5, -1.5, 2.5e15, -2.5e15 + 0.5,
                                     4503599627370495.5, -4503599627370495.5, 9007199254740993.0, 1e300,
                                     -1e300, 1e-300, -1e-300, 123456.75, -123456.75 };
    double (*fl)(double) = SYM(m, double (*)(double), "fl");
    float (*flf)(float) = SYM(m, float (*)(float), "flf");
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        double want = floor(values[i]), got = fl(values[i]);
        check(got == want && signbit(got) == signbit(want), "floor", __LINE__);
        float wantf = floorf((float)values[i]), gotf = flf((float)values[i]);
        check(gotf == wantf && signbit(gotf) == signbit(wantf), "floorf", __LINE__);
    }
    check(isinf(fl(INFINITY)) && isinf(fl(-INFINITY)) && fl(-INFINITY) < 0 && isnan(fl(NAN)), "floor inf/nan",
          __LINE__);
    check(isinf(flf(INFINITY)) && isnan(flf(NAN)) && flf(8388607.5f) == 8388607.0f &&
          flf(-8388607.5f) == -8388608.0f, "floorf edges", __LINE__);
    int d[64], s[64], want[64];
    for (int op = 0; op < 3; op++) {
        for (int i = 0; i < 64; i++) {
            d[i] = (i * 7919) % 1000 - 500 + (i == 3 ? -2147483647 : 0);
            s[i] = (i * 104729) % 997 - 400 + (i == 5 ? 2147483647 : 0);
            want[i] = op == 0 ? (int)((unsigned)d[i] * (unsigned)s[i]) : op == 1 ? (s[i] < d[i] ? s[i] : d[i])
                                                                               : (s[i] > d[i] ? s[i] : d[i]);
        }
        SYM(m, void (*)(int *, const int *), op == 0 ? "vmul" : op == 1 ? "vmin" : "vmax")(d, s);
        check(memcmp(d, want, sizeof(d)) == 0, op == 0 ? "vmul" : op == 1 ? "vmin" : "vmax", __LINE__);
    }
}

/* ---- Code pointers (signed on arm64e) ------------------------------------- */

static const char s_code_pointers[] =
    "typedef int (*binop)(int, int);\n"
    "typedef struct { long a, b, c; } Big;\n"
    "typedef Big (*maker)(long);\n"
    "int host_apply(binop f, int a, int b);\n"
    "long host_apply_big(Big (*f)(long), long x);\n"
    "int host_mul(int a, int b);\n"
    "void qsort(void *base, unsigned long n, unsigned long size,\n"
    "           int (*compare)(const void *, const void *));\n"
    "static int add(int a, int b) { return a + b; }\n"
    "static int sub(int a, int b) { return a - b; }\n"
    "static int mul(int a, int b) { return a * b; }\n"
    "static Big make_big(long x) { Big big = { x, 2 * x, 3 * x }; return big; }\n"
    "binop table[] = { add, sub, mul, host_mul };\n"
    "struct { int tag; binop f; Big (*g)(long); } entry = { 7, sub, make_big };\n"
    "int pass_to_host(int a, int b) { return host_apply(sub, a, b); }\n"
    "long pass_big_to_host(long x) { return host_apply_big(make_big, x); }\n"
    "int call_pointer(binop f, int a, int b) { return f(a, b); }\n"
    "long call_big_pointer(Big (*f)(long), long x) { Big big = f(x); return big.a + big.b + big.c; }\n"
    "int call_table(int i, int a, int b) { return table[i](a, b); }\n"
    "int call_entry(int a, int b) { return entry.f(a, b); }\n"
    "binop get_mul(void) { return mul; }\n"
    "binop get_host_mul(void) { return host_mul; }\n"
    "maker get_make_big(void) { return make_big; }\n"
    "int via_import(int a, int b) { return host_mul(a, b); }\n"
    "static int compare(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }\n"
    "int sorted(void) {\n"
    "    int v[5] = { 5, 3, 1, 4, 2 };\n"
    "    qsort(v, 5, sizeof(int), compare);\n"
    "    return v[0] * 10000 + v[1] * 1000 + v[2] * 100 + v[3] * 10 + v[4];\n"
    "}\n"
    "int dispatch(int op, int x) {\n"
    "    switch (op) {\n"
    "    case 0: return x + 1; case 1: return x * 2; case 2: return x - 3; case 3: return x ^ 5;\n"
    "    case 4: return x << 2; case 5: return x >> 1; case 6: return -x; case 7: return x * x;\n"
    "    default: return 0;\n"
    "    }\n"
    "}\n"
    "int threaded(int n) {\n"
    "    static void *labels[] = { &&inc, &&dbl, &&done };\n"
    "    static const int program[] = { 0, 1, 0, 1, 2 };\n"
    "    int x = 1, pc = 0;\n"
    "    goto *labels[program[pc]];\n"
    "inc:\n"
    "    x++;\n"
    "    goto *labels[program[++pc]];\n"
    "dbl:\n"
    "    x *= 2;\n"
    "    goto *labels[program[++pc]];\n"
    "done:\n"
    "    return x + n;\n"
    "}\n"
    "__attribute__((weak)) int host_apply(binop f, int a, int b);\n"
    "__attribute__((weak)) int not_provided(int x);\n"
    "int call_weak(int a, int b) { return host_apply(add, a, b); }\n"
    "int call_missing(int x) { return not_provided ? not_provided(x) : -x; }\n"
    "#ifndef _WIN32\n"
    "typedef long jump_buffer[64];\n"
    "int setjmp(jump_buffer env);\n"
    "void longjmp(jump_buffer env, int value);\n"
    "static jump_buffer env;\n"
    "static void throw_value(int value) { longjmp(env, value); }\n"
    "int catch_value(int value) {\n"
    "    volatile int caught = setjmp(env);\n"
    "    if (caught) return caught * 10;\n"
    "    throw_value(value);\n"
    "    return -1;\n"
    "}\n"
    "#endif\n";

static Big host_make_big(long x) {
    Big big = { x, x, x };
    return big;
}

#ifdef HAVE_PTRAUTH
/* Whether p carries an arm64e signature for the IA key and discriminator 0. */
static int is_signed_code_pointer(const void *p) {
    void *plain = ptrauth_strip((void *)p, ptrauth_key_function_pointer);
    return p != plain && ptrauth_sign_unauthenticated(plain, ptrauth_key_function_pointer, 0) == p;
}
#endif

typedef int (*BinOp)(int, int);

static void test_code_pointers(void) {
    Mapped m;
    if (load(s_code_pointers, &m) != 0) {
        CHECK(!"code pointers image loads");
        return;
    }
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "pass_to_host")(9, 4), 5);
    CHECK_EQ_INT(SYM(&m, long (*)(long), "pass_big_to_host")(5), 30);
    CHECK_EQ_INT(SYM(&m, int (*)(BinOp, int, int), "call_pointer")(host_mul, 6, 7), 42);
    CHECK_EQ_INT(SYM(&m, long (*)(Big (*)(long), long), "call_big_pointer")(host_make_big, 4), 12);
    int (*call_table)(int, int, int) = SYM(&m, int (*)(int, int, int), "call_table");
    CHECK_EQ_INT(call_table(0, 6, 3), 9);
    CHECK_EQ_INT(call_table(1, 6, 3), 3);
    CHECK_EQ_INT(call_table(2, 6, 3), 18);
    CHECK_EQ_INT(call_table(3, 6, 3), 18);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "call_entry")(6, 3), 3);
    BinOp *table = SYM(&m, BinOp *, "table");
    CHECK_EQ_INT(table[0](2, 5), 7);
    CHECK_EQ_INT(table[2](2, 5), 10);
    CHECK(table[3] == host_mul);
    struct { int tag; BinOp f; Big (*g)(long); } *entry = SYM(&m, void *, "entry");
    CHECK_EQ_INT(entry->tag, 7);
    CHECK_EQ_INT(entry->f(2, 5), -3);
    CHECK_EQ_INT(entry->g(3).c, 9);
    BinOp mul = SYM(&m, BinOp (*)(void), "get_mul")();
    CHECK_EQ_INT(mul(4, 5), 20);
    CHECK(SYM(&m, BinOp (*)(void), "get_host_mul")() == host_mul);
    CHECK_EQ_INT(SYM(&m, Big (*(*)(void))(long), "get_make_big")()(2).b, 4);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "via_import")(3, 5), 15);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "sorted")(), 12345);
    int (*dispatch)(int, int) = SYM(&m, int (*)(int, int), "dispatch");
    static const int dispatched[] = { 8, 14, 4, 2, 28, 3, -7, 49, 0 };
    for (int op = 0; op < 9; op++)
        CHECK_EQ_INT(dispatch(op, 7), dispatched[op]);
    CHECK_EQ_INT(SYM(&m, int (*)(int), "threaded")(100), 110);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "call_weak")(20, 3), 23);
    CHECK_EQ_INT(SYM(&m, int (*)(int), "call_missing")(8), -8);
#ifndef _WIN32
    CHECK_EQ_INT(SYM(&m, int (*)(int), "catch_value")(4), 40);
#endif
#ifdef HAVE_PTRAUTH
    CHECK(is_signed_code_pointer(mul));
    CHECK(is_signed_code_pointer(table[0]));
    CHECK(is_signed_code_pointer(entry->g));
    CHECK(is_signed_code_pointer(cf_image_find_symbol(m.image, "call_table")));
    CHECK(!is_signed_code_pointer(table));
    CHECK(code_address(table) == (uint8_t *)table);
#endif
    unload(&m);

    /* Forcing signing off: the image then hands out plain code pointers,
     * which arm64e callers cannot use. */
    if (load_with_flags(s_code_pointers, CF_IMAGE_COMPILE_NO_PTRAUTH, &m) != 0) {
        CHECK(!"unsigned code pointers image loads");
        return;
    }
    void *get_mul = cf_image_find_symbol(m.image, "get_mul");
    table = SYM(&m, BinOp *, "table");
#ifdef HAVE_PTRAUTH
    CHECK(!is_signed_code_pointer(get_mul));
    get_mul = ptrauth_sign_unauthenticated(get_mul, ptrauth_key_function_pointer, 0);
    BinOp plain = ((BinOp (*)(void))get_mul)();
    CHECK(!is_signed_code_pointer(plain));
    CHECK(code_address(plain) == (uint8_t *)plain);
    CHECK(!is_signed_code_pointer(table[0]));
    CHECK(code_address(table[0]) == (uint8_t *)table[0]);
#else
    CHECK_EQ_INT(((BinOp (*)(void))get_mul)()(4, 5), 20);
    CHECK_EQ_INT(table[2](6, 3), 18);
#endif
    unload(&m);
}

#if defined(__x86_64__) || defined(_M_X64)
static int cpu_has_popcnt_and_sse41(void) {
#ifdef _MSC_VER
    int regs[4];
    __cpuid(regs, 1);
    unsigned ecx = (unsigned)regs[2];
#else
    unsigned eax, ebx, ecx, edx;
    __asm__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
#endif
    return (ecx & (1u << 23)) && (ecx & (1u << 19));
}
#endif

/* ---- Platform ABI details ----------------------------------------------- */

static const char s_platform[] =
    "#include <stddef.h>\n"
    "#include <stdarg.h>\n"
    "struct pair16 { long long a, b; };\n"
    "extern double host_vmix(double first, int n, ...);\n"
    "extern long long host_vstraddle(int a, int b, int c, int d, int e, int f, int g, ...);\n"
    "double img_vmix(double first, int n, ...) { va_list ap; va_start(ap, n); double t = first;\n"
    "    for (int i = 0; i < n; i++) { t += va_arg(ap, int) * 10; t += va_arg(ap, double); } va_end(ap); return t; }\n"
    "long long img_vstraddle(int a, int b, int c, int d, int e, int f, int g, ...) { va_list ap; va_start(ap, g);\n"
    "    struct pair16 p = va_arg(ap, struct pair16); int tail = va_arg(ap, int); va_end(ap);\n"
    "    return a + b + c + d + e + f + g + p.a * 1000 + p.b * 100000 + tail; }\n"
    "double call_vmix(int which) { double (*f)(double, int, ...) = which ? img_vmix : host_vmix;\n"
    "    return f(0.5, 5, 1, 1.5, 2, 2.5, 3, 3.5, 4, 4.5, 5, 5.25); }\n"
    "long long call_vstraddle(int which) { struct pair16 p = { 7, 9 };\n"
    "    return which ? img_vstraddle(1, 2, 3, 4, 5, 6, 7, p, 11) : host_vstraddle(1, 2, 3, 4, 5, 6, 7, p, 11); }\n"
    "extern int host_aligned(void);\n"
    "extern double host_dsum(int n, ...);\n"
    "extern int host_mul(int a, int b);\n"
    "int aligned_plain(void) { return host_aligned(); }\n"
    "int aligned_live(int a, int b) { int x = a * 3, y = b * 5; int r = host_aligned(); return r + (x + y == a * 3 + b * 5); }\n"
    "int aligned_alloca(int n) { char *p = __builtin_alloca(n); p[0] = 1; return host_aligned() + p[0]; }\n"
    "int aligned_va(void) { return (int)host_dsum(3, 1.0, 2.0, 3.0) + host_aligned(); }\n"
    "int big_frame(int i) { volatile char big[300000]; big[0] = 1; big[i] = 2; return big[0] + big[i]; }\n"
    "int big_alloca(int n) { char *p = __builtin_alloca(n); p[0] = 1; p[n - 1] = 2; return p[0] + p[n - 1]; }\n"
    "int alloca_then_call(int n) { char *p = __builtin_alloca(n); for (int i = 0; i < n; i++) p[i] = (char)i;\n"
    "    int m = host_mul(n, 2) + (int)host_dsum(6, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0);\n"
    "    int sum = 0; for (int i = 0; i < n; i++) sum += p[i]; return sum + m; }\n"
    "int sizes(void) { return (int)(sizeof(long) * 100 + sizeof(wchar_t) * 10 + sizeof(void *)); }\n"
    "int long_double_size(void) { return (int)sizeof(long double); }\n"
    "double g_fp;\n"
    "long long g_gp;\n"
    "static double poly(double x, int n) { double r = 0; for (int i = 0; i < n; i++) r = r * x + i; return r; }\n"
    "void fp_pressure(void) { double a = poly(1.5, 7), b = poly(2.5, 5), c = poly(0.5, 9);\n"
    "    long long s = 0; for (int i = 0; i < 50; i++) s += i * i;\n"
    "    g_fp = a + b * c + (double)s + host_dsum(2, a, b); }\n"
    "void gp_pressure(void) { long long a = g_gp + 1, b = a * 3, c = b ^ 5, d = c + a, e = d * b, f = e - c;\n"
    "    int t = host_mul((int)a, (int)b); g_gp = a + b + c + d + e + f + t; }\n"
    "long long gp_storm(long long s) {\n"
    "    long long v[24];\n"
    "    long long a0 = s + 1, a1 = s * 3, a2 = s ^ 5, a3 = s - 7, a4 = s * s, a5 = s + 11, a6 = s * 13, a7 = s ^ 17,\n"
    "              a8 = s + 19, a9 = s * 23, a10 = s ^ 29, a11 = s - 31, a12 = s + 37, a13 = s * 41, a14 = s ^ 43,\n"
    "              a15 = s - 47, a16 = s + 53, a17 = s * 59, a18 = s ^ 61, a19 = s - 67, a20 = s + 71, a21 = s * 73,\n"
    "              a22 = s ^ 79, a23 = s - 83;\n"
    "    for (int i = 0; i < 24; i++) v[i] = host_mul((int)s, i);\n"
    "    return a0 * a1 + a2 * a3 + a4 * a5 + a6 * a7 + a8 * a9 + a10 * a11 + a12 * a13 + a14 * a15 + a16 * a17 +\n"
    "           a18 * a19 + a20 * a21 + a22 * a23 + v[s & 15];\n"
    "}\n";

typedef struct {
    const Mapped *m;
    int frame, alloca_sum;
} StackRun;

static void *stack_main(void *arg) {
    StackRun *run = arg;
    run->frame = SYM(run->m, int (*)(int), "big_frame")(299999);
    run->alloca_sum = SYM(run->m, int (*)(int), "big_alloca")(500000);
    return NULL;
}

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__) || defined(_M_ARM64) || defined(__aarch64__))
#define HAVE_PRESERVE_THUNK 1

/* Calls fn with known values in every non-volatile register and stores what
 * they hold afterwards in out[0..PRESERVED_WORDS). */
typedef void (*PreserveThunk)(void (*fn)(void), uint64_t *out);

#define SENTINEL UINT64_C(0x5A5A5A5A00000000)

static PreserveThunk finish_thunk(uint8_t *code, size_t size) {
    DWORD old;
    VirtualProtect(code, 4096, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), code, size);
    return (PreserveThunk)(void *)code;
}
#endif

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
/* x86-64: rbx, rbp, rsi, rdi, r12-r15, then xmm6-15 in both lanes. */
#define PRESERVED_WORDS 28

static uint64_t preserved_expected(int i) {
    return i < 8 ? SENTINEL + 1 + (uint64_t)i : SENTINEL + 22 + (uint64_t)(i - 8) / 2;
}

static size_t put_bytes(uint8_t *code, size_t at, const char *bytes, size_t n) {
    memcpy(code + at, bytes, n);
    return at + n;
}

static PreserveThunk make_preserve_thunk(void) {
    static const uint8_t gprs[8] = { 3, 5, 6, 7, 12, 13, 14, 15 };
    uint8_t *code = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    size_t n = 0;
    for (int i = 0; i < 8; i++) {                                   /* push rbx..r15 */
        if (gprs[i] >= 8) code[n++] = 0x41;
        code[n++] = (uint8_t)(0x50 + (gprs[i] & 7));
    }
    n = put_bytes(code, n, "\x48\x81\xEC\xD8\x00\x00\x00", 7);         /* sub rsp, 0xD8 */
    n = put_bytes(code, n, "\x48\x89\x94\x24\xC0\x00\x00\x00", 8);     /* mov [rsp+0xC0], rdx */
    for (int i = 0; i < 10; i++) {                                  /* movdqu [rsp+0x20+16i], xmm(6+i) */
        int x = 6 + i;
        code[n++] = 0xF3;
        if (x >= 8) code[n++] = 0x44;
        code[n++] = 0x0F; code[n++] = 0x7F;
        code[n++] = (uint8_t)(0x84 | ((x & 7) << 3)); code[n++] = 0x24;
        uint32_t d = 0x20u + 16u * (uint32_t)i;
        memcpy(code + n, &d, 4); n += 4;
    }
    n = put_bytes(code, n, "\x49\x89\xCB", 3);                           /* mov r11, rcx */
    code[n++] = 0x48; code[n++] = 0xB8;                             /* mov rax, SENTINEL */
    uint64_t sentinel = SENTINEL;
    memcpy(code + n, &sentinel, 8); n += 8;
    for (int i = 0; i < 8; i++) {                                   /* lea gpr, [rax + 1 + i] */
        code[n++] = (uint8_t)(0x48 | (gprs[i] >= 8 ? 4 : 0));
        code[n++] = 0x8D;
        code[n++] = (uint8_t)(0x40 | ((gprs[i] & 7) << 3));
        code[n++] = (uint8_t)(1 + i);
    }
    for (int i = 0; i < 10; i++) {
        int x = 6 + i;
        code[n++] = 0x48; code[n++] = 0x8D; code[n++] = 0x48; code[n++] = (uint8_t)(16 + x);   /* lea rcx, [rax+16+x] */
        code[n++] = 0x66; code[n++] = (uint8_t)(x >= 8 ? 0x4C : 0x48); code[n++] = 0x0F; code[n++] = 0x6E;
        code[n++] = (uint8_t)(0xC1 | ((x & 7) << 3));                                          /* movq xmmx, rcx */
        code[n++] = 0x66; if (x >= 8) code[n++] = 0x45; code[n++] = 0x0F; code[n++] = 0x6C;
        code[n++] = (uint8_t)(0xC0 | ((x & 7) << 3) | (x & 7));                               /* punpcklqdq xmmx, xmmx */
    }
    n = put_bytes(code, n, "\x41\xFF\xD3", 3);                           /* call r11 */
    n = put_bytes(code, n, "\x48\x8B\x8C\x24\xC0\x00\x00\x00", 8);     /* mov rcx, [rsp+0xC0] */
    for (int i = 0; i < 8; i++) {                                   /* mov [rcx+8i], gpr */
        code[n++] = (uint8_t)(0x48 | (gprs[i] >= 8 ? 4 : 0));
        code[n++] = 0x89;
        code[n++] = (uint8_t)(0x41 | ((gprs[i] & 7) << 3));
        code[n++] = (uint8_t)(8 * i);
    }
    for (int i = 0; i < 10; i++) {                                  /* movdqu [rcx+64+16i], xmm(6+i) */
        int x = 6 + i;
        code[n++] = 0xF3;
        if (x >= 8) code[n++] = 0x44;
        code[n++] = 0x0F; code[n++] = 0x7F;
        code[n++] = (uint8_t)(0x81 | ((x & 7) << 3));
        uint32_t d = 64u + 16u * (uint32_t)i;
        memcpy(code + n, &d, 4); n += 4;
    }
    for (int i = 0; i < 10; i++) {                                  /* movdqu xmm(6+i), [rsp+0x20+16i] */
        int x = 6 + i;
        code[n++] = 0xF3;
        if (x >= 8) code[n++] = 0x44;
        code[n++] = 0x0F; code[n++] = 0x6F;
        code[n++] = (uint8_t)(0x84 | ((x & 7) << 3)); code[n++] = 0x24;
        uint32_t d = 0x20u + 16u * (uint32_t)i;
        memcpy(code + n, &d, 4); n += 4;
    }
    n = put_bytes(code, n, "\x48\x81\xC4\xD8\x00\x00\x00", 7);         /* add rsp, 0xD8 */
    for (int i = 7; i >= 0; i--) {                                  /* pop r15..rbx */
        if (gprs[i] >= 8) code[n++] = 0x41;
        code[n++] = (uint8_t)(0x58 + (gprs[i] & 7));
    }
    code[n++] = 0xC3;
    return finish_thunk(code, n);
}
#elif defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
/* arm64: x19-x28, then d8-d15. */
#define PRESERVED_WORDS 18

static uint64_t preserved_expected(int i) {
    return SENTINEL + 1 + (uint64_t)i;
}

static PreserveThunk make_preserve_thunk(void) {
    uint32_t *code = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    size_t n = 0;
    code[n++] = 0xA9807BFDu | (0x6Au << 15);                          /* stp x29, x30, [sp, #-176]! */
    code[n++] = 0x910003FDu;                                          /* mov x29, sp */
    for (uint32_t r = 19; r < 29; r += 2)                             /* stp x19..x28, [sp, #16..] */
        code[n++] = 0xA90003E0u | ((16u + 8u * (r - 19u)) / 8u << 15) | (r + 1u) << 10 | r;
    for (uint32_t d = 8; d < 16; d += 2)                              /* stp d8..d15, [sp, #96..] */
        code[n++] = 0x6D0003E0u | ((96u + 8u * (d - 8u)) / 8u << 15) | (d + 1u) << 10 | d;
    code[n++] = 0xF9000000u | (160u / 8u) << 10 | 31u << 5 | 1u;       /* str x1, [sp, #160] */
    code[n++] = 0xAA0003F0u;                                          /* mov x16, x0 */
    code[n++] = 0xD2E00000u | 0x5A5Au << 5 | 17u;                     /* movz x17, #0x5a5a, lsl #48 */
    code[n++] = 0xF2C00000u | 0x5A5Au << 5 | 17u;                     /* movk x17, #0x5a5a, lsl #32 */
    for (uint32_t r = 19; r < 29; r++)                                /* add xr, x17, #(r - 18) */
        code[n++] = 0x91000000u | (r - 18u) << 10 | 17u << 5 | r;
    for (uint32_t d = 8; d < 16; d++) {
        code[n++] = 0x91000000u | (d + 3u) << 10 | 17u << 5 | 9u;     /* add x9, x17, #(d + 3) */
        code[n++] = 0x9E670000u | 9u << 5 | d;                        /* fmov dd, x9 */
    }
    code[n++] = 0xD63F0200u;                                          /* blr x16 */
    code[n++] = 0xF9400000u | (160u / 8u) << 10 | 31u << 5 | 1u;       /* ldr x1, [sp, #160] */
    for (uint32_t r = 19; r < 29; r++)                                /* str xr, [x1, #8(r - 19)] */
        code[n++] = 0xF9000000u | (r - 19u) << 10 | 1u << 5 | r;
    for (uint32_t d = 8; d < 16; d++)                                 /* str dd, [x1, #80 + 8(d - 8)] */
        code[n++] = 0xFD000000u | (10u + d - 8u) << 10 | 1u << 5 | d;
    for (uint32_t r = 19; r < 29; r += 2)
        code[n++] = 0xA94003E0u | ((16u + 8u * (r - 19u)) / 8u << 15) | (r + 1u) << 10 | r;
    for (uint32_t d = 8; d < 16; d += 2)
        code[n++] = 0x6D4003E0u | ((96u + 8u * (d - 8u)) / 8u << 15) | (d + 1u) << 10 | d;
    code[n++] = 0xA8C07BFDu | (22u << 15);                            /* ldp x29, x30, [sp], #176 */
    code[n++] = 0xD65F03C0u;                                          /* ret */
    return finish_thunk((uint8_t *)code, n * 4);
}
#endif

#ifdef HAVE_PRESERVE_THUNK
static void check_preserved(PreserveThunk thunk, const Mapped *m, const char *name) {
    uint64_t out[PRESERVED_WORDS];
    memset(out, 0, sizeof(out));
    thunk(SYM(m, void (*)(void), name), out);
    int bad = 0;
    for (int i = 0; i < PRESERVED_WORDS; i++) bad += out[i] != preserved_expected(i);
    if (bad) fprintf(stderr, "  %s clobbered %d non-volatile registers\n", name, bad);
    CHECK_EQ_INT(bad, 0);
}
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
/* Whether `insn` names x18 (or w18) as a general-purpose register. */
static int uses_x18(uint32_t insn) {
    uint32_t rd = insn & 31u, rn = (insn >> 5) & 31u, ra = (insn >> 10) & 31u, rm = (insn >> 16) & 31u;
    if ((insn & 0x1C000000u) == 0x10000000u) {                      /* data processing, immediate */
        if ((insn & 0x1F000000u) == 0x10000000u || (insn & 0x1F800000u) == 0x12800000u) return rd == 18;
        return rd == 18 || rn == 18;
    }
    if ((insn & 0x0E000000u) == 0x0A000000u) {                      /* data processing, register */
        if ((insn & 0x1F000000u) == 0x1B000000u && ra == 18) return 1;
        return rd == 18 || rn == 18 || rm == 18;
    }
    if ((insn & 0x0A000000u) == 0x08000000u) {                      /* loads and stores */
        int vector = (insn >> 26) & 1u, pair = (insn & 0x38000000u) == 0x28000000u;
        int reg_offset = (insn & 0x3B200C00u) == 0x38200800u;
        if (rn == 18 || (reg_offset && rm == 18)) return 1;
        return !vector && (rd == 18 || (pair && ra == 18));
    }
    if ((insn & 0x5F20FC00u) == 0x1E200000u) {                      /* FP <-> integer conversions */
        uint32_t opcode = (insn >> 16) & 7u;
        return (opcode == 2 || opcode == 3 || opcode == 7) ? rn == 18 : rd == 18;
    }
    if ((insn & 0xFE1FFC1Fu) == 0xD61F0000u) return rn == 18;       /* br, blr, ret */
    if ((insn & 0x7E000000u) == 0x34000000u || (insn & 0x7E000000u) == 0x36000000u) return rd == 18;
    if ((insn & 0xFFD00000u) == 0xD5100000u) return rd == 18;       /* msr, mrs */
    return 0;
}

/* x18 is the platform register on Windows and Apple platforms: generated
 * code must leave it alone. */
static void check_no_x18(const Mapped *m) {
    CfImageSegment segments[CF_IMAGE_SEGMENT_COUNT];
    cf_image_get_segments(m->image, segments);
    const CfImageSegment *text = &segments[CF_IMAGE_SEGMENT_TEXT];
    int uses = 0;
    for (size_t at = 0; at + 4 <= text->size; at += 4) {
        uint32_t insn;
        memcpy(&insn, m->exec + text->offset + at, 4);
        if (uses_x18(insn)) {
            if (uses++ < 4) fprintf(stderr, "  x18 at text+0x%zx: %08x\n", at, insn);
        }
    }
    CHECK_EQ_INT(uses, 0);
    CHECK_EQ_INT(uses_x18(0xAA1203E0u) + uses_x18(0xF9400252u) + uses_x18(0xD63F0240u), 3);
}
#endif

static void test_platform_abi(void) {
    Mapped m;
    if (load(s_platform, &m) != 0) {
        CHECK(!"platform image loads");
        return;
    }
    double vmix = 0.5 + 150 + 1.5 + 2.5 + 3.5 + 4.5 + 5.25;
    long long vstraddle = 28 + 7000 + 900000 + 11;
    CHECK(SYM(&m, double (*)(int), "call_vmix")(0) == vmix);
    CHECK(SYM(&m, double (*)(int), "call_vmix")(1) == vmix);
    CHECK(SYM(&m, double (*)(double, int, ...), "img_vmix")(0.5, 5, 1, 1.5, 2, 2.5, 3, 3.5, 4, 4.5, 5, 5.25) == vmix);
    CHECK(SYM(&m, long long (*)(int), "call_vstraddle")(0) == vstraddle);
    CHECK(SYM(&m, long long (*)(int), "call_vstraddle")(1) == vstraddle);
    struct pair16 pair = { 7, 9 };
    CHECK(SYM(&m, long long (*)(int, int, int, int, int, int, int, ...), "img_vstraddle")(1, 2, 3, 4, 5, 6, 7, pair,
                                                                                         11) == vstraddle);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "aligned_plain")(), 1);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "aligned_live")(3, 4), 2);
    {
        long long s = 5, v = 5 * (5 & 15);
        long long want = (s + 1) * (s * 3) + (s ^ 5) * (s - 7) + (s * s) * (s + 11) + (s * 13) * (s ^ 17) +
                         (s + 19) * (s * 23) + (s ^ 29) * (s - 31) + (s + 37) * (s * 41) + (s ^ 43) * (s - 47) +
                         (s + 53) * (s * 59) + (s ^ 61) * (s - 67) + (s + 71) * (s * 73) + (s ^ 79) * (s - 83) + v;
        CHECK(SYM(&m, long long (*)(long long), "gp_storm")(5) == want);
    }
#if defined(__aarch64__) || defined(_M_ARM64)
    check_no_x18(&m);
#endif
    CHECK_EQ_INT(SYM(&m, int (*)(int), "aligned_alloca")(24), 2);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "aligned_va")(), 7);
    int n = 100, want = 0;
    for (int i = 0; i < n; i++) want += (signed char)i;
    CHECK_EQ_INT(SYM(&m, int (*)(int), "alloca_then_call")(n), want + 200 + 21);
    StackRun run = { &m, 0, 0 };
    Thread thread;
    CHECK(start_thread(&thread, stack_main, &run, 1u << 20) == 0);
    join_thread(thread);
    CHECK_EQ_INT(run.frame, 3);
    CHECK_EQ_INT(run.alloca_sum, 3);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "sizes")(), (int)(sizeof(long) * 100 + sizeof(wchar_t) * 10 + sizeof(void *)));
#ifdef _WIN32
    CHECK_EQ_INT(SYM(&m, int (*)(void), "long_double_size")(), 8); /* as MSVC has it, unlike MinGW */
#endif
#ifdef HAVE_PRESERVE_THUNK
    PreserveThunk thunk = make_preserve_thunk();
    *SYM(&m, long long *, "g_gp") = 41;
    check_preserved(thunk, &m, "fp_pressure");
    check_preserved(thunk, &m, "gp_pressure");
    CHECK(*SYM(&m, double *, "g_fp") > 0);
    VirtualFree((void *)thunk, 0, MEM_RELEASE);
#endif
    unload(&m);
}

/* ---- Unwinding through image code (Windows) ------------------------------------
 * A host function catches an exception, or takes a longjmp, raised by a host
 * function that image code calls, through image frames of every kind: entry
 * and call adapters, saved registers, block copies, alloca, a probed frame. */

#ifdef _WIN32
struct big3 { long long a, b, c; };

#define UNWIND_CODE 0xE0000001u

static jmp_buf s_unwind_jump;
static long long (*s_unwind_outer)(struct big3 v, int how);

static void host_raise(struct big3 v) {
    RaiseException(UNWIND_CODE + (DWORD)v.b, 0, 0, NULL);
}

static void host_jump(struct big3 v) {
    longjmp(s_unwind_jump, (int)v.b);
}

#ifdef _MSC_VER
static long long catch_raise(struct big3 v) {
    __try {
        s_unwind_outer(v, 0);
    } __except (GetExceptionCode() == UNWIND_CODE + (DWORD)v.b ? EXCEPTION_EXECUTE_HANDLER
                                                                : EXCEPTION_CONTINUE_SEARCH) {
        return 100 + v.b;
    }
    return -1;
}
#endif

static long long catch_jump(struct big3 v) {
    volatile int jumped = setjmp(s_unwind_jump);
    if (jumped) return 200 + jumped;
    s_unwind_outer(v, 1);
    return -1;
}

static uintptr_t s_chain_text_start, s_chain_text_end;

/* The number of frame records, from the caller's on, whose return address
 * is in the image: fast stack walks follow x29 from record to record. */
static int host_chain(void) {
#if defined(_MSC_VER) && defined(_M_ARM64)
    uintptr_t *record = (uintptr_t *)__getReg(29);
    int count = 0;
    for (int i = 0; i < 8 && record != NULL && ((uintptr_t)record & 15) == 0; i++) {
        int in_image = record[1] >= s_chain_text_start && record[1] < s_chain_text_end;
        if (!in_image && count) break;
        count += in_image;
        record = (uintptr_t *)record[0];
    }
    return count;
#else
    return 2;
#endif
}

static long long host_catch(int how, int n) {
    struct big3 v = { 1, n, 3 };
#ifdef _MSC_VER
    if (how == 0) return catch_raise(v);
#endif
    return catch_jump(v);
}

static const HostSymbol s_unwind_symbols[] = {
    { "host_raise", (void *)host_raise },
    { "host_jump", (void *)host_jump },
    { "host_catch", (void *)host_catch },
    { "host_chain", (void *)host_chain },
};

static void *resolve_unwind(const char *name, void *user_data) {
    for (size_t i = 0; i < sizeof(s_unwind_symbols) / sizeof(s_unwind_symbols[0]); i++)
        if (!strcmp(s_unwind_symbols[i].name, name)) return s_unwind_symbols[i].address;
    return resolve(name, user_data);
}

static const char s_unwind[] =
    "struct big3 { long long a, b, c; };\n"
    "struct blob { long long v[20]; };\n"
    "extern void host_raise(struct big3 v);\n"
    "extern void host_jump(struct big3 v);\n"
    "extern long long host_catch(int how, int n);\n"
    "extern int host_chain(void);\n"
    "__attribute__((noinline)) int chain_big(int n) {\n"
    "    volatile char big[9000];\n"
    "    char *p = __builtin_alloca(32 + n);\n"
    "    big[n] = 1; p[0] = 2;\n"
    "    return host_chain() * 100 + big[n] + p[0];\n"
    "}\n"
    "__attribute__((noinline)) int chain_mid(int n) { return chain_big(n) + 1000; }\n"
    "int chain_top(int n) { return chain_mid(n) + 1000; }\n"
    "long long g_sink, g_result;\n"
    "int g_how, g_n;\n"
    "static long long deep(struct big3 v, int how, int depth) {\n"
    "    struct blob x = {0}, y;\n"
    "    char *p = __builtin_alloca(64 + depth * 16);\n"
    "    volatile char big[9000];\n"
    "    big[depth * 100] = (char)depth;\n"
    "    long long a = v.a * 3 + depth, b = v.b ^ 7, c = a + b, d = c * a, e = d - b, f = e + c;\n"
    "    x.v[depth] = a; y = x; p[0] = 1;\n"
    "    if (depth > 0) g_sink += deep(v, how, depth - 1);\n"
    "    else if (how == 0) host_raise(v);\n"
    "    else host_jump(v);\n"
    "    return a + b + c + d + e + f + y.v[depth] + p[0] + big[depth * 100];\n"
    "}\n"
    "long long outer(struct big3 v, int how) { return deep(v, how, 3); }\n"
    "void enter(void) {\n"
    "    long long a = g_n * 3, b = a ^ 5, c = a + b, d = c * 7, e = d - a;\n"
    "    long long r = host_catch(g_how, g_n);\n"
    "    g_result = r * 1000000 + (a + b + c + d + e) % 1000;\n"
    "}\n";

static void test_unwind(void) {
    Mapped m;
    s_resolve = resolve_unwind;
    int loaded = load(s_unwind, &m);
    s_resolve = resolve;
    if (loaded != 0) {
        CHECK(!"unwind image loads");
        return;
    }
    size_t table_offset;
    CHECK(cf_image_get_function_table(m.image, &table_offset) >= 4);
    CfImageSegment segments[CF_IMAGE_SEGMENT_COUNT];
    cf_image_get_segments(m.image, segments);
    s_chain_text_start = (uintptr_t)m.exec + segments[CF_IMAGE_SEGMENT_TEXT].offset;
    s_chain_text_end = s_chain_text_start + segments[CF_IMAGE_SEGMENT_TEXT].size;
    CHECK_EQ_INT(SYM(&m, int (*)(int), "chain_top")(5), 2000 + 200 + 3);
    s_unwind_outer = SYM(&m, long long (*)(struct big3, int), "outer");
    void (*enter)(void) = SYM(&m, void (*)(void), "enter");
    int *how = SYM(&m, int *, "g_how"), *n = SYM(&m, int *, "g_n");
    long long *result = SYM(&m, long long *, "g_result");
#ifdef HAVE_PRESERVE_THUNK
    PreserveThunk thunk = make_preserve_thunk();
#endif
    for (int i = 0; i < 2; i++) {
#ifndef _MSC_VER
        if (i == 0) continue;
#endif
        for (int k = 1; k <= 3; k++) {
            *how = i;
            *n = k;
            long long a = k * 3, b = a ^ 5, c = a + b, d = c * 7, e = d - a;
            long long want = (i == 0 ? 100 + k : 200 + k) * 1000000 + (a + b + c + d + e) % 1000;
            *result = 0;
            enter();
            CHECK(*result == want);
#ifdef HAVE_PRESERVE_THUNK
            *result = 0;
            check_preserved(thunk, &m, "enter");
            CHECK(*result == want);
#endif
        }
    }
#ifdef HAVE_PRESERVE_THUNK
    VirtualFree((void *)thunk, 0, MEM_RELEASE);
#endif
    unload(&m);
}
#endif

static void test_isa(void) {
    Mapped native, baseline;
    if (load_with_flags(s_isa, 0, &native) != 0 ||
        load_with_flags(s_isa, CF_IMAGE_COMPILE_BASELINE_ISA, &baseline) != 0) {
        CHECK(!"ISA images load");
        return;
    }
    check_isa_results(&native);
    check_isa_results(&baseline);
#if defined(__x86_64__) || defined(_M_X64)
    int native_count = count_extensions(&native);
    printf("  extension instructions: %d native, %d baseline\n", native_count, count_extensions(&baseline));
    CHECK_EQ_INT(count_extensions(&baseline), 0);
    if (cpu_has_popcnt_and_sse41()) CHECK(native_count >= 6);
#endif
    unload(&native);
    unload(&baseline);
}

static void test_externs(void) {
    Mapped m;
    if (load(s_externs, &m) != 0) {
        CHECK(!"externs image loads");
        return;
    }
    CHECK(far_from_host(m.exec));
    host_value = 7;
    host_calls = 0;
    CHECK_EQ_INT(SYM(&m, int (*)(int), "use_far")(3), 20);
    CHECK_EQ_INT(host_value, 10);
    CHECK_EQ_INT(host_calls, 1);
    CHECK(SYM(&m, int *(*)(void), "addr_of_host_value")() == &host_value);
    CHECK(SYM(&m, void *(*)(void), "addr_of_host_mul")() == (void *)host_mul);
    CHECK(*SYM(&m, int **, "host_value_ptr") == &host_value);
    CHECK(*SYM(&m, void **, "mul_ptr") == (void *)host_mul);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int), "via_ptr")(6, 7), 52);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "call_sum")(), 45);
    CHECK(SYM(&m, double (*)(void), "call_dsum")() == 11.0);
    CHECK_EQ_INT(SYM(&m, long long (*)(void), "call_mixed")(), 300000 + 7000 + 25 + 100000000000LL + 4);
    char buf[64] = { 0 };
    int n = SYM(&m, int (*)(char *, unsigned long), "format")(buf, sizeof(buf));
    CHECK(strcmp(buf, "42-x-1.50-123456789012") == 0);
    CHECK_EQ_INT(n, 22);
    if (strcmp(buf, "42-x-1.50-123456789012") != 0) fprintf(stderr, "  format produced '%s'\n", buf);
    memset(buf, 0, sizeof(buf));
    n = SYM(&m, int (*)(char *, unsigned long, const char *, ...), "vformat")(buf, sizeof(buf), "%s|%d|%.1f|%s|%d|%d|%d",
                                                                            "va", 1, 2.5, "list", 3, 4, 5);
    CHECK(strcmp(buf, "va|1|2.5|list|3|4|5") == 0);
    CHECK_EQ_INT(n, 19);
    memset(buf, 0, sizeof(buf));
    n = SYM(&m, int (*)(int, int, int, int, int, int, int, int, char *, const char *, ...), "vformat_late")(
        1, 2, 3, 4, 5, 6, 7, 8, buf, "%s|%d|%s", "late", 9, "args");
    CHECK(strcmp(buf, "late|9|args") == 0);
    CHECK_EQ_INT(n, 11 + 36);
    CHECK_EQ_INT(SYM(&m, int (*)(int, int, int, int, int, int, int, int, ...), "vsum_late")(1, 2, 3, 4, 5, 6, 7, 3, 1, 2, 3), 628);
    CHECK_EQ_INT(SYM(&m, int (*)(int, ...), "vsum")(5, 1, 2, 3, 4, 5), 15);
    CHECK_EQ_INT(SYM(&m, int (*)(int, ...), "vsum")(10, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10), 55);
    CHECK(SYM(&m, double (*)(int, ...), "vdsum")(10, 0.5, 0.5, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0) == 9.0);
    CHECK_EQ_INT(SYM(&m, int (*)(void), "has_maybe")(), 0);
    unload(&m);
}

static void test_errors(void) {
    char *error = NULL;
    CfImage *image = compile("int f( { return 1; }\n", &error);
    CHECK(image == NULL);
    CHECK(error != NULL && strstr(error, "line 1") != NULL);
    if (error) printf("  syntax error: %s\n", error);
    cf_image_free_error(error);

    error = NULL;
    image = compile("int a;\nint b;\nint g(void) {\n  return undeclared_thing;\n}\n", &error);
    CHECK(image == NULL);
    CHECK(error != NULL && strstr(error, "line 4") != NULL);
    if (error) printf("  undeclared: %s\n", error);
    cf_image_free_error(error);

    error = NULL;
    image = compile("#include \"does_not_exist.h\"\nint f(void) { return 1; }\n", &error);
    CHECK(image == NULL);
    CHECK(error != NULL && strstr(error, "does_not_exist.h") != NULL);
    if (error) printf("  missing header: %s\n", error);
    cf_image_free_error(error);

    error = NULL;
    image = compile("#include <does_not_exist.h>\nint f(void) { return 1; }\n", &error);
    CHECK(image == NULL);
    CHECK(error != NULL && strstr(error, "line 1") != NULL && strstr(error, "<does_not_exist.h>") != NULL);
    printf("  missing system header: %s\n", error ? error : "ACCEPTED");
    cf_image_free_error(error);
    cf_image_free(image);

    error = NULL;
    image = compile("#include \"broken.h\"\nint f(void) { return 1; }\n", &error);
    CHECK(image == NULL);
    if (error) printf("  error in header: %s\n", error);
    cf_image_free_error(error);

    static const char *const thread_locals[] = {
        "_Thread_local int t = 3;\nint f(void) { return t; }\n",
        "extern _Thread_local int t;\nint f(void) { return t; }\n",
    };
    for (size_t i = 0; i < sizeof(thread_locals) / sizeof(thread_locals[0]); i++) {
        error = NULL;
        image = compile(thread_locals[i], &error);
        CHECK(image == NULL && error != NULL &&
              (strstr(error, "thread-local storage is not supported") || strstr(error, "_Thread_local requires")));
        if (error) printf("  thread-local: %s\n", error);
        cf_image_free_error(error);
    }

    error = NULL;
    image = compile("#error stop here\n", &error);
    CHECK(image == NULL && error != NULL && strstr(error, "stop here") != NULL);
    cf_image_free_error(error);

    error = NULL;
    image = compile("extern int missing_fn(void);\nextern int missing_data;\n"
                    "int f(void) { return missing_fn() + missing_data; }\n", &error);
    CHECK(image != NULL);
    if (image) {
        Mapped m;
        CHECK(map_image(image, &m) != 0);
        CHECK(strstr(s_last_error, "missing_") != NULL);
        printf("  unresolved: %s\n", s_last_error);
        cf_image_free(image);
    }

    error = NULL;
    CfImageOptions options = { .page_size = 1000 };
    CHECK(cf_image_compile("int x;", &options, &error) == NULL && error != NULL);
    cf_image_free_error(error);

    char *name = malloc(400);
    memset(name, 'a', 399);
    name[399] = '\0';
    char *src = malloc(1024);
    snprintf(src, 1024, "int %s(void) { return 1; }\n", name);
    error = NULL;
    image = compile(src, &error);
    if (image) {
        Mapped m;
        if (map_image(image, &m) == 0) {
            int (*f)(void) = (int (*)(void))cf_image_find_symbol(m.image, name);
            CHECK(f == NULL || f() == 1);
            printf("  400-character identifier: accepted, symbol %s\n", f ? "found" : "not found");
            unload(&m);
        } else {
            cf_image_free(image);
        }
    } else {
        printf("  400-character identifier: %s\n", error);
    }
    cf_image_free_error(error);
    free(src);
    free(name);

    CfImageDefine long_define = { "LONG_VALUE", NULL };
    char *value = malloc(300);
    memset(value, '1', 299);
    value[299] = '\0';
    long_define.value = value;
    CfImageOptions define_options = { .defines = &long_define, .define_count = 1 };
    error = NULL;
    image = cf_image_compile("int x;\n", &define_options, &error);
    CHECK(image == NULL && error != NULL);
    if (error) printf("  long define: %s\n", error);
    cf_image_free_error(error);
    free(value);
}

static void expect_error_at(const char *source, const char *where) {
    CfImageOptions options = { .include_dirs = (const char *const[]){ "" }, .include_dir_count = 1,
                               .load_header = load_header, .page_size = 16384, .source_name = "module.c" };
    char *error = NULL;
    CfImage *image = cf_image_compile(source, &options, &error);
    check(image == NULL && error != NULL && !strncmp(error, where, strlen(where)), where, __LINE__);
    printf("  %s\n", error ? error : "ACCEPTED");
    cf_image_free(image);
    cf_image_free_error(error);
}

/* ---- Declarators ---------------------------------------------------------------- */

static const char s_declarators[] =
    "static int add1(int x) { return x + 1; }\n"
    "static int add2(int x) { return x + 2; }\n"
    "static int (*table[2])(int) = { add1, add2 };\n"
    "int (* get (int i)) (int);\n"
    "int (* get (int i)) (int) { return table[i]; }\n"
    "int use_get(int i, int v) { return get(i)(v); }\n"
    "static int arr[3] = { 4, 5, 6 };\n"
    "int (* f (void))[3] { return &arr; }\n"
    "int use_f(void) { return (*f())[2]; }\n"
    "typedef int (*Fn)(int);\n"
    "static Fn pick(int i) { return table[i]; }\n"
    "Fn (* chooser (int k)) (int) { (void)k; return pick; }\n"
    "int use_chooser(int v) { return chooser(0)(1)(v); }\n"
    "int (* (* chooser2 (int k)) (int)) (int) { (void)k; return pick; }\n"
    "int use_chooser2(int v) { return chooser2(0)(0)(v); }\n"
    "int (* (* grid[2]) (int)) (int) = { pick, pick };\n"
    "int ((paren)) = 4;\n"
    "int (* ((paren_fn) (int i))) (int) { return table[i]; }\n"
    "int use_paren(int v) { int ((z)) = paren; return paren_fn(0)(v) + z; }\n"
    "int use_grid(int v) { return grid[1](1)(v); }\n"
    "void (* signal (int sig, void (* handler) (int))) (int);\n"
    "static void (* s_handler) (int);\n"
    "static int s_seen;\n"
    "static void h1(int s) { s_seen = s; }\n"
    "void (* my_signal (int sig, void (* handler) (int))) (int) { void (*old)(int) = s_handler; s_handler = handler; (void)sig; return old; }\n"
    "int use_signal(void) { my_signal(1, h1); void (*old)(int) = my_signal(2, 0); old(7); return s_seen; }\n"
    "int take(int (* (* p) (int)) (int), int v) { return p(1)(v); }\n"
    "int use_take(int v) { return take(pick, v); }\n"
    "int take_fn(int (* p (int)) (int), int v) { return p(0)(v); }\n"
    "int use_take_fn(int v) { return take_fn(pick, v); }\n"
    "int local_decl(int v) { int (* get (int i)) (int); return get(1)(v); }\n"
    "int cast_name(int v) { void *p = (void *)pick; return ((int (*(*)(int))(int))p)(0)(v); }\n"
    "int sizes(void) { return (int)(sizeof(int (*(*)(int))(int)) + sizeof(int (*)[3])); }\n";

static void expect_declarator_error(const char *source, const char *message) {
    char *error = NULL;
    CfImage *image = compile(source, &error);
    check(image == NULL && error != NULL && strstr(error, message) != NULL, message, __LINE__);
    printf("  %s\n", error ? error : "ACCEPTED");
    cf_image_free(image);
    cf_image_free_error(error);
}

static void test_declarators(void) {
    Mapped m;
    if (load(s_declarators, &m) != 0) {
        CHECK(!"declarator image loads");
    } else {
        CHECK_EQ_INT(SYM(&m, int (*)(int, int), "use_get")(1, 40), 42);
        CHECK_EQ_INT(SYM(&m, int (*)(void), "use_f")(), 6);
        CHECK_EQ_INT(SYM(&m, int (*)(int), "use_chooser")(10), 12);
        CHECK_EQ_INT(SYM(&m, int (*)(int), "use_chooser2")(10), 11);
        CHECK_EQ_INT(SYM(&m, int (*)(int), "use_grid")(10), 12);
        CHECK_EQ_INT(SYM(&m, int (*)(void), "use_signal")(), 7);
        CHECK_EQ_INT(SYM(&m, int (*)(int), "use_take")(10), 12);
        CHECK_EQ_INT(SYM(&m, int (*)(int), "use_take_fn")(10), 11);
        CHECK_EQ_INT(SYM(&m, int (*)(int), "local_decl")(10), 12);
        CHECK_EQ_INT(SYM(&m, int (*)(int), "cast_name")(10), 11);
        CHECK_EQ_INT(SYM(&m, int (*)(void), "sizes")(), 2 * (int)sizeof(void *));
        CHECK_EQ_INT(SYM(&m, int (*)(int), "use_paren")(10), 15);
        int (*(*get)(int))(int) = SYM(&m, int (*(*)(int))(int), "get");
        CHECK_EQ_INT(get(0)(1), 2);
        unload(&m);
    }
    expect_declarator_error("int (*f(void))(int)[3];", "function cannot return an array");
    expect_declarator_error("int (*a[2](void));", "array of functions");
    expect_declarator_error("int (*f[2])[3](int);", "array of functions");
    expect_declarator_error("int (*f(void))(void)(int);", "function cannot return a function");
    expect_declarator_error("int (*(*f)(void);", "expected ')'");
    expect_declarator_error("struct S { int (*f(void))(int); };", "field declared as a function");
    expect_declarator_error("int a, (*g(int))(int);", "declaration of its own");
    expect_declarator_error("int f(void) { int (*q(void))(int) = 0; return 0; }", "a function cannot be initialized");
    expect_declarator_error("typedef int F(int);\nint f(void) { F g = 0; return 0; }", "a function cannot be initialized");
}

/* ---- MSVC declaration syntax ---------------------------------------------------- */

static const char s_msvc[] =
    "__declspec(dllimport) int host_value;\n"
    "int __declspec(dllimport) host_mul(int a, int b);\n"
    "__declspec(dllimport) extern int host_sum(int n, ...);\n"
    "__declspec(dllexport) int ds_one(void) { return 1; }\n"
    "int __declspec(dllexport) ds_two(void) { return 2; }\n"
    "__declspec(dllexport) __declspec(noinline) static int ds_triple(int x) { return x * 3; }\n"
    "__declspec(noinline nothrow) int ds_three(void) { return ds_triple(1); }\n"
    "__declspec(dllexport, noinline) int ds_four(void) { return 4; }\n"
    "__declspec(deprecated(\"old\")) __declspec(selectany) int ds_data = 5;\n"
    "__declspec(noreturn) void ds_abort(void);\n"
    "__declspec(restrict) void *ds_alloc(void);\n"
    "__declspec(noalias) int ds_five(void) { return 5; }\n"
    "__attribute__((dllimport)) int host_value;\n"
    "__attribute__((dllexport)) int ds_six(void) { return 6; }\n"
    "__declspec(align(16)) static char ds_c1, ds_c2;\n"
    "static char __declspec(align(16)) ds_c3;\n"
    "struct __declspec(align(16)) DsTagged { char c; };\n"
    "typedef struct __declspec(align(8)) { char c; } DsTypedef;\n"
    "__declspec(align(16)) struct DsLeading { char c; };\n"
    "int ds_alignment(void) {\n"
    "  __declspec(align(16)) char local = 1;\n"
    "  return (int)((unsigned long long)&ds_c2 % 16 + (unsigned long long)&ds_c3 % 16 +\n"
    "               (unsigned long long)&local % 16 + _Alignof(struct DsTagged) +\n"
    "               _Alignof(DsTypedef) * 100 + _Alignof(struct DsLeading) * 1000) + local - 1;\n"
    "}\n"
    "int ds_imports(int v) { return host_mul(v, host_value) + host_sum(2, 30, 40); }\n"
    "#ifdef _WIN32\n"
    "typedef void (__cdecl * DsFn)(void);\n"
    "typedef unsigned __int64 DsU64;\n"
    "int __stdcall ds_inc(int x) { return x + 1; }\n"
    "int (__stdcall * ds_cb)(int) = ds_inc;\n"
    "static __forceinline int ds_twice(int x) { return x * 2; }\n"
    "__inline int _stdcall ds_four_again(void) { return 4; }\n"
    "int __fastcall ds_keywords(void) {\n"
    "  __int8 a = -1; __int16 b = 2; __int32 c = 3; DsU64 d = ~0ull;\n"
    "  int * __ptr64 p = &c; int __unaligned * q = &c; __w64 int w = 1;\n"
    "  int (__vectorcall * f)(int) = ds_inc; int (_cdecl * g)(int) = ds_inc;\n"
    "  int (__thiscall * h)(int) = ds_inc; int (__clrcall * i)(int) = ds_inc;\n"
    "  DsFn none = 0; (void)none;\n"
    "  if (sizeof(a) + sizeof(b) + sizeof(c) + sizeof(d) != 15 || a >= 0 || d >> 63 != 1) return -1;\n"
    "  return ds_cb(*p) + ds_twice(*q) + f(0) + g(0) + h(0) + i(0) + w + ds_four_again() + b;\n"
    "}\n"
    "#endif\n";

static void test_msvc(void) {
    Mapped m;
    if (load(s_msvc, &m) != 0) {
        CHECK(!"msvc image loads");
    } else {
        host_value = 7;
        CHECK_EQ_INT(SYM(&m, int (*)(int), "ds_imports")(3), 21 + 70);
        CHECK_EQ_INT(SYM(&m, int (*)(void), "ds_one")() + SYM(&m, int (*)(void), "ds_two")() +
                     SYM(&m, int (*)(void), "ds_three")() + SYM(&m, int (*)(void), "ds_four")() +
                     SYM(&m, int (*)(void), "ds_five")() + SYM(&m, int (*)(void), "ds_six")(), 21);
        CHECK_EQ_INT(*SYM(&m, int *, "ds_data"), 5);
        CHECK_EQ_INT(SYM(&m, int (*)(void), "ds_alignment")(), 16 + 800 + 16000);
        CHECK(cf_image_find_symbol(m.image, "host_value") == NULL);
#ifdef _WIN32
        CHECK_EQ_INT(SYM(&m, int (*)(void), "ds_keywords")(), 4 + 6 + 4 + 1 + 4 + 2);
#endif
        unload(&m);
    }
    expect_declarator_error("__declspec(thread) int t;", "unsupported __declspec attribute 'thread'");
    expect_declarator_error("__declspec(naked) void f(void) {}", "unsupported __declspec attribute 'naked'");
    expect_declarator_error("int * __declspec(align(8)) p;", "__declspec(align) is not allowed here");
    expect_declarator_error("__declspec(align(3)) int x;", "alignment must be a power of two");
    expect_declarator_error("__declspec(dllexport int f(void);", "unsupported __declspec attribute 'int'");
}

static void test_source_name(void) {
    expect_error_at("#include \"three.h\"\n#include <stdio.h>\nint ok(void) { return ONE; }\n"
                    "int bad(void) { return undeclared_thing; }\n",
                    "module.c:4: ");
    expect_error_at("#include <stdio.h>\n#include <string.h>\n\n#include \"sub/bad_line2.h\"\nint ok(void);\n",
                    "sub/bad_line2.h:2: ");
    expect_error_at("#include \"three.h\"\n#include \"sub/bad_pp.h\"\n", "sub/bad_pp.h:3: ");
    expect_error_at("#include \"three.h\"\n\n#if TWO +\n#endif\n", "module.c:3: ");
    expect_error_at("#include \"sub/bad_line2.h\"\n", "sub/bad_line2.h:2: ");
    expect_error_at("int a;\n#include \"three.h\"\nint b = three(;\n", "module.c:3: ");
    expect_error_at("#include \"three.h\"\nint f(void) {\n  return 1;\n}\nint g(void) {\n  int x = ;\n}\n",
                    "module.c:6: ");
    /* Errors found at the end of input: the line of the last token. */
    expect_error_at("void foo (int a", "module.c:1: ");
    expect_error_at("void foo (int a\n", "module.c:1: ");
    expect_error_at("int x = 1;\nvoid foo (int a", "module.c:2: ");
    expect_error_at("int x = 1;\nvoid foo (int a\n\n\n", "module.c:2: ");
    expect_error_at("int x = 1 +", "module.c:1: ");
    expect_error_at("int x = 1 +\n", "module.c:1: ");
    expect_error_at("int f(void) {\n  return 1;\n", "module.c:2: ");
    expect_error_at("int y;\n#include \"sub/bad_end.h\"\n\n", "sub/bad_end.h:2: ");
}

static void test_limits(void) {
    /* Many functions: past the static function table. */
    size_t cap = 10000 * 48;
    char *src = malloc(cap), *p = src;
    for (int i = 0; i < 9000; i++) p += sprintf(p, "int f%d(void) { return %d; }\n", i, i);
    char *error = NULL;
    CfImage *image = compile(src, &error);
    printf("  9000 functions: %s\n", image ? "accepted" : error);
    if (image) {
        Mapped m;
        if (map_image(image, &m) == 0) {
            CHECK_EQ_INT(SYM(&m, int (*)(void), "f8999")(), 8999);
            unload(&m);
        } else {
            cf_image_free(image);
        }
    }
    cf_image_free_error(error);
    free(src);

    /* A large source: 8 MB of comments and one function. */
    cap = 8u << 20;
    src = malloc(cap + 64);
    for (size_t i = 0; i < cap; i += 64)
        memcpy(src + i, "/* padding padding padding padding padding padding padding.. */\n", 64);
    strcpy(src + cap, "int big(void) { return 9; }\n");
    error = NULL;
    image = compile(src, &error);
    printf("  8 MB source: %s\n", image ? "accepted" : error);
    if (image) {
        Mapped m;
        if (map_image(image, &m) == 0) {
            CHECK_EQ_INT(SYM(&m, int (*)(void), "big")(), 9);
            unload(&m);
        } else {
            cf_image_free(image);
        }
    }
    cf_image_free_error(error);
    free(src);

    error = NULL;
    image = compile("#include \"self.h\"\n", &error);
    CHECK(image == NULL);
    printf("  recursive include: %s\n", error ? error : "ACCEPTED");
    cf_image_free_error(error);
}

/* Source text with one construct nested `depth` times. */
typedef struct {
    char *text;
    size_t len, cap;
} Source;

static void put(Source *src, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(src->text + src->len, src->cap - src->len, fmt, ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < src->cap - src->len) {
            src->len += (size_t)n;
            return;
        }
        src->cap = src->cap ? 2 * src->cap : 65536;
        src->text = realloc(src->text, src->cap);
    }
}

static void repeat(Source *src, int depth, const char *text) {
    for (int i = 0; i < depth; i++) put(src, "%s", text);
}

static void nest(Source *src, int depth, const char *open, const char *inner, const char *close) {
    repeat(src, depth, open);
    put(src, "%s", inner);
    repeat(src, depth, close);
}

/* One per recursive cycle of the compiler that the stack check guards. */
enum NestFamily {
    NEST_PARENS, NEST_UNARY, NEST_CASTS, NEST_TERNARY, NEST_ASSIGN, NEST_CALLS, NEST_SIZEOF, NEST_CONDITION,
    NEST_BLOCKS, NEST_IFS, NEST_STMT_EXPR, NEST_CONST_EXPR, NEST_STATIC_ADDRESS, NEST_LOCAL_INIT, NEST_GLOBAL_INIT,
    NEST_STRUCTS, NEST_FN_POINTERS, NEST_MACROS, NEST_PP_IF, NEST_LONG_EXPR, NEST_COUNT
};

static const char *const s_nest_names[NEST_COUNT] = {
    "parentheses", "unary operators", "casts", "conditional operators", "assignments", "calls", "sizeof",
    "&& and || conditions", "blocks", "if statements", "statement expressions", "constant expressions",
    "static initializer addresses", "local initializers", "global initializers", "struct definitions",
    "function pointer parameters", "macro expansions", "#if expressions", "a long expression",
};

static char *nested_source(enum NestFamily family, int depth) {
    Source src = { 0 };
    put(&src, "int g (int a) { return a; }\n");
    switch (family) {
    case NEST_PARENS:
        put(&src, "int f (int x) { return "); nest(&src, depth, "(", "x", ")"); put(&src, "; }\n"); break;
    case NEST_UNARY:
        put(&src, "int f (int x) { return "); nest(&src, depth, "- ", "x", ""); put(&src, "; }\n"); break;
    case NEST_CASTS:
        put(&src, "int f (int x) { return "); nest(&src, depth, "(int) ", "x", ""); put(&src, "; }\n"); break;
    case NEST_TERNARY:
        put(&src, "int f (int x) { return "); nest(&src, depth, "x ? x : ", "0", ""); put(&src, "; }\n"); break;
    case NEST_ASSIGN:
        put(&src, "int f (int x) { int y; return "); nest(&src, depth, "y = ", "x", ""); put(&src, "; }\n"); break;
    case NEST_CALLS:
        put(&src, "int f (int x) { return "); nest(&src, depth, "g (", "x", ")"); put(&src, "; }\n"); break;
    case NEST_SIZEOF:
        put(&src, "int f (int x) { return "); nest(&src, depth, "sizeof (", "x", ")"); put(&src, "; }\n"); break;
    case NEST_CONDITION:
        put(&src, "int f (int x) { if ("); nest(&src, depth, "(", "x && x", ")"); put(&src, ") x++; return x; }\n");
        break;
    case NEST_BLOCKS:
        put(&src, "int f (int x) { "); nest(&src, depth, "{ ", "x++;", " }"); put(&src, " return x; }\n"); break;
    case NEST_IFS:
        put(&src, "int f (int x) { "); nest(&src, depth, "if (x) ", "x++;", ""); put(&src, " return x; }\n"); break;
    case NEST_STMT_EXPR:
        put(&src, "int f (int x) { return "); nest(&src, depth, "({ ", "x;", " });"); put(&src, " }\n"); break;
    case NEST_CONST_EXPR:
        put(&src, "int a["); nest(&src, depth, "(+ ", "1", ")"); put(&src, "];\nint f (int x) { return x; }\n"); break;
    case NEST_STATIC_ADDRESS:
        put(&src, "int v;\nint *p = "); nest(&src, depth, "(", "&v", ")"); put(&src, ";\nint f (int x) { return x; }\n");
        break;
    case NEST_LOCAL_INIT:
    case NEST_GLOBAL_INIT:
        if (depth > 4000) depth = 4000;   /* the typedef limit */
        put(&src, "typedef int A0[1];\n");
        for (int i = 1; i <= depth; i++) put(&src, "typedef A%d A%d[1];\n", i - 1, i);
        if (family == NEST_GLOBAL_INIT) {
            put(&src, "A%d a = ", depth); nest(&src, depth + 1, "{", "1", "}");
            put(&src, ";\nint f (int x) { return x; }\n");
        } else {
            put(&src, "int f (int x) { A%d a = ", depth); nest(&src, depth + 1, "{", "x", "}");
            put(&src, "; return x; }\n");
        }
        break;
    case NEST_STRUCTS:
        for (int i = 0; i < depth; i++) put(&src, "struct S%d { int v; ", i);
        for (int i = depth - 1; i >= 0; i--) put(&src, "} m%d; ", i);
        put(&src, "\nint f (int x) { return x; }\n");
        break;
    case NEST_FN_POINTERS:
        put(&src, "void h ("); nest(&src, depth, "void (*) (", "int", ")"); put(&src, ");\nint f (int x) { return x; }\n");
        break;
    case NEST_MACROS:
        put(&src, "#define M0(x) (x)\n");
        for (int i = 1; i < depth; i++) put(&src, "#define M%d(x) M%d(x)\n", i, i - 1);
        put(&src, "int f (int x) { return M%d(x); }\n", depth - 1);
        break;
    case NEST_PP_IF:
        put(&src, "#if "); nest(&src, depth, "(", "1", ")"); put(&src, "\nint f (int x) { return x; }\n#endif\n"); break;
    case NEST_LONG_EXPR:
        put(&src, "int f (int x) { return x"); repeat(&src, depth < 10000 ? depth * 4 : 10000, " + x * 3"); put(&src, "; }\n"); break;
    case NEST_COUNT:
        break;
    }
    return src.text;
}

typedef struct {
    int depth;
    int failures;
} NestRun;

/* The compile gets exactly the stack left on a thread whose stack ends in a
 * guard page: an unchecked recursion faults instead of passing unnoticed. */
static void *nest_main(void *arg) {
    NestRun *run = arg;
    char marker;
    for (int family = 0; family < NEST_COUNT; family++) {
        char *src = nested_source((enum NestFamily)family, run->depth);
        char *error = NULL;
        CfImageOptions options = { .stack_size = (size_t)((uintptr_t)&marker - s_nest_stack_low) };
        CfImage *image = cf_image_compile(src, &options, &error);
        int deep = run->depth > 1000;
        if (deep) {
            printf("  %d nested %s: %s\n", run->depth, s_nest_names[family], image ? "accepted" : error);
            if (!image && (!error || (!strstr(error, "nests too deeply") && !strstr(error, "too deep"))))
                run->failures++;
        } else if (!image) {
            printf("  %d nested %s rejected: %s\n", run->depth, s_nest_names[family], error);
            run->failures++;
        }
        cf_image_free(image);
        cf_image_free_error(error);
        free(src);
    }
    return NULL;
}

#ifdef _WIN32
/* A Windows thread stack ends in guard pages too; the compile gets what lies
 * above them. */
static void *nest_thread(void *arg) {
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    s_nest_stack_low = (uintptr_t)low + 4 * page_size();
    return nest_main(arg);
}

static void run_nesting(int depth, size_t stack_size) {
    NestRun run = { depth, 0 };
    Thread thread;
    CHECK(start_thread(&thread, nest_thread, &run, stack_size) == 0);
    join_thread(thread);
    CHECK_EQ_INT(run.failures, 0);
}
#else
static void run_nesting(int depth, size_t stack_size) {
    size_t page = page_size();
    uint8_t *stack = mmap(NULL, stack_size + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(stack != MAP_FAILED);
    if (stack == MAP_FAILED) return;
    CHECK(mprotect(stack, page, PROT_NONE) == 0);
    s_nest_stack_low = (uintptr_t)stack + page;
    NestRun run = { depth, 0 };
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, stack + page, stack_size);
    pthread_t thread;
    CHECK(pthread_create(&thread, &attr, nest_main, &run) == 0);
    pthread_join(thread, NULL);
    pthread_attr_destroy(&attr);
    munmap(stack, stack_size + page);
    CHECK_EQ_INT(run.failures, 0);
}
#endif

/* Nesting the stack allows compiles; nesting past it fails cleanly. */
static void test_deep_nesting(void) {
    run_nesting(32, 1024 * 1024);
    run_nesting(20000, 1024 * 1024);
    run_nesting(8, 256 * 1024);
    run_nesting(20000, 256 * 1024);

    char *error = NULL;
    CfImageOptions options = { .stack_size = 64 * 1024 };
    CHECK(cf_image_compile("int f (void) { return 0; }\n", &options, &error) == NULL);
    CHECK(error && strstr(error, "stack size too small"));
    cf_image_free_error(error);
}

static void test_two_images(void) {
    static const CfImageDefine one = { "SHARED_INIT", "1" }, two = { "SHARED_INIT", "2" };
    CfImageOptions options = { .define_count = 1, .page_size = 16384 };
    char *error = NULL;
    options.defines = &one;
    CfImage *a = cf_image_compile(s_shared, &options, &error);
    options.defines = &two;
    CfImage *b = cf_image_compile(s_shared, &options, &error);
    CHECK(a && b);
    Mapped ma, mb;
    if (!a || !b || map_image(a, &ma) != 0 || map_image(b, &mb) != 0) {
        CHECK(!"two images map");
        return;
    }
    int (*get_a)(void) = SYM(&ma, int (*)(void), "get"), (*get_b)(void) = SYM(&mb, int (*)(void), "get");
    void (*set_a)(int) = SYM(&ma, void (*)(int), "set");
    CHECK_EQ_INT(get_a(), 1);
    CHECK_EQ_INT(get_b(), 2);
    set_a(10);
    CHECK_EQ_INT(get_a(), 10);
    CHECK_EQ_INT(get_b(), 2);
    CHECK(SYM(&ma, int *, "shared") != SYM(&mb, int *, "shared"));
    Mapped mc;
    if (load(s_basic, &mc) == 0) unload(&mc);
    CHECK_EQ_INT(get_a(), 10);
    CHECK_EQ_INT(get_b(), 2);
    unload(&ma);
    unload(&mb);
}

/* cf_image_compile() needs the embedder to serialize it; everything else on
 * distinct images runs concurrently. */
static Lock s_compile_lock = LOCK_INIT;

typedef struct {
    int id;
    int ok;
} Worker;

static void *worker_main(void *arg) {
    Worker *w = arg;
    char src[256];
    snprintf(src, sizeof(src), "int shared = %d;\nint get(void) { return shared * %d; }\n", w->id, w->id + 1);
    w->ok = 1;
    for (int round = 0; round < 20; round++) {
        char *error = NULL;
        lock(&s_compile_lock);
        CfImage *image = compile(src, &error);
        unlock(&s_compile_lock);
        if (!image) {
            cf_image_free_error(error);
            w->ok = 0;
            return NULL;
        }
        Mapped m;
        if (map_image(image, &m) != 0) {
            w->ok = 0;
            cf_image_free(image);
            return NULL;
        }
        if (SYM(&m, int (*)(void), "get")() != w->id * (w->id + 1)) w->ok = 0;
        unload(&m);
    }
    return NULL;
}

static size_t s_thread_stack = 1u << 20;

static void test_threads(void) {
    Thread threads[4];
    Worker workers[4];
    for (int i = 0; i < 4; i++) {
        workers[i] = (Worker){ i + 3, 0 };
        CHECK(start_thread(&threads[i], worker_main, &workers[i], s_thread_stack) == 0);
    }
    for (int i = 0; i < 4; i++) {
        join_thread(threads[i]);
        CHECK(workers[i].ok);
    }
}

#ifdef _WIN32
static long max_rss_kb(void) {
    PROCESS_MEMORY_COUNTERS counters;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) return -1;
    return (long)(counters.PeakWorkingSetSize / 1024);
}

static long rss_kb(void) {
    PROCESS_MEMORY_COUNTERS counters;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) return -1;
    return (long)(counters.WorkingSetSize / 1024);
}
#else
static long max_rss_kb(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return ru.ru_maxrss / 1024;
#else
    return ru.ru_maxrss;
#endif
}

static long rss_kb(void) {
#ifdef __APPLE__
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return -1;
    return (long)(info.resident_size / 1024);
#else
    long pages = 0, resident = -1;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    if (fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = -1;
    fclose(f);
    return resident < 0 ? -1 : resident * (sysconf(_SC_PAGESIZE) / 1024);
#endif
}
#endif

/* Memory the compiler freed but the allocator keeps cached is not the
 * compiler's to account for. */
static void trim_allocator(void) {
#if defined(_WIN32)
    _heapmin();
#elif defined(__APPLE__)
    malloc_zone_pressure_relief(NULL, 0);
#elif defined(__GLIBC__)
    malloc_trim(0);
#endif
}

/* One function big enough to reach far into every per-node and per-label
 * table: what the compile touched must not stay resident afterwards. */
static char *big_function_source(int statements) {
    size_t size = 64 + (size_t)statements * 64;
    char *source = malloc(size), *p = source;
    p += sprintf(p, "int churn (int x)\n{\n");
    for (int i = 0; i < statements; i++)
        p += sprintf(p, "  if (x & %d) x = (x ^ (x >> 3)) + %d;\n", (i * 7) % 255 + 1, i);
    sprintf(p, "  return x;\n}\n");
    return source;
}

static int churn_reference(int x, int statements) {
    for (int i = 0; i < statements; i++)
        if (x & ((i * 7) % 255 + 1)) x = (int)(((unsigned)x ^ (unsigned)(x >> 3)) + (unsigned)i);
    return x;
}

static void test_memory(void) {
    enum { STATEMENTS = 4500 };
    char *source = big_function_source(STATEMENTS);
    trim_allocator();
    long before = rss_kb(), peak_before = max_rss_kb();
    Mapped m;
    if (load(source, &m) != 0) {
        CHECK(!"big function compiles");
        free(source);
        return;
    }
    trim_allocator();
    long after = rss_kb(), peak_after = max_rss_kb();
    CHECK_EQ_INT(SYM(&m, int (*)(int), "churn")(12345), churn_reference(12345, STATEMENTS));
    unload(&m);
    free(source);
    printf("  RSS around a %d-statement compile: %ld KB -> %ld KB (max RSS %ld KB -> %ld KB)\n",
           STATEMENTS, before, after, peak_before, peak_after);
    CHECK(before > 0 && after > 0);
    CHECK(after - before < 2048);
}

static void test_loop(void) {
    long before = 0;
    for (int i = 0; i < 300; i++) {
        if (i == 60) before = max_rss_kb();
        Mapped m;
        if (load(i % 3 == 0 ? s_tables : i % 3 == 1 ? s_externs : s_basic, &m) != 0) {
            CHECK(!"loop image loads");
            return;
        }
        if (i % 3 == 0) CHECK_EQ_INT(SYM(&m, int (*)(int), "classify")(5), 66);
        if (i % 3 == 2) CHECK_EQ_INT(SYM(&m, int (*)(void), "bump")(), 1015);
        unload(&m);
        char *error = NULL;
        CHECK(compile("int broken( {\n", &error) == NULL);
        cf_image_free_error(error);
    }
    long after = max_rss_kb();
    printf("  max RSS after warm-up: %ld KB -> %ld KB\n", before, after);
    CHECK(after - before < 8192);
}

int main(int argc, char **argv) {
    start_watchdog(100);
    if (argc > 1 && (strchr(argv[1], '/') || strchr(argv[1], '\\'))) {
        s_shared_dir = argv[1];
        argc--;
        argv++;
    }
    if (argc > 2 && !strcmp(argv[1], "threads")) {
        s_thread_stack = (size_t)strtoul(argv[2], NULL, 0);
        test_threads();
        printf("%d checks, %d failures\n", s_checks, s_failures);
        return s_failures ? 1 : 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("basic\n");
    test_basic();
    printf("symbols\n");
    test_symbols();
    printf("tables\n");
    test_tables();
    printf("externs\n");
    test_externs();
    printf("shapes\n");
    test_shapes();
    printf("narrow\n");
    test_narrow();
    printf("stacked\n");
    test_stacked();
    printf("types\n");
    test_types();
    printf("wide\n");
    test_wide();
    printf("long double\n");
    test_long_double();
    printf("conversions\n");
    test_conversions();
    printf("implicit imports\n");
    test_implicit_imports();
    printf("atomics\n");
    test_atomics();
    printf("ptrauth\n");
    test_ptrauth();
    printf("code pointers\n");
    test_code_pointers();
    printf("platform ABI\n");
    test_platform_abi();
#ifdef _WIN32
    printf("unwind\n");
    test_unwind();
#endif
    printf("isa\n");
    test_isa();
    printf("errors\n");
    test_errors();
    printf("declarators\n");
    test_declarators();
    printf("msvc\n");
    test_msvc();
    printf("source name\n");
    test_source_name();
    printf("limits\n");
    test_limits();
    printf("deep nesting\n");
    test_deep_nesting();
    printf("two images\n");
    test_two_images();
    printf("threads\n");
    test_threads();
    printf("loop\n");
    test_memory();
    test_loop();
    printf("%d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
