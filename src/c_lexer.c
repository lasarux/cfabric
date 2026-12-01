/* ============================================================================
 * CFabric — Zero-Malloc C99 Preprocessor & Lexer
 * Handles:
 *   - Line and block comments, line continuations
 *   - #define (object-like macros), #undef, #ifdef/#ifndef/#if/#else/#endif
 *   - #include "local.h" and virtualized <stdint.h>/<math.h>/<stdio.h>/...
 *   - Full C99 tokenization into g_cf.tokens[MAX_TOKENS] with line tracking
 * ============================================================================ */
#include "cfabric_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#define MAX_MACRO_PARAMS 16
#define MAX_MACRO_ARG_LEN 255
#define PP_TEXT_CAP 4096
#define MAX_MACRO_EXP_DEPTH 12

typedef struct {
    char    text[31];
    uint8_t len;
} MacroParam;

typedef struct {
    char     name[63];
    uint8_t  name_len;
    uint32_t body_off;  /* into s_macro_pool */
    uint32_t body_len;
    MacroParam params[MAX_MACRO_PARAMS];
    int8_t   num_params; /* -1 = object-like, 0..16 = function-like */
} MacroDef;

/* Macro bodies live in one pool instead of a fixed 512-byte slot each: real
 * headers carry multi-line string tables (Doom's E3TEXT is ~650 bytes) and a
 * truncated body is a silent miscompile, not an error. */
#define MACRO_POOL_SIZE (512 * 1024)
static char     s_macro_pool[MACRO_POOL_SIZE];
static uint32_t s_macro_pool_used;
static MacroDef s_macros[MAX_MACROS];
static uint32_t s_macro_count;

/* Open hash index over s_macros.  `find_macro` is called for every identifier
 * in the source, so a linear scan is O(identifiers x macros): with Doom's ~1000
 * headers macros that was most of the compile time.  Chains are index+1 (0 =
 * empty) so the tables stay zero-initialised. */
#define MACRO_HASH_SIZE 4096u
static int32_t s_macro_head[MACRO_HASH_SIZE];
static int32_t s_macro_next[MAX_MACROS];

static uint32_t macro_bucket(CfStr name) {
    return cf_str_hash(name) & (MACRO_HASH_SIZE - 1u);
}

static uint32_t macro_def_bucket(const MacroDef *m) {
    return macro_bucket(cf_str(m->name, m->name_len));
}

static void macro_index_insert(uint32_t idx) {
    uint32_t b = macro_def_bucket(&s_macros[idx]);
    s_macro_next[idx] = s_macro_head[b];
    s_macro_head[b] = (int32_t)idx + 1;
}
static uint32_t s_pp_out_pos;
static uint8_t  s_vhdr_seen[24]; /* prevent duplicate virtual header injection */

/* ---- pp_buf line -> original source line ----------------------------------
 * The preprocessor inlines #include bodies and virtual <stdio.h>-style headers
 * straight into pp_buf, so counting newlines in pp_buf -- which is all the
 * tokenizer did -- drifts from the real source line by the length of everything
 * inlined ahead of it: an error on line 2 of a file that includes <stdio.h>
 * reported "line 31", and one after a 40-line local header reported "line 43".
 *
 * The mapping is piecewise slope-1 (inside one file both counters advance
 * together) with jumps only at include boundaries and directives that swallow
 * source lines without emitting matching newlines.  So a checkpoint is recorded
 * whenever `src_line - pp_line` changes, and the tokenizer -- which walks
 * pp_buf strictly forward -- advances an index through them in O(1).
 * If the table fills we stop recording and diagnostics fall back to the old
 * pp-relative number rather than truncating the map. */
#define LINE_MAP_MAX 65536
static struct { uint32_t pp_line; int32_t delta; } s_line_map[LINE_MAP_MAX];
static uint32_t s_line_map_n;
static uint32_t s_pp_line;   /* newlines written into pp_buf so far */

/* Temporary static include file buffers (12 * 256KB = 3MB) */
#define MAX_INC_DEPTH 12
#define INC_BUF_SIZE  262144
static char s_inc_bufs[MAX_INC_DEPTH][INC_BUF_SIZE];

/* ---- Included-file text cache ---------------------------------------------
 * Doom's 82 translation units include the same ~40 headers, so a link run reads
 * the same small file 3,608 times: 37 ms of the 80 ms lex phase, all of it
 * open()/read()/close().  The text is kept and revalidated against (mtime, size)
 * from stat(), so editing a header between compiles is still picked up even in a
 * long-lived process.  There is no eviction: once the arena is full, further
 * files are just read the old way -- slower, never wrong. */
#define INC_CACHE_FILES 192
#define INC_CACHE_ARENA (2u * 1024u * 1024u)
#define INC_PATH_CAP 512

typedef struct {
    char     path[INC_PATH_CAP];
    int64_t  mtime_ns;
    int64_t  size;
    uint32_t off;
} IncCacheFile;

static IncCacheFile s_inc_cache[INC_CACHE_FILES];
static uint32_t     s_inc_cache_count;
static char         s_inc_cache_arena[INC_CACHE_ARENA];
static uint32_t     s_inc_cache_used;

static int64_t inc_mtime_ns(const struct stat *st) {
#if defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000 + st->st_mtimespec.tv_nsec;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
#endif
}

static void pp_emit_char(char c) {
    if (s_pp_out_pos + 1 >= SRC_BUF_SIZE) {
        cf_die(0, "preprocessed source exceeds %d bytes", SRC_BUF_SIZE);
    }
    g_cf.pp_buf[s_pp_out_pos++] = c;
    if (c == '\n') s_pp_line++;
}

static void pp_emit_str(const char *s) {
    while (*s) {
        pp_emit_char(*s++);
    }
}

static int find_macro(CfStr name) {
    if (!name.len || name.len > sizeof(s_macros[0].name)) return -1;
    for (int32_t e = s_macro_head[macro_bucket(name)]; e; e = s_macro_next[e - 1]) {
        const MacroDef *m = &s_macros[e - 1];
        if (cf_str_eq(cf_str(m->name, m->name_len), name)) return e - 1;
    }
    return -1;
}

static void define_macro(CfStr name, CfStr body, const CfStr *params, int nparams) {
    if (!name.len) return;
    if (name.len > sizeof(s_macros[0].name))
        cf_die(0, "macro name too long (%zu bytes, max %zu)", name.len, sizeof(s_macros[0].name));
    int idx = find_macro(name);
    if (idx < 0) {
        if (s_macro_count >= MAX_MACROS) {
            cf_die(0, "too many #define macros (max %d)", MAX_MACROS);
        }
        idx = (int)s_macro_count++;
        memcpy(s_macros[idx].name, name.ptr, name.len);
        s_macros[idx].name_len = (uint8_t)name.len;
        macro_index_insert((uint32_t)idx);
    }
    if (body.len > MACRO_POOL_SIZE - s_macro_pool_used) {
        cf_die(0, "macro body pool overflow (%u bytes) while defining '%.*s'",
               (unsigned)MACRO_POOL_SIZE, CF_STR_FMT(name));
    }
    MacroDef *m = &s_macros[idx];
    m->body_off = s_macro_pool_used;
    m->body_len = (uint32_t)body.len;
    memcpy(s_macro_pool + s_macro_pool_used, body.ptr, body.len);
    s_macro_pool_used += (uint32_t)body.len;
    m->num_params = (int8_t)nparams;
    for (int i = 0; i < nparams; i++) {
        memcpy(m->params[i].text, params[i].ptr, params[i].len);
        m->params[i].len = (uint8_t)params[i].len;
    }
}

#define DEFINE_MACRO(name, body) define_macro(CF_STR_LIT(name), CF_STR_LIT(body), NULL, -1)

static void macro_index_unlink(uint32_t idx) {
    uint32_t b = macro_def_bucket(&s_macros[idx]);
    int32_t *p = &s_macro_head[b];
    while (*p && *p != (int32_t)idx + 1) p = &s_macro_next[*p - 1];
    if (*p) *p = s_macro_next[idx];
}

static void undef_macro(CfStr name) {
    int idx = find_macro(name);
    if (idx < 0) return;
    uint32_t last = --s_macro_count;
    macro_index_unlink((uint32_t)idx);
    if ((uint32_t)idx != last) {
        /* swap-remove: move the last entry into the hole and re-index it */
        s_macros[idx] = s_macros[last];
        macro_index_unlink(last);
        macro_index_insert((uint32_t)idx);
    }
}

static void inject_virtual_header(CfStr hdr) {
    if (cf_str_eq(hdr, CF_STR_LIT("stdint.h")) || cf_str_eq(hdr, CF_STR_LIT("stddef.h")) ||
        cf_str_eq(hdr, CF_STR_LIT("stdbool.h")) || cf_str_eq(hdr, CF_STR_LIT("limits.h")) ||
        cf_str_eq(hdr, CF_STR_LIT("inttypes.h"))) {
        if (!s_vhdr_seen[0]) {
            s_vhdr_seen[0] = 1;
            DEFINE_MACRO("INT8_MIN",   "(-128)");
            DEFINE_MACRO("INT8_MAX",   "127");
            DEFINE_MACRO("UINT8_MAX",  "255");
            DEFINE_MACRO("INT16_MIN",  "(-32768)");
            DEFINE_MACRO("INT16_MAX",  "32767");
            DEFINE_MACRO("UINT16_MAX", "65535");
            DEFINE_MACRO("INT32_MIN",  "(-2147483647 - 1)");
            DEFINE_MACRO("INT32_MAX",  "2147483647");
            DEFINE_MACRO("UINT32_MAX", "4294967295U");
            DEFINE_MACRO("INT64_MAX",  "9223372036854775807LL");
            DEFINE_MACRO("INT64_MIN",  "(-9223372036854775807LL - 1)");
            DEFINE_MACRO("UINT64_MAX", "18446744073709551615ULL");
            DEFINE_MACRO("INT_MAX",    "2147483647");
            DEFINE_MACRO("INT_MIN",    "(-2147483647 - 1)");
            DEFINE_MACRO("CHAR_BIT",   "8");
            DEFINE_MACRO("CHAR_MIN",   "(-128)");
            DEFINE_MACRO("CHAR_MAX",   "127");
            DEFINE_MACRO("SCHAR_MIN",  "(-128)");
            DEFINE_MACRO("SCHAR_MAX",  "127");
            DEFINE_MACRO("UCHAR_MAX",  "255");
            DEFINE_MACRO("SHRT_MIN",   "(-32768)");
            DEFINE_MACRO("SHRT_MAX",   "32767");
            DEFINE_MACRO("USHRT_MAX",  "65535");
            DEFINE_MACRO("LONG_MIN",   "(-9223372036854775807L - 1)");
            DEFINE_MACRO("LONG_MAX",   "9223372036854775807L");
            DEFINE_MACRO("ULONG_MAX",  "18446744073709551615UL");
            DEFINE_MACRO("SIZE_MAX",   "18446744073709551615ULL");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("math.h"))) {
        if (!s_vhdr_seen[1]) {
            s_vhdr_seen[1] = 1;
            DEFINE_MACRO("M_PI", "3.14159265358979323846");
            DEFINE_MACRO("M_E",  "2.71828182845904523536");
            pp_emit_str(
                "extern double sqrt(double);\n"
                "extern double fabs(double);\n"
                "extern double floor(double);\n"
                "extern double ceil(double);\n"
                "extern double sin(double);\n"
                "extern double cos(double);\n"
                "extern double tan(double);\n"
                "extern double asin(double);\n"
                "extern double acos(double);\n"
                "extern double atan(double);\n"
                "extern double atan2(double, double);\n"
                "extern double pow(double, double);\n"
                "extern double exp(double);\n"
                "extern double log(double);\n"
                "extern double log2(double);\n"
                "extern double log10(double);\n"
                "extern double fmod(double, double);\n"
                "extern float sqrtf(float);\n"
                "extern float fabsf(float);\n"
                "extern float floorf(float);\n"
                "extern float sinf(float);\n"
                "extern float cosf(float);\n"
                "extern float powf(float, float);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdio.h"))) {
        if (!s_vhdr_seen[2]) {
            s_vhdr_seen[2] = 1;
            DEFINE_MACRO("EOF", "(-1)");
            DEFINE_MACRO("SEEK_SET", "0");
            DEFINE_MACRO("SEEK_CUR", "1");
            DEFINE_MACRO("SEEK_END", "2");
            pp_emit_str(
                "typedef void FILE;\n"
                "extern int printf(const char *, ...);\n"
                "extern int fprintf(void *, const char *, ...);\n"
                "extern int snprintf(char *, size_t, const char *, ...);\n"
                "extern int sprintf(char *, const char *, ...);\n"
                "extern int puts(const char *);\n"
                "extern int fputs(const char *, void *);\n"
                "extern int putchar(int);\n"
                "extern int getchar(void);\n"
                "extern int fputc(int, void *);\n"
                "extern int fgetc(void *);\n"
                "extern int feof(void *);\n"
                "extern int ungetc(int, void *);\n"
                "extern void *fopen(const char *, const char *);\n"
                "extern size_t fread(void *, size_t, size_t, void *);\n"
                "extern size_t fwrite(const void *, size_t, size_t, void *);\n"
                "extern int fclose(void *);\n"
                "extern int fflush(void *);\n"
                "extern int fseek(void *, long, int);\n"
                "extern long ftell(void *);\n"
                "extern int remove(const char *);\n"
                "extern int rename(const char *, const char *);\n"
                "extern int sscanf(const char *, const char *, ...);\n"
                "extern int vsnprintf(char *, size_t, const char *, va_list);\n"
                "extern int vsprintf(char *, const char *, va_list);\n"
                "extern int vfprintf(void *, const char *, va_list);\n"
                "extern int vprintf(const char *, va_list);\n"
                /* Resolved through dlsym as *variables*: the value loaded is
                 * the host's FILE*, which is what fprintf() wants. */
                "extern void *stdout;\n"
                "extern void *stderr;\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdlib.h"))) {
        if (!s_vhdr_seen[3]) {
            s_vhdr_seen[3] = 1;
            DEFINE_MACRO("EXIT_SUCCESS", "0");
            DEFINE_MACRO("EXIT_FAILURE", "1");
            pp_emit_str(
                "extern void *malloc(size_t);\n"
                "extern void *calloc(size_t, size_t);\n"
                "extern void *realloc(void *, size_t);\n"
                "extern void free(void *);\n"
                "extern char *getenv(const char *);\n"
                "extern int atoi(const char *);\n"
                "extern long atol(const char *);\n"
                "extern long long atoll(const char *);\n"
                "extern double atof(const char *);\n"
                /* The strto* family: same job as ato*, but they report where the
                   number ended and (for strtol/strtoull) take a base. */
                "extern long strtol(const char *, char **, int);\n"
                "extern long long strtoll(const char *, char **, int);\n"
                "extern unsigned long long strtoull(const char *, char **, int);\n"
                "extern double strtod(const char *, char **);\n"
                "extern void exit(int);\n"
                "extern void abort(void);\n"
                "extern int rand(void);\n"
                "extern void srand(unsigned int);\n"
                "extern int abs(int);\n"
                "extern long long llabs(long long);\n"
                "extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));\n"
                "extern int system(const char *);\n"
                "extern int mkdir(const char *, unsigned int);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("string.h"))) {
        if (!s_vhdr_seen[4]) {
            s_vhdr_seen[4] = 1;
            pp_emit_str(
                "extern void *memcpy(void *, const void *, size_t);\n"
                "extern void *memmove(void *, const void *, size_t);\n"
                "extern void *memset(void *, int, size_t);\n"
                "extern int memcmp(const void *, const void *, size_t);\n"
                "extern void *memchr(const void *, int, size_t);\n"
                "extern size_t strlen(const char *);\n"
                "extern int strcmp(const char *, const char *);\n"
                "extern int strncmp(const char *, const char *, size_t);\n"
                "extern char *strcpy(char *, const char *);\n"
                "extern char *strncpy(char *, const char *, size_t);\n"
                "extern char *strcat(char *, const char *);\n"
                "extern char *strchr(const char *, int);\n"
                "extern char *strrchr(const char *, int);\n"
                "extern char *strstr(const char *, const char *);\n"
                "extern size_t strcspn(const char *, const char *);\n"
                "extern size_t strspn(const char *, const char *);\n"
                "extern char *strpbrk(const char *, const char *);\n"
                "extern char *strncat(char *, const char *, size_t);\n"
                "extern char *strdup(const char *);\n"
                "extern int strcasecmp(const char *, const char *);\n"
                "extern int strncasecmp(const char *, const char *, size_t);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("errno.h"))) {
        if (!s_vhdr_seen[7]) {
            s_vhdr_seen[7] = 1;
            DEFINE_MACRO("ENOENT", "2");
            DEFINE_MACRO("EINTR",  "4");
            DEFINE_MACRO("EACCES", "13");
            DEFINE_MACRO("EEXIST", "17");
            DEFINE_MACRO("ENOTDIR","20");
            DEFINE_MACRO("EISDIR", "21");
            DEFINE_MACRO("ENOSPC", "28");
#ifdef __APPLE__
            /* errno is (*__error()) on Darwin: the accessor is the portable
             * thing to declare, and the symbol itself is not linkable there. */
            pp_emit_str(
                "extern int errno;\n"
                "extern int *__error(void);\n"
            );
#else
            pp_emit_str("extern int errno;\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("ctype.h"))) {
        if (!s_vhdr_seen[6]) {
            s_vhdr_seen[6] = 1;
            pp_emit_str(
                "extern int isalnum(int);\n"
                "extern int isalpha(int);\n"
                "extern int iscntrl(int);\n"
                "extern int isdigit(int);\n"
                "extern int isgraph(int);\n"
                "extern int islower(int);\n"
                "extern int isprint(int);\n"
                "extern int ispunct(int);\n"
                "extern int isspace(int);\n"
                "extern int isupper(int);\n"
                "extern int isxdigit(int);\n"
                "extern int tolower(int);\n"
                "extern int toupper(int);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("time.h"))) {
        if (!s_vhdr_seen[5]) {
            s_vhdr_seen[5] = 1;
#ifdef __APPLE__
            DEFINE_MACRO("CLOCK_REALTIME",  "0");
            DEFINE_MACRO("CLOCK_MONOTONIC", "6");
#else
            DEFINE_MACRO("CLOCK_REALTIME",  "0");
            DEFINE_MACRO("CLOCK_MONOTONIC", "1");
#endif
            pp_emit_str(
                "typedef long time_t;\n"
                "struct timespec { long tv_sec; long tv_nsec; };\n"
                "extern int clock_gettime(int, struct timespec *);\n"
                "extern time_t time(time_t *);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("cfabric/mmio.h")) || cf_str_eq(hdr, CF_STR_LIT("mmio.h"))) {
        /* Intrinsics recognized natively by c_synth.c */

    /* ---- Hosted / POSIX surface ------------------------------------------
     * Only real host symbols are declared, and every constant is taken from the
     * platform headers rather than remembered: these files describe an ABI, and
     * a wrong `struct stat` layout or mutex initialiser is silent corruption,
     * not a compile error.  Measured on macOS/ARM64: sizeof(jmp_buf)=192,
     * sizeof(pthread_mutex_t)=64, sizeof(struct stat)=144, st_size at 96.
     *
     * On a target with no host libc (wasm, --bare-metal, Verilog) these resolve
     * to nothing, and the emit stage reports
     * `unresolved external symbol 'X' (not available for this target)`. */
    } else if (cf_str_eq(hdr, CF_STR_LIT("unistd.h"))) {
        if (!s_vhdr_seen[8]) {
            s_vhdr_seen[8] = 1;
            DEFINE_MACRO("STDIN_FILENO",  "0");
            DEFINE_MACRO("STDOUT_FILENO", "1");
            DEFINE_MACRO("STDERR_FILENO", "2");
#ifdef __APPLE__
            DEFINE_MACRO("_SC_NPROCESSORS_ONLN", "58");
#else
            DEFINE_MACRO("_SC_NPROCESSORS_ONLN", "84");
#endif
            pp_emit_str(
                "typedef long ssize_t;\n"
                "typedef long off_t;\n"
                "extern ssize_t read(int, void *, size_t);\n"
                "extern ssize_t write(int, const void *, size_t);\n"
                "extern int close(int);\n"
                "extern long sysconf(int);\n"
                "extern int isatty(int);\n"
                "extern int unlink(const char *);\n"
                "extern int usleep(unsigned int);\n"
                "extern int getpid(void);\n"
            );
#ifdef __APPLE__
            /* Reached by a CFabric-compiled runtime.c, which has no <__APPLE__>
             * and so cannot include <libkern/OSCacheControl.h> itself.  Darwin's
             * symbol, declared only when CFabric was built there. */
            pp_emit_str("extern void sys_icache_invalidate(void *, size_t);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("fcntl.h"))) {
        if (!s_vhdr_seen[9]) {
            s_vhdr_seen[9] = 1;
            DEFINE_MACRO("O_RDONLY", "0");
            DEFINE_MACRO("O_WRONLY", "1");
            DEFINE_MACRO("O_RDWR",   "2");
#ifdef __APPLE__
            DEFINE_MACRO("O_CREAT",  "512");
            DEFINE_MACRO("O_TRUNC",  "1024");
            DEFINE_MACRO("O_APPEND", "8");
            DEFINE_MACRO("O_EXCL",   "2048");
#else
            DEFINE_MACRO("O_CREAT",  "64");
            DEFINE_MACRO("O_TRUNC",  "512");
            DEFINE_MACRO("O_APPEND", "1024");
            DEFINE_MACRO("O_EXCL",   "128");
#endif
            pp_emit_str("extern int open(const char *, int, ...);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/stat.h"))) {
        if (!s_vhdr_seen[10]) {
            s_vhdr_seen[10] = 1;
#ifdef __APPLE__
            /* Darwin's layout field for field: st_size must land on byte 96.
             * timespec is declared here because <sys/stat.h> uses it and a file
             * may include this header without <time.h> first (an undeclared tag
             * is auto-created empty, which then has no tv_sec). */
            pp_emit_str(
                "struct timespec { long tv_sec; long tv_nsec; };\n"
                "struct stat {\n"
                "    int            st_dev;\n"
                "    unsigned short st_mode;\n"
                "    unsigned short st_nlink;\n"
                "    unsigned long long st_ino;\n"
                "    unsigned int   st_uid;\n"
                "    unsigned int   st_gid;\n"
                "    int            st_rdev;\n"
                "    struct timespec st_atimespec;\n"
                "    struct timespec st_mtimespec;\n"
                "    struct timespec st_ctimespec;\n"
                "    struct timespec st_birthtimespec;\n"
                "    long long      st_size;\n"
                "    long long      st_blocks;\n"
                "    int            st_blksize;\n"
                "    unsigned int   st_flags;\n"
                "    unsigned int   st_gen;\n"
                "    int            st_lspare;\n"
                "    long long      st_qspare[2];\n"
                "};\n"
            );
            /* Darwin spells these st_*timespec; accept the POSIX.1-2008 names
             * too.  This has to be define_macro(): pp_emit_str() writes raw text
             * into the preprocessed stream, where a '#' is not a directive but a
             * tokenisation error.  It is also what a self-hosted CFabric needs,
             * since it has no __APPLE__ to pick the other branch of the ifdef. */
            DEFINE_MACRO("st_atim", "st_atimespec");
            DEFINE_MACRO("st_mtim", "st_mtimespec");
            DEFINE_MACRO("st_ctim", "st_ctimespec");
#endif
            pp_emit_str(
                "extern int stat(const char *, struct stat *);\n"
                "extern int fstat(int, struct stat *);\n"
                "extern int mkdir(const char *, unsigned short);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/mman.h"))) {
        if (!s_vhdr_seen[11]) {
            s_vhdr_seen[11] = 1;
            DEFINE_MACRO("PROT_NONE",   "0");
            DEFINE_MACRO("PROT_READ",   "1");
            DEFINE_MACRO("PROT_WRITE",  "2");
            DEFINE_MACRO("PROT_EXEC",   "4");
            DEFINE_MACRO("MAP_SHARED",  "1");
            DEFINE_MACRO("MAP_PRIVATE", "2");
            DEFINE_MACRO("MAP_FAILED",  "((void *)-1)");
#ifdef __APPLE__
            DEFINE_MACRO("MAP_ANON", "4096");   /* 0x1000 */
            DEFINE_MACRO("MAP_JIT",  "2048");   /* 0x800 */
#else
            DEFINE_MACRO("MAP_ANON", "32");     /* 0x20 */
#endif
            pp_emit_str(
                "extern void *mmap(void *, size_t, int, int, int, long);\n"
                "extern int munmap(void *, size_t);\n"
                "extern int mprotect(void *, size_t, int);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("dlfcn.h"))) {
        if (!s_vhdr_seen[12]) {
            s_vhdr_seen[12] = 1;
            DEFINE_MACRO("RTLD_LAZY", "1");
            DEFINE_MACRO("RTLD_NOW",  "2");
#ifdef __APPLE__
            DEFINE_MACRO("RTLD_DEFAULT", "((void *)-2)");
#else
            DEFINE_MACRO("RTLD_DEFAULT", "((void *)0)");
#endif
            DEFINE_MACRO("RTLD_NEXT", "((void *)-1)");
            pp_emit_str(
                "typedef struct {\n"
                "    const char *dli_fname;\n"
                "    void       *dli_fbase;\n"
                "    const char *dli_sname;\n"
                "    void       *dli_saddr;\n"
                "} Dl_info;\n"
                "extern void *dlopen(const char *, int);\n"
                "extern void *dlsym(void *, const char *);\n"
                "extern char *dlerror(void);\n"
                "extern int dlclose(void *);\n"
                "extern int dladdr(const void *, Dl_info *);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("pthread.h"))) {
        if (!s_vhdr_seen[13]) {
            s_vhdr_seen[13] = 1;
            pp_emit_str("typedef unsigned long pthread_t;\n");
            /* Opaque, but size and initialiser signature are the ABI: Darwin's
             * mutex is 64 bytes and must start with 0x32AAABA7, or
             * pthread_mutex_lock() rejects it at run time. */
#ifdef __APPLE__
            pp_emit_str(
                "typedef struct { long __sig; char __opaque[56]; } pthread_mutex_t;\n"
                "typedef struct { long __sig; char __opaque[56]; } pthread_cond_t;\n"
            );
            DEFINE_MACRO("PTHREAD_MUTEX_INITIALIZER", "{ 0x32AAABA7, { 0 } }");
#else
            pp_emit_str(
                "typedef struct { char __opaque[40]; } pthread_mutex_t;\n"
                "typedef struct { char __opaque[48]; } pthread_cond_t;\n"
            );
            DEFINE_MACRO("PTHREAD_MUTEX_INITIALIZER", "{ { 0 } }");
#endif
            pp_emit_str(
                "extern int pthread_create(pthread_t *, void *, void *(*)(void *), void *);\n"
                "extern int pthread_join(pthread_t, void **);\n"
                "extern int pthread_mutex_init(pthread_mutex_t *, void *);\n"
                "extern int pthread_mutex_destroy(pthread_mutex_t *);\n"
                "extern int pthread_mutex_lock(pthread_mutex_t *);\n"
                "extern int pthread_mutex_unlock(pthread_mutex_t *);\n"
                "extern int pthread_mutex_trylock(pthread_mutex_t *);\n"
            );
#ifdef __APPLE__
            /* The JIT write-protect toggle is part of the platform.  Declared in
             * its own call: a #ifdef inside a parenthesised argument list is
             * swallowed by the line-joining rule (the '#' then reaches the
             * tokenizer). */
            pp_emit_str("extern int pthread_jit_write_protect_np(int);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("setjmp.h"))) {
        if (!s_vhdr_seen[14]) {
            s_vhdr_seen[14] = 1;
            /* sizeof(jmp_buf) is 192 on Darwin/ARM64; oversized is safe on other
             * hosts because setjmp writes and longjmp reads the same bytes. */
#ifdef __APPLE__
            pp_emit_str("typedef struct { long long __d[24]; } jmp_buf;\n");
#else
            pp_emit_str("typedef struct { long long __d[32]; } jmp_buf;\n");
#endif
            pp_emit_str(
                "extern int setjmp(jmp_buf);\n"
                "extern void longjmp(jmp_buf, int);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("mach/mach_time.h"))) {
        if (!s_vhdr_seen[15]) {
            s_vhdr_seen[15] = 1;
            pp_emit_str(
                "struct mach_timebase_info { unsigned int numer; unsigned int denom; };\n"
                "typedef struct mach_timebase_info mach_timebase_info_data_t;\n"
                "extern unsigned long long mach_absolute_time(void);\n"
                "extern int mach_timebase_info(mach_timebase_info_data_t *);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("libkern/OSCacheControl.h"))) {
        if (!s_vhdr_seen[16]) {
            s_vhdr_seen[16] = 1;
            pp_emit_str("extern void sys_icache_invalidate(void *, size_t);\n");
        }
    }
}

static bool is_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_ident_char(char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static void preprocess_text(const char *src, int depth, CfStr dir);

static const char *skip_quoted(const char *p, const char *end) {
    char quote = *p++;
    while (p < end && *p != quote) {
        if (*p == '\\' && p + 1 < end) p++;
        p++;
    }
    return p < end ? p + 1 : p;
}

static bool is_pp_space(char c) {
    return c == ' ' || c == '\t';
}

static int macro_param_index(const MacroDef *m, CfStr name) {
    for (int i = 0; i < m->num_params; i++) {
        const MacroParam *p = &m->params[i];
        if (cf_str_eq(cf_str(p->text, p->len), name)) return i;
    }
    return -1;
}

static const char *macro_args(const char *p, const char *end, const MacroDef *m,
                              CfStr *args, int *nargs) {
    const char *start = p;
    int depth = 0;
    while (p < end) {
        if (*p == '"' || *p == '\'') {
            p = skip_quoted(p, end);
            continue;
        }
        if (depth == 0 && (*p == ',' || *p == ')')) {
            const char *tail = p;
            while (start < tail && is_pp_space(*start)) start++;
            while (tail > start && is_pp_space(tail[-1])) tail--;
            CfStr arg = cf_str_between(start, tail);
            if (*p == ',' || *nargs || arg.len || m->num_params > 0) {
                if (*nargs >= MAX_MACRO_PARAMS)
                    cf_die(0, "too many macro arguments (max %d)", MAX_MACRO_PARAMS);
                if (arg.len > MAX_MACRO_ARG_LEN)
                    cf_die(0, "macro argument too long (%u bytes, max %u)",
                           (unsigned)arg.len, (unsigned)MAX_MACRO_ARG_LEN);
                args[(*nargs)++] = arg;
            }
            if (*p == ')') return p + 1;
            start = p + 1;
        } else if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            depth--;
        }
        p++;
    }
    return p;
}

static void append_substitution(char *buf, size_t *len, CfStr text) {
    if (text.len > PP_TEXT_CAP - 1 - *len) cf_die(0, "macro expansion too long");
    if (text.len) memcpy(buf + *len, text.ptr, text.len);
    *len += text.len;
}

static CfStr substitute_macro(const MacroDef *m, CfStr body, const CfStr *args,
                              int nargs, char *out) {
    const char *p = body.ptr;
    const char *end = p + body.len;
    size_t len = 0;
    while (p < end) {
        const char *start = p;
        if (*p == '"' || *p == '\'') {
            p = skip_quoted(p, end);
        } else if (*p == '#' && p + 1 < end && p[1] == '#') {
            while (len && is_pp_space(out[len - 1])) len--;
            p += 2;
            while (p < end && is_pp_space(*p)) p++;
            continue;
        } else if (*p == '#' || is_ident_start(*p)) {
            bool stringify = *p == '#';
            if (stringify) {
                p++;
                while (p < end && is_pp_space(*p)) p++;
                start = p;
            }
            while (p < end && is_ident_char(*p)) p++;
            int idx = macro_param_index(m, cf_str_between(start, p));
            if (idx >= 0 && idx < nargs) {
                CfStr arg = args[idx];
                if (stringify) {
                    append_substitution(out, &len, CF_STR_LIT("\""));
                    for (size_t i = 0; i < arg.len; i++) {
                        if (arg.ptr[i] == '"' || arg.ptr[i] == '\\')
                            append_substitution(out, &len, CF_STR_LIT("\\"));
                        append_substitution(out, &len, cf_str(arg.ptr + i, 1));
                    }
                    append_substitution(out, &len, CF_STR_LIT("\""));
                } else {
                    append_substitution(out, &len, arg);
                }
                continue;
            }
            if (stringify) continue;
        } else {
            p++;
        }
        append_substitution(out, &len, cf_str_between(start, p));
    }
    return cf_str(out, len);
}

static size_t expand_to_buf(CfStr input, int exp_depth,
                            char *out, size_t used, size_t cap) {
    const char *p = input.ptr;
    const char *end = p + input.len;
    while (p < end && used < cap) {
        const char *start = p;
        if (*p == '"' || *p == '\'') {
            p = skip_quoted(p, end);
        } else if (is_ident_start(*p)) {
            do { p++; } while (p < end && is_ident_char(*p));
            int idx = exp_depth < MAX_MACRO_EXP_DEPTH ? find_macro(cf_str_between(start, p)) : -1;
            if (idx >= 0) {
                const MacroDef *m = &s_macros[idx];
                CfStr body = cf_str(s_macro_pool + m->body_off, m->body_len);
                if (m->num_params < 0) {
                    used = expand_to_buf(body, exp_depth + 1, out, used, cap);
                    continue;
                }

                const char *q = p;
                while (q < end && is_pp_space(*q)) q++;
                if (q < end && *q == '(') {
                    CfStr args[MAX_MACRO_PARAMS];
                    int nargs = 0;
                    p = macro_args(q + 1, end, m, args, &nargs);
                    char sub[PP_TEXT_CAP];
                    CfStr text = substitute_macro(m, body, args, nargs, sub);
                    used = expand_to_buf(text, exp_depth + 1, out, used, cap);
                    continue;
                }
            }
        } else {
            out[used++] = *p++;
            continue;
        }
        size_t len = (size_t)(p - start);
        size_t room = cap - used;
        if (len > room) len = room;
        if (len == 1) out[used] = *start;
        else memcpy(out + used, start, len);
        used += len;
    }
    return used;
}

/* Expand straight into pp_buf, which backs identifier tokens. */
static void expand_line_with_macros(CfStr line) {
    size_t out_len = expand_to_buf(line, 0, g_cf.pp_buf, s_pp_out_pos, SRC_BUF_SIZE - 1);
    if (out_len == SRC_BUF_SIZE - 1) {
        cf_die(0, "preprocessed source exceeds %d bytes", SRC_BUF_SIZE);
    }
    /* Track newlines added outside pp_emit_char for the source line map. */
    for (size_t i = s_pp_out_pos; i < out_len; i++)
        if (g_cf.pp_buf[i] == '\n') s_pp_line++;
    s_pp_out_pos = (uint32_t)out_len;
}

/* Full ISO C99 #if / #elif constant-expression evaluator */
static const char *s_pe;
static void pe_skip(void) { while (*s_pe == ' ' || *s_pe == '\t' || *s_pe == '\r') s_pe++; }
static int64_t pe_expr(void);

static int64_t pe_primary(void) {
    pe_skip();
    if (*s_pe == '(') {
        s_pe++;
        int64_t v = pe_expr();
        pe_skip();
        if (*s_pe == ')') s_pe++;
        return v;
    }
    if (*s_pe == '\'') {
        s_pe++;
        int64_t v = 0;
        if (*s_pe == '\\') {
            s_pe++;
            if (*s_pe == 'n') v = '\n';
            else if (*s_pe == 't') v = '\t';
            else if (*s_pe == '0') v = 0;
            else v = (unsigned char)*s_pe;
            if (*s_pe) s_pe++;
        } else if (*s_pe) {
            v = (unsigned char)*s_pe++;
        }
        if (*s_pe == '\'') s_pe++;
        return v;
    }
    if (isdigit((unsigned char)*s_pe)) {
        char *endp = NULL;
        int64_t v = (int64_t)strtoull(s_pe, &endp, 0);
        s_pe = endp;
        while (*s_pe == 'u' || *s_pe == 'U' || *s_pe == 'l' || *s_pe == 'L') s_pe++;
        return v;
    }
    if (is_ident_start(*s_pe)) {
        while (is_ident_char(*s_pe)) s_pe++;
        return 0; /* C99 §6.10.1: undefined identifiers in #if evaluate to 0 */
    }
    return 0;
}
static int64_t pe_unary(void) {
    pe_skip();
    if (*s_pe == '!') { s_pe++; return !pe_unary(); }
    if (*s_pe == '~') { s_pe++; return ~pe_unary(); }
    if (*s_pe == '-') { s_pe++; return -pe_unary(); }
    if (*s_pe == '+') { s_pe++; return +pe_unary(); }
    return pe_primary();
}
static int64_t pe_mul(void) {
    int64_t v = pe_unary();
    for (;;) {
        pe_skip();
        if (*s_pe == '*')      { s_pe++; v *= pe_unary(); }
        else if (*s_pe == '/') { s_pe++; int64_t r = pe_unary(); v = r ? (v / r) : 0; }
        else if (*s_pe == '%') { s_pe++; int64_t r = pe_unary(); v = r ? (v % r) : 0; }
        else break;
    }
    return v;
}
static int64_t pe_add(void) {
    int64_t v = pe_mul();
    for (;;) {
        pe_skip();
        if (*s_pe == '+')      { s_pe++; v += pe_mul(); }
        else if (*s_pe == '-') { s_pe++; v -= pe_mul(); }
        else break;
    }
    return v;
}
static int64_t pe_shift(void) {
    int64_t v = pe_add();
    for (;;) {
        pe_skip();
        if (s_pe[0] == '<' && s_pe[1] == '<')      { s_pe += 2; v <<= pe_add(); }
        else if (s_pe[0] == '>' && s_pe[1] == '>') { s_pe += 2; v >>= pe_add(); }
        else break;
    }
    return v;
}
static int64_t pe_rel(void) {
    int64_t v = pe_shift();
    for (;;) {
        pe_skip();
        if (s_pe[0] == '<' && s_pe[1] == '=')      { s_pe += 2; v = (v <= pe_shift()); }
        else if (s_pe[0] == '>' && s_pe[1] == '=') { s_pe += 2; v = (v >= pe_shift()); }
        else if (s_pe[0] == '<' && s_pe[1] != '<') { s_pe += 1; v = (v <  pe_shift()); }
        else if (s_pe[0] == '>' && s_pe[1] != '>') { s_pe += 1; v = (v >  pe_shift()); }
        else break;
    }
    return v;
}
static int64_t pe_eq(void) {
    int64_t v = pe_rel();
    for (;;) {
        pe_skip();
        if (s_pe[0] == '=' && s_pe[1] == '=')      { s_pe += 2; v = (v == pe_rel()); }
        else if (s_pe[0] == '!' && s_pe[1] == '=') { s_pe += 2; v = (v != pe_rel()); }
        else break;
    }
    return v;
}
static int64_t pe_band(void) {
    int64_t v = pe_eq();
    for (;;) { pe_skip(); if (s_pe[0] == '&' && s_pe[1] != '&') { s_pe++; v &= pe_eq(); } else break; }
    return v;
}
static int64_t pe_bxor(void) {
    int64_t v = pe_band();
    for (;;) { pe_skip(); if (*s_pe == '^') { s_pe++; v ^= pe_band(); } else break; }
    return v;
}
static int64_t pe_bor(void) {
    int64_t v = pe_bxor();
    for (;;) { pe_skip(); if (s_pe[0] == '|' && s_pe[1] != '|') { s_pe++; v |= pe_bxor(); } else break; }
    return v;
}
static int64_t pe_land(void) {
    int64_t v = pe_bor();
    for (;;) { pe_skip(); if (s_pe[0] == '&' && s_pe[1] == '&') { s_pe += 2; int64_t r = pe_bor(); v = (v && r); } else break; }
    return v;
}
static int64_t pe_lor(void) {
    int64_t v = pe_land();
    for (;;) { pe_skip(); if (s_pe[0] == '|' && s_pe[1] == '|') { s_pe += 2; int64_t r = pe_land(); v = (v || r); } else break; }
    return v;
}
static int64_t pe_expr(void) {
    int64_t c = pe_lor();
    pe_skip();
    if (*s_pe == '?') {
        s_pe++;
        int64_t tv = pe_expr();
        pe_skip();
        if (*s_pe == ':') s_pe++;
        int64_t fv = pe_expr();
        return c ? tv : fv;
    }
    return c;
}

static bool eval_pp_if_cond(CfStr condition, int line) {
    const char *p = condition.ptr;
    const char *end = p + condition.len;
    /* Step 1: resolve defined(X) / defined X before macro expansion */
    char pre[2048];
    size_t plen = 0;
    while (p < end && plen + 2 < sizeof(pre)) {
        if (end - p >= 7 && memcmp(p, "defined", 7) == 0 &&
            (end - p == 7 || !is_ident_char(p[7]))) {
            p += 7;
            while (p < end && is_pp_space(*p)) p++;
            bool has_p = p < end && *p == '(';
            if (has_p) { p++; while (p < end && is_pp_space(*p)) p++; }
            const char *st = p;
            while (p < end && is_ident_char(*p)) p++;
            bool is_def = (find_macro(cf_str_between(st, p)) >= 0);
            if (has_p) { while (p < end && is_pp_space(*p)) p++; if (p < end && *p == ')') p++; }
            pre[plen++] = is_def ? '1' : '0';
        } else {
            pre[plen++] = *p++;
        }
    }
    /* The copy above is clamped by sizeof(pre): without this check the tail of
     * the condition silently vanished and `#if A && <long B>` was evaluated as
     * `#if A`, toggling whole regions of the file the wrong way. */
    if (p < end)
        cf_die(line, "#if condition exceeds %u characters",
               (unsigned)sizeof(pre) - 1);
    /* Step 2: expand macros */
    char exp[4096];
    size_t elen = expand_to_buf(cf_str(pre, plen), 0, exp, 0, sizeof(exp) - 1);
    if (elen >= sizeof(exp) - 1)
        cf_die(line, "#if condition expands past %u bytes",
               (unsigned)sizeof(exp) - 1);
    /* Step 3: evaluate constant integer expression */
    exp[elen] = '\0';
    s_pe = exp;
    return pe_expr() != 0;
}

static bool include_candidate(char path[INC_PATH_CAP], CfStr dir, CfStr name, struct stat *st) {
    const char *sep = dir.len && dir.ptr[dir.len - 1] != '/' ? "/" : "";
    int len = snprintf(path, INC_PATH_CAP, "%.*s%s%.*s", CF_STR_FMT(dir), sep, CF_STR_FMT(name));
    return len >= 0 && len < INC_PATH_CAP && stat(path, st) == 0 && S_ISREG(st->st_mode);
}

static bool include_file(CfStr name, CfStr dir, bool quoted, int depth, int line) {
    char path[INC_PATH_CAP];
    struct stat st;
    bool absolute = name.ptr[0] == '/';
    bool found = false;
    if (quoted && !absolute) {
        CfStr root = cf_str_cstr(g_cf.base_dir);
        found = dir.len && include_candidate(path, dir, name, &st);
        if (!found && root.len && !cf_str_eq(dir, root))
            found = include_candidate(path, root, name, &st);
    }
    if (!found && (quoted || absolute))
        found = include_candidate(path, CF_STR_LIT(""), name, &st);
    for (uint32_t i = 0; !absolute && !found && i < g_cf.inc_dir_count; i++)
        found = include_candidate(path, cf_str_cstr(g_cf.inc_dirs[i]), name, &st);
    if (!found) return false;
    if (depth >= MAX_INC_DEPTH)
        cf_die(line, "#include nesting depth exceeded (%d)", MAX_INC_DEPTH);
    const char *slash = strrchr(path, '/');
    CfStr child_dir = slash ? cf_str_between(path, slash == path ? slash + 1 : slash) : CF_STR_LIT("");

    /* A cached file is only trusted at the (mtime, size) it was read at. */
    int64_t mt   = inc_mtime_ns(&st);
    int64_t size = (int64_t)st.st_size;
    for (uint32_t i = 0; i < s_inc_cache_count; i++) {
        const IncCacheFile *e = &s_inc_cache[i];
        if (e->mtime_ns == mt && e->size == size && strcmp(e->path, path) == 0) {
            preprocess_text(s_inc_cache_arena + e->off, depth + 1, child_dir);
            return true;
        }
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        cf_die(line, "cannot open included file \"%.*s\"", CF_STR_FMT(name));
    }
    char *dst = s_inc_bufs[depth];
    bool cached = size >= 0 && size < (int64_t)INC_BUF_SIZE &&
                  s_inc_cache_count < INC_CACHE_FILES &&
                  s_inc_cache_used + (uint32_t)size + 1u <= INC_CACHE_ARENA;
    if (cached) dst = s_inc_cache_arena + s_inc_cache_used;

    /* Never read more than the slot reserved for `size` bytes: if the file grew
     * between stat() and read() that would spill into the next cache entry. */
    ssize_t n = read(fd, dst, cached ? (size_t)size : INC_BUF_SIZE - 1);
    if (!cached && n == INC_BUF_SIZE - 1) {
        char extra;
        if (read(fd, &extra, 1) > 0) {
            close(fd);
            cf_die(line, "included file \"%.*s\" exceeds %d bytes", CF_STR_FMT(name), INC_BUF_SIZE - 1);
        }
    }
    close(fd);
    if (n < 0) n = 0;
    dst[n] = '\0';
    if (cached && n != (ssize_t)size) cached = false;   /* changed under us */

    if (cached) {
        IncCacheFile *e = &s_inc_cache[s_inc_cache_count++];
        snprintf(e->path, sizeof(e->path), "%s", path);
        e->mtime_ns = mt;
        e->size     = size;
        e->off      = s_inc_cache_used;
        s_inc_cache_used += (uint32_t)n + 1u;
    }
    preprocess_text(dst, depth + 1, child_dir);
    return true;
}

static void append_line_text(char *buf, size_t *len, CfStr text, int line) {
    if (text.len > PP_TEXT_CAP - 1 - *len)
        cf_die(line, "logical line exceeds %u characters", (unsigned)PP_TEXT_CAP - 1);
    if (text.len) memcpy(buf + *len, text.ptr, text.len);
    *len += text.len;
}

/* Borrow unchanged lines. Copy only when comments or splices split the text. */
static CfStr collect_line(const char **src, int *line, bool *in_comment, char *buf) {
    const char *p = *src;
    const char *segment = p;
    const char *comment = NULL;
    size_t len = 0;
    int depth = 0;
    while (*p && (*p != '\n' || depth > 0)) {
        if (!*in_comment) {
            size_t run = strcspn(p, "\n\"'\\/()");
            if (run) {
                p += run;
                continue;
            }
        }

        if (*p == '\n') {
            append_line_text(buf, &len, cf_str_between(segment, p), *line);
            append_line_text(buf, &len, CF_STR_LIT(" "), *line);
            segment = ++p;
            (*line)++;
            if (depth > 64) break;
            continue;
        }
        if (*in_comment) {
            if (p[0] == '*' && p[1] == '/') {
                append_line_text(buf, &len, CF_STR_LIT(" "), *line);
                *in_comment = false;
                p += 2;
            } else {
                p++;
            }
            segment = p;
            continue;
        }
        if (*p == '\\' && (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n'))) {
            append_line_text(buf, &len, cf_str_between(segment, p), *line);
            p += p[1] == '\r' ? 3 : 2;
            segment = p;
            (*line)++;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char quote = *p++;
            while (*p && *p != '\n' && *p != quote) {
                if (*p == '\\' && p[1] && p[1] != '\n') p++;
                p++;
            }
            if (*p == quote) p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            comment = p;
            p += strcspn(p, "\n");
            break;
        }
        if (p[0] == '/' && p[1] == '*') {
            append_line_text(buf, &len, cf_str_between(segment, p), *line);
            append_line_text(buf, &len, CF_STR_LIT(" "), *line);
            *in_comment = true;
            p += 2;
            segment = p;
            continue;
        }
        if (*p == '(') depth++;
        else if (*p == ')' && depth > 0) depth--;
        p++;
    }

    CfStr text = cf_str_between(segment, comment ? comment : p);
    if (len) {
        append_line_text(buf, &len, text, *line);
        text = cf_str(buf, len);
    } else if (text.len >= PP_TEXT_CAP) {
        cf_die(*line, "logical line exceeds %u characters", (unsigned)PP_TEXT_CAP - 1);
    }

    if (*p == '\n') {
        p++;
        (*line)++;
    }
    *src = p;
    return text;
}

static void preprocess_text(const char *src, int depth, CfStr dir) {
    const char *p = src;
    int line = 1;
    int cond_stack[32];
    int cond_sp = 0;
    bool active = true;
    bool in_block_comment = false;

    while (*p) {
        /* Anchor the pp-line -> source-line map.  At this point every source
         * line consumed so far has already had all of its pp output emitted, so
         * (s_pp_line, line) is an exact correspondence point.  Recording only
         * on a delta change is sound because the mapping between anchors is
         * linear: src = pp_line + delta. */
        {
            int32_t d = (int32_t)line - (int32_t)s_pp_line;
            if (s_line_map_n == 0 || s_line_map[s_line_map_n - 1].delta != d) {
                if (s_line_map_n < LINE_MAP_MAX) {
                    s_line_map[s_line_map_n].pp_line = s_pp_line;
                    s_line_map[s_line_map_n].delta   = d;
                    s_line_map_n++;
                }
            }
        }
        /* Dead-region fast path.  While !active the only thing emitted is the
         * newline that keeps line numbers stable, so a line that cannot start a
         * directive, open or close a comment, splice the next line, or leave a
         * parenthesis open (the line collector joins those, and emits a single
         * newline for the pair -- even here, so that line numbers do not drift
         * differently in dead code than in live code) can be skipped whole
         * instead of being walked by the comment/string state machine. */
        if (!active && !in_block_comment) {
            const char *s = p;
            while (*s == ' ' || *s == '\t' || *s == '\r') s++;
            if (*s != '#') {
                const char *q = p;
                int depth = 0;
                for (;;) {
                    size_t n = strcspn(q, "\n/\\()");
                    q += n;
                    if (*q == '(') { depth++; q++; continue; }
                    if (*q == ')') { if (depth > 0) depth--; q++; continue; }
                    break;
                }
                if (depth == 0 && *q == '\n') {
                    p = q + 1;
                    line++;
                    pp_emit_char('\n');
                    continue;
                }
            }
        }

        char line_buf[PP_TEXT_CAP];
        CfStr text = collect_line(&p, &line, &in_block_comment, line_buf);
        const char *q = text.ptr;
        const char *end = q + text.len;
        while (q < end && (is_pp_space(*q) || *q == '\r')) q++;

        if (q < end && *q == '#') {
            q++;
            while (q < end && is_pp_space(*q)) q++;
            const char *kw = q;
            while (q < end && is_ident_char(*q)) q++;
            CfStr directive = cf_str_between(kw, q);
            while (q < end && is_pp_space(*q)) q++;

            if (cf_str_eq(directive, CF_STR_LIT("ifdef"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                bool ok = active && (find_macro(cf_str_between(id, q)) >= 0);
                if (cond_sp >= 32)
                    cf_die(line, "nested #if exceeds %d (conditional stack full)", 32);
                cond_stack[cond_sp++] = (active ? 2 : 0) | (ok ? 1 : 0);
                active = ok;
            } else if (cf_str_eq(directive, CF_STR_LIT("ifndef"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                bool ok = active && (find_macro(cf_str_between(id, q)) < 0);
                if (cond_sp >= 32)
                    cf_die(line, "nested #if exceeds %d (conditional stack full)", 32);
                cond_stack[cond_sp++] = (active ? 2 : 0) | (ok ? 1 : 0);
                active = ok;
            } else if (cf_str_eq(directive, CF_STR_LIT("if"))) {
                bool ok = active && eval_pp_if_cond(cf_str_between(q, end), line);
                if (cond_sp >= 32)
                    cf_die(line, "nested #if exceeds %d (conditional stack full)", 32);
                cond_stack[cond_sp++] = (active ? 2 : 0) | (ok ? 1 : 0);
                active = ok;
            } else if (cf_str_eq(directive, CF_STR_LIT("elif"))) {
                if (cond_sp > 0) {
                    int prev = cond_stack[cond_sp - 1];
                    bool parent_active = (prev & 2) != 0;
                    bool was_taken = (prev & 1) != 0;
                    bool ok = parent_active && !was_taken && eval_pp_if_cond(cf_str_between(q, end), line);
                    active = ok;
                    if (ok) cond_stack[cond_sp - 1] |= 1;
                }
            } else if (cf_str_eq(directive, CF_STR_LIT("else"))) {
                if (cond_sp > 0) {
                    int prev = cond_stack[cond_sp - 1];
                    bool parent_active = (prev & 2) != 0;
                    bool was_taken = (prev & 1) != 0;
                    active = parent_active && !was_taken;
                    cond_stack[cond_sp - 1] = (prev & 2) | 1;
                }
            } else if (cf_str_eq(directive, CF_STR_LIT("endif"))) {
                if (cond_sp > 0) {
                    int prev = cond_stack[--cond_sp];
                    active = (prev & 2) != 0;
                }
            } else if (active && cf_str_eq(directive, CF_STR_LIT("define"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                CfStr name = cf_str_clip(cf_str_between(id, q), sizeof(s_macros[0].name));
                CfStr params[MAX_MACRO_PARAMS];
                int nparams = -1;
                if (q < end && *q == '(') {
                    nparams = 0;
                    q++;
                    while (q < end && *q != ')') {
                        while (q < end && (is_pp_space(*q) || *q == ',')) q++;
                        if (q == end || *q == ')') break;
                        const char *ps = q;
                        while (q < end && is_ident_char(*q)) q++;
                        if (q > ps && nparams < MAX_MACRO_PARAMS) {
                            params[nparams++] = cf_str_clip(cf_str_between(ps, q),
                                                            sizeof(s_macros[0].params[0].text));
                        }
                        while (q < end && *q != ',' && *q != ')') q++;
                    }
                    if (q < end && *q == ')') q++;
                }
                while (q < end && is_pp_space(*q)) q++;
                const char *tail = end;
                while (tail > q && (is_pp_space(tail[-1]) || tail[-1] == '\r')) tail--;
                define_macro(name, cf_str_between(q, tail), params, nparams);
            } else if (active && cf_str_eq(directive, CF_STR_LIT("undef"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                undef_macro(cf_str_clip(cf_str_between(id, q), sizeof(s_macros[0].name)));
            } else if (active && cf_str_eq(directive, CF_STR_LIT("include"))) {
                bool quoted = q < end && *q == '"';
                if (!quoted && (q == end || *q != '<'))
                    cf_die(line, "#include expects \"file\" or <file> "
                                 "(computed includes are not supported)");
                char delimiter = quoted ? '"' : '>';
                const char *start = ++q;
                while (q < end && *q != delimiter) q++;
                if (q == start || q == end) cf_die(line - 1, "invalid #include header name");
                CfStr name = cf_str_between(start, q);
                if (!include_file(name, dir, quoted, depth, line - 1)) {
                    if (quoted) cf_die(line - 1, "cannot open included file \"%.*s\"", CF_STR_FMT(name));
                    inject_virtual_header(name);
                }
            } else if (active && cf_str_eq(directive, CF_STR_LIT("error"))) {
                /* C99 6.10.1 requires #error to issue a diagnostic.  It used to
                 * fall through to the blank-line emit below, so a translation
                 * unit that was *required* to fail compiled cleanly.  Guarded by
                 * `active` so a #error in a dead #if branch stays dead. */
                CfStr message = q < end ? cf_str_between(q, end) : CF_STR_LIT("(no message)");
                cf_die(line, "#error %.*s", CF_STR_FMT(message));
            } else if (active && cf_str_eq(directive, CF_STR_LIT("line"))) {
                /* accepted and ignored: we have no #line support */
            } else if (active && cf_str_eq(directive, CF_STR_LIT("pragma"))) {
                /* accepted and ignored (tigr.h uses #pragma once) */
            } else if (active && cf_str_eq(directive, CF_STR_LIT("warning"))) {
                /* accepted and ignored (no warning infrastructure) */
            } else if (active && directive.len) {
                directive = cf_str_clip(directive, 31);
                cf_die(line, "unknown preprocessing directive '#%.*s'", CF_STR_FMT(directive));
            }
            /* A bare '#' is a legal null directive. */
            /* Emit blank line to preserve line numbers */
            pp_emit_char('\n');
            continue;
        }

        if (active) {
            expand_line_with_macros(text);
        }
        pp_emit_char('\n');
    }
}

/* ============================================================================
 * C99 Tokenizer
 * ============================================================================ */
static void emit_tok(uint16_t kind, uint16_t len, uint32_t line, int64_t val) {
    if (g_cf.tok_count >= MAX_TOKENS) {
        cf_die((int)line, "token table overflow (max %d)", MAX_TOKENS);
    }
    Token *t = &g_cf.tokens[g_cf.tok_count++];
    t->kind = kind;
    t->len  = len;
    t->line = line;
    t->val  = val;
}

static uint16_t lookup_keyword(const char *s, size_t len) {
    switch (len) {
    case 2:
        if (memcmp(s, "if", 2) == 0) return TOK_KW_IF;
        if (memcmp(s, "do", 2) == 0) return TOK_KW_DO;
        break;
    case 3:
        if (memcmp(s, "int", 3) == 0) return TOK_KW_INT;
        if (memcmp(s, "for", 3) == 0) return TOK_KW_FOR;
        break;
    case 4:
        if (memcmp(s, "void", 4) == 0) return TOK_KW_VOID;
        if (memcmp(s, "char", 4) == 0) return TOK_KW_CHAR;
        if (memcmp(s, "long", 4) == 0) return TOK_KW_LONG;
        if (memcmp(s, "bool", 4) == 0) return TOK_KW_BOOL;
        if (memcmp(s, "else", 4) == 0) return TOK_KW_ELSE;
        if (memcmp(s, "case", 4) == 0) return TOK_KW_CASE;
        if (memcmp(s, "enum", 4) == 0) return TOK_KW_ENUM;
        if (memcmp(s, "goto", 4) == 0) return TOK_KW_GOTO;
        if (memcmp(s, "true", 4) == 0) return TOK_KW_TRUE;
        if (memcmp(s, "NULL", 4) == 0) return TOK_KW_NULL;
        break;
    case 5:
        if (memcmp(s, "short", 5) == 0) return TOK_KW_SHORT;
        if (memcmp(s, "float", 5) == 0) return TOK_KW_FLOAT;
        if (memcmp(s, "const", 5) == 0) return TOK_KW_CONST;
        if (memcmp(s, "while", 5) == 0) return TOK_KW_WHILE;
        if (memcmp(s, "break", 5) == 0) return TOK_KW_BREAK;
        if (memcmp(s, "union", 5) == 0) return TOK_KW_UNION;
        if (memcmp(s, "false", 5) == 0) return TOK_KW_FALSE;
        if (memcmp(s, "_Bool", 5) == 0) return TOK_KW_BOOL;
        break;
    case 6:
        if (memcmp(s, "double", 6) == 0) return TOK_KW_DOUBLE;
        if (memcmp(s, "signed", 6) == 0) return TOK_KW_SIGNED;
        if (memcmp(s, "struct", 6) == 0) return TOK_KW_STRUCT;
        if (memcmp(s, "static", 6) == 0) return TOK_KW_STATIC;
        if (memcmp(s, "extern", 6) == 0) return TOK_KW_EXTERN;
        if (memcmp(s, "inline", 6) == 0) return TOK_KW_INLINE;
        if (memcmp(s, "return", 6) == 0) return TOK_KW_RETURN;
        if (memcmp(s, "switch", 6) == 0) return TOK_KW_SWITCH;
        if (memcmp(s, "sizeof", 6) == 0) return TOK_KW_SIZEOF;
        break;
    case 7:
        if (memcmp(s, "typedef", 7) == 0) return TOK_KW_TYPEDEF;
        if (memcmp(s, "default", 7) == 0) return TOK_KW_DEFAULT;
        break;
    case 8:
        if (memcmp(s, "unsigned", 8) == 0) return TOK_KW_UNSIGNED;
        if (memcmp(s, "continue", 8) == 0) return TOK_KW_CONTINUE;
        if (memcmp(s, "restrict", 8) == 0) return TOK_KW_RESTRICT;
        if (memcmp(s, "register", 8) == 0) return TOK_KW_REGISTER;
        if (memcmp(s, "volatile", 8) == 0) return TOK_KW_VOLATILE;
        break;
    }
    return TOK_IDENT;
}

static int parse_escape(const char **pp, uint32_t line) {
    const char *p = *pp;
    char c = *p++;
    int val = 0;
    switch (c) {
    case 'n':  val = '\n'; break;
    case 'r':  val = '\r'; break;
    case 't':  val = '\t'; break;
    case '0':  val = '\0'; break;
    case '\\': val = '\\'; break;
    case '\'': val = '\''; break;
    case '"':  val = '"';  break;
    case 'a':  val = '\a'; break;
    case 'b':  val = '\b'; break;
    case 'f':  val = '\f'; break;
    case 'v':  val = '\v'; break;
    case 'x': {
        while (isxdigit((unsigned char)*p)) {
            int d = (*p >= '0' && *p <= '9') ? (*p - '0') :
                    (*p >= 'a' && *p <= 'f') ? (*p - 'a' + 10) : (*p - 'A' + 10);
            val = (val << 4) | d;
            p++;
        }
        break;
    }
    default:
        if (c >= '0' && c <= '7') {
            val = c - '0';
            for (int k = 0; k < 2 && *p >= '0' && *p <= '7'; k++) {
                val = (val << 3) | (*p++ - '0');
            }
        } else {
            cf_die((int)line, "invalid escape sequence \\%c", c);
        }
        break;
    }
    *pp = p;
    return val;
}

void cf_lex_and_preprocess(const char *src) {
    s_macro_count = 0;
    s_macro_pool_used = 0;
    memset(s_macro_head, 0, sizeof(s_macro_head));
    s_pp_out_pos  = 0;
    s_pp_line     = 0;
    s_line_map_n  = 0;
    memset(s_vhdr_seen, 0, sizeof(s_vhdr_seen));
    g_cf.tok_count = 0;
    g_cf.str_used  = 0;

    /* Built-in target identification macros */
    DEFINE_MACRO("__CFABRIC__", "1");
    if (g_cf.cli_flags & CLI_PIC) {
        DEFINE_MACRO("__PIC__", "2");
        DEFINE_MACRO("__pic__", "2");
    }
    if (g_cf.target_arch == ARCH_ARM64) {
        DEFINE_MACRO("__aarch64__", "1");
    } else if (g_cf.target_arch == ARCH_RV64) {
        DEFINE_MACRO("__riscv", "1");
        DEFINE_MACRO("__riscv_xlen", "64");
        if (g_cf.cli_flags & CLI_ZBB) DEFINE_MACRO("__riscv_zbb", "1");
    } else {
        DEFINE_MACRO("__x86_64__", "1");
    }

    /* Host OS macros are deliberately NOT defined: doing so makes third-party
     * code take its Apple/Windows paths and then fail on headers CFabric does
     * not virtualise (TIGR wants "TargetConditionals.h").  Nothing here needs
     * them -- the virtual headers pick their platform values at CFabric build
     * time, from the compiler's own __APPLE__.  The remaining consequence is
     * that a *self-hosted* CFabric would take the non-Darwin branches of its own
     * #ifdefs; the virtual <sys/stat.h> therefore aliases the Linux field names
     * onto Darwin's (see st_mtim below). */
    for (uint32_t i = 0; i < g_cf.cli_def_count; i++) {
        define_macro(cf_str_cstr(g_cf.cli_defs_name[i]),
                     cf_str_cstr(g_cf.cli_defs_val[i]), NULL, -1);
    }

    if (getenv("CF_JIT_TRACE")) fprintf(stderr, "[step] pp start\n");
    preprocess_text(src, 0, cf_str_cstr(g_cf.base_dir));
    if (getenv("CF_JIT_TRACE")) {
        fprintf(stderr, "[step] pp done, pp_len=%u\n", (unsigned)s_pp_out_pos);
    }
    g_cf.pp_buf[s_pp_out_pos] = '\0';
    g_cf.pp_len = s_pp_out_pos;

    if (getenv("CF_DUMP_PP")) {   /* debugging aid: text exactly as tokenized */
        FILE *df = fopen("/tmp/pp.txt", "w");
        if (df) { fputs(g_cf.pp_buf, df); fclose(df); }
    }

    /* Tokenize g_cf.pp_buf */
    const char *base = g_cf.pp_buf;
    const char *p    = base;
    /* `nl` counts newlines consumed from pp_buf; `line` is the ORIGINAL source
     * line the token sits on, recovered from the map the preprocessor built.
     * Without it every diagnostic in a file that uses #include is off by the
     * length of everything inlined before it. */
    uint32_t nl   = 0;
    uint32_t mi   = 0;
    uint32_t line = (s_line_map_n > 0) ? s_line_map[0].delta : 1u;

    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\v' || *p == '\f') {
            p++;
            continue;
        }
        if (*p == '\n') {
            nl++;
            while (mi + 1 < s_line_map_n && s_line_map[mi + 1].pp_line <= nl) mi++;
            line = (s_line_map_n > 0) ? (uint32_t)((int32_t)nl + s_line_map[mi].delta)
                                      : nl + 1u;
            p++;
            continue;
        }

        /* Identifiers & Keywords */
        if (is_ident_start(*p)) {
            const char *st = p;
            while (is_ident_char(*p)) p++;
            size_t len = (size_t)(p - st);
            /* C99 predefined identifiers.  __FILE__ is only ever used in
             * diagnostics here, so a single '?' keeps it usable without
             * threading a file name through the preprocessor. */
            if (len == 8 && memcmp(st, "__FILE__", 8) == 0) {
                uint32_t off = g_cf.str_used;
                g_cf.str_pool[g_cf.str_used++] = '?';
                g_cf.str_pool[g_cf.str_used++] = '\0';
                emit_tok(TOK_STR, 1, line, (int64_t)off);
                continue;
            }
            if (len == 8 && memcmp(st, "__LINE__", 8) == 0) {
                emit_tok(TOK_INT, 0, line, (int64_t)line);
                continue;
            }
            uint16_t kw = lookup_keyword(st, len);
            emit_tok(kw, (uint16_t)len, line, (int64_t)(st - base));
            continue;
        }

        /* Numeric literals (int or float) */
        if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
            const char *st = p;
            bool is_float = false;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                while (isxdigit((unsigned char)*p)) p++;
            } else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
                p += 2;
                while (*p == '0' || *p == '1') p++;
            } else {
                while (isdigit((unsigned char)*p)) p++;
                if (*p == '.') {
                    is_float = true;
                    p++;
                    while (isdigit((unsigned char)*p)) p++;
                }
                if (*p == 'e' || *p == 'E') {
                    is_float = true;
                    p++;
                    if (*p == '+' || *p == '-') p++;
                    while (isdigit((unsigned char)*p)) p++;
                }
            }
            if (is_float) {
                uint16_t is_f32 = 0;
                double dv = strtod(st, NULL);
                if (*p == 'f' || *p == 'F') {
                    is_f32 = 1;
                    p++;
                } else if (*p == 'l' || *p == 'L') {
                    p++;
                }
                int64_t bits = 0;
                memcpy(&bits, &dv, sizeof(double));
                emit_tok(TOK_FLOAT, is_f32, line, bits);
            } else {
                uint64_t uv = 0;
                if (st[0] == '0' && (st[1] == 'b' || st[1] == 'B')) {
                    for (const char *q = st + 2; q < p; q++) {
                        uv = (uv << 1) | (uint64_t)(*q - '0');
                    }
                } else {
                    uv = strtoull(st, NULL, 0);
                }
                uint16_t sfx = 0;
                while (*p == 'u' || *p == 'U' || *p == 'l' || *p == 'L') {
                    if (*p == 'u' || *p == 'U') sfx |= 1;
                    if (*p == 'l' || *p == 'L') sfx |= 2;
                    p++;
                }
                emit_tok(TOK_INT, sfx, line, (int64_t)uv);
            }
            continue;
        }

        /* Character literal */
        if (*p == '\'') {
            p++;
            int val = 0;
            if (*p == '\\') {
                p++;
                val = parse_escape(&p, line);
            } else if (*p) {
                val = (unsigned char)*p++;
            }
            if (*p != '\'') {
                cf_die((int)line, "unterminated character literal");
            }
            p++;
            emit_tok(TOK_CHAR, 1, line, (int64_t)val);
            continue;
        }

        /* String literal (automatically concatenates adjacent "..." "...") */
        if (*p == '"') {
            uint32_t off = g_cf.str_used;
            while (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    int ch;
                    if (*p == '\\') {
                        /* A backslash-newline inside a literal is line splicing
                         * (C99 5.1.1.2): it contributes no character. */
                        if (p[1] == '\n') { p += 2; line++; continue; }
                        p++;
                        ch = parse_escape(&p, line);
                    } else {
                        if (*p == '\n') line++;
                        ch = (unsigned char)*p++;
                    }
                    if (g_cf.str_used + 2 >= STR_POOL_SIZE) {
                        cf_die((int)line, "string literal pool overflow");
                    }
                    g_cf.str_pool[g_cf.str_used++] = (char)ch;
                }
                if (*p != '"') {
                    cf_die((int)line, "unterminated string literal");
                }
                p++;
                /* Skip whitespace to check for adjacent string literal */
                const char *look = p;
                uint32_t look_line = line;
                while (*look == ' ' || *look == '\t' || *look == '\r' || *look == '\n') {
                    if (*look == '\n') look_line++;
                    look++;
                }
                if (*look == '"') {
                    p = look;
                    line = look_line;
                }
            }
            uint32_t slen = g_cf.str_used - off;
            g_cf.str_pool[g_cf.str_used++] = '\0';
            emit_tok(TOK_STR, (uint16_t)slen, line, (int64_t)off);
            continue;
        }

        /* 3-char operators */
        if (p[0] == '.' && p[1] == '.' && p[2] == '.') { emit_tok(TOK_ELLIPSIS, 3, line, 0); p += 3; continue; }
        if (p[0] == '<' && p[1] == '<' && p[2] == '=') { emit_tok(TOK_LSHIFTEQ, 3, line, 0); p += 3; continue; }
        if (p[0] == '>' && p[1] == '>' && p[2] == '=') { emit_tok(TOK_RSHIFTEQ, 3, line, 0); p += 3; continue; }

        /* 2-char operators */
        if (p[0] == '-' && p[1] == '>') { emit_tok(TOK_ARROW,     2, line, 0); p += 2; continue; }
        if (p[0] == '+' && p[1] == '+') { emit_tok(TOK_INC,       2, line, 0); p += 2; continue; }
        if (p[0] == '-' && p[1] == '-') { emit_tok(TOK_DEC,       2, line, 0); p += 2; continue; }
        if (p[0] == '<' && p[1] == '<') { emit_tok(TOK_LSHIFT,    2, line, 0); p += 2; continue; }
        if (p[0] == '>' && p[1] == '>') { emit_tok(TOK_RSHIFT,    2, line, 0); p += 2; continue; }
        if (p[0] == '<' && p[1] == '=') { emit_tok(TOK_LE,        2, line, 0); p += 2; continue; }
        if (p[0] == '>' && p[1] == '=') { emit_tok(TOK_GE,        2, line, 0); p += 2; continue; }
        if (p[0] == '=' && p[1] == '=') { emit_tok(TOK_EQ,        2, line, 0); p += 2; continue; }
        if (p[0] == '!' && p[1] == '=') { emit_tok(TOK_NE,        2, line, 0); p += 2; continue; }
        if (p[0] == '&' && p[1] == '&') { emit_tok(TOK_LAND,      2, line, 0); p += 2; continue; }
        if (p[0] == '|' && p[1] == '|') { emit_tok(TOK_LOR,       2, line, 0); p += 2; continue; }
        if (p[0] == '+' && p[1] == '=') { emit_tok(TOK_PLUSEQ,    2, line, 0); p += 2; continue; }
        if (p[0] == '-' && p[1] == '=') { emit_tok(TOK_MINUSEQ,   2, line, 0); p += 2; continue; }
        if (p[0] == '*' && p[1] == '=') { emit_tok(TOK_STAREQ,    2, line, 0); p += 2; continue; }
        if (p[0] == '/' && p[1] == '=') { emit_tok(TOK_SLASHEQ,   2, line, 0); p += 2; continue; }
        if (p[0] == '%' && p[1] == '=') { emit_tok(TOK_PERCENTEQ, 2, line, 0); p += 2; continue; }
        if (p[0] == '&' && p[1] == '=') { emit_tok(TOK_AMPEQ,     2, line, 0); p += 2; continue; }
        if (p[0] == '|' && p[1] == '=') { emit_tok(TOK_PIPEEQ,    2, line, 0); p += 2; continue; }
        if (p[0] == '^' && p[1] == '=') { emit_tok(TOK_CARETEQ,   2, line, 0); p += 2; continue; }

        /* 1-char punctuation & operators */
        char c = *p++;
        switch (c) {
        case '(': emit_tok(TOK_LPAREN,  1, line, 0); break;
        case ')': emit_tok(TOK_RPAREN,  1, line, 0); break;
        case '{': emit_tok(TOK_LBRACE,  1, line, 0); break;
        case '}': emit_tok(TOK_RBRACE,  1, line, 0); break;
        case '[': emit_tok(TOK_LBRACK,  1, line, 0); break;
        case ']': emit_tok(TOK_RBRACK,  1, line, 0); break;
        case ';': emit_tok(TOK_SEMI,    1, line, 0); break;
        case ',': emit_tok(TOK_COMMA,   1, line, 0); break;
        case '.': emit_tok(TOK_DOT,     1, line, 0); break;
        case ':': emit_tok(TOK_COLON,   1, line, 0); break;
        case '?': emit_tok(TOK_QUEST,   1, line, 0); break;
        case '+': emit_tok(TOK_PLUS,    1, line, 0); break;
        case '-': emit_tok(TOK_MINUS,   1, line, 0); break;
        case '*': emit_tok(TOK_STAR,    1, line, 0); break;
        case '/': emit_tok(TOK_SLASH,   1, line, 0); break;
        case '%': emit_tok(TOK_PERCENT, 1, line, 0); break;
        case '&': emit_tok(TOK_AMP,     1, line, 0); break;
        case '|': emit_tok(TOK_PIPE,    1, line, 0); break;
        case '^': emit_tok(TOK_CARET,   1, line, 0); break;
        case '~': emit_tok(TOK_TILDE,   1, line, 0); break;
        case '!': emit_tok(TOK_BANG,    1, line, 0); break;
        case '=': emit_tok(TOK_ASSIGN,  1, line, 0); break;
        case '<': emit_tok(TOK_LT,      1, line, 0); break;
        case '>': emit_tok(TOK_GT,      1, line, 0); break;
        default:
            cf_die((int)line, "unexpected character '%c' (0x%02x)", c, (unsigned char)c);
        }
    }

    emit_tok(TOK_EOF, 0, line, 0);
}
