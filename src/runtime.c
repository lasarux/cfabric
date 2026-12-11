/* ============================================================================
 * CFabric — Dual-OS / Dual-ISA Runtime Fabric, W^X JIT Slab, Timer & dlsym FFI
 * ============================================================================ */
#include "cfabric_ir.h"
#if CF_FRONTEND_TS
#include "frontend/ts/ts_runtime.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <signal.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

/* CF_ABI_DARWIN (cfabric_ir.h) answers "is the host ABI Darwin?" -- the
 * same question the emitters ask, so there is one definition, not two. */

#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <libkern/OSCacheControl.h>
#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif
static mach_timebase_info_data_t g_timebase;
#else
#include <time.h>
#endif

/* Master static compiler state in .bss */
CFState g_cf;

/* --- JIT thread-local storage -------------------------------------------
 * The JIT data arena is shared by every thread, so a defined _Thread_local
 * needs a private copy per thread.  Each thread keeps one block per
 * compilation unit (keyed by that unit's data arena), allocated lazily on
 * first access; the tail is copied from the shared arena, which always holds
 * the initial image because JIT TLS accesses never write it. */
typedef struct JitTlsBlock {
    struct JitTlsBlock *next;
    uint8_t *unit;
    uint8_t *block;
    uint32_t size, generation;
} JitTlsBlock;

static _Thread_local JitTlsBlock *s_jit_tls_blocks;
static pthread_key_t s_jit_tls_key;
static pthread_once_t s_jit_tls_once = PTHREAD_ONCE_INIT;
static uint32_t s_jit_tls_generation;

void cf_jit_tls_invalidate(void) { s_jit_tls_generation++; }

static void jit_tls_release(void *value) {
    JitTlsBlock *entry = value;
    while (entry) {
        JitTlsBlock *next = entry->next;
        free(entry->block);
        free(entry);
        entry = next;
    }
}

static void jit_tls_key_init(void) {
    pthread_key_create(&s_jit_tls_key, jit_tls_release);
}

uint8_t *cf_jit_tls_addr(uint8_t *unit, uint32_t offset, uint32_t size) {
    pthread_once(&s_jit_tls_once, jit_tls_key_init);
    JitTlsBlock *entry = s_jit_tls_blocks;
    while (entry && entry->unit != unit) entry = entry->next;
    if (entry && entry->generation != s_jit_tls_generation) {
        free(entry->block);
        entry->block = NULL;
        entry->size = 0;
        entry->generation = s_jit_tls_generation;
    }
    if (!entry) {
        entry = calloc(1, sizeof(*entry));
        if (!entry) cf_die(0, "cannot allocate thread-local data");
        entry->unit = unit;
        entry->generation = s_jit_tls_generation;
        entry->next = s_jit_tls_blocks;
        s_jit_tls_blocks = entry;
        pthread_setspecific(s_jit_tls_key, entry);
    }
    uint32_t need = offset + size;
    if (need > entry->size) {
        uint8_t *block = realloc(entry->block, need);
        if (!block) cf_die(0, "cannot allocate thread-local data");
        memcpy(block + entry->size, unit + entry->size, need - entry->size);
        entry->block = block;
        entry->size = need;
    }
    return entry->block + offset;
}

void cf_grow_core_slots(IPCore *core) {
    if (core->slot_capacity == MAX_LOCALS) cf_die(0, "Flip-Flop slot overflow");
    uint16_t capacity = core->slot_capacity ? core->slot_capacity * 2 : 16;
    if (capacity > MAX_LOCALS) capacity = MAX_LOCALS;
    FlopSlot *slots = realloc(core->slots, capacity * sizeof(*slots));
    if (!slots) cf_die(0, "cannot grow Flip-Flop slot table");
    core->slots = slots;
    core->slot_capacity = capacity;
}

/* The input and preprocessor each start in a static buffer. Only buffers
 * that have moved to the heap can be passed to realloc.  Growth is opt-in:
 * by default an oversized source is rejected instead of allocating. */
char *cf_grow_source_buffer(char *buf, const char *initial, size_t *capacity) {
    if (!g_cf.allow_buffer_growth) return NULL;
    if (*capacity > SIZE_MAX / 2) return NULL;
    size_t next = *capacity * 2;
    char *grown;
    if (buf == initial) {
        grown = malloc(next);
        if (grown) memcpy(grown, buf, *capacity);
    } else {
        grown = realloc(buf, next);
    }
    if (grown) *capacity = next;
    return grown;
}

static int open_source(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: cannot open '%s'", path);
    }
    return fd;
}

/* Read into either the compiler's scratch buffer or a caller-owned buffer. */
static bool read_source(int fd, const char *path, char **buf, const char *initial, size_t *capacity) {
    size_t len = 0;
    const char *error = NULL;
    for (;;) {
        size_t room = *capacity - len;
        ssize_t n = read(fd, *buf + len, room < SRC_BUF_INITIAL_SIZE ? room : SRC_BUF_INITIAL_SIZE);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = "cannot read";
            break;
        }
        if (n == 0) break;
        len += (size_t)n;
        if (len == *capacity) {
            char *grown;
            if (*capacity < SRC_BUF_INITIAL_SIZE) {
                grown = realloc(*buf, SRC_BUF_INITIAL_SIZE);
                if (grown) *capacity = SRC_BUF_INITIAL_SIZE;
            } else {
                grown = cf_grow_source_buffer(*buf, initial, capacity);
            }
            if (!grown) {
                error = g_cf.allow_buffer_growth || *capacity < SRC_BUF_INITIAL_SIZE
                      ? "cannot grow source buffer while reading"
                      : "source exceeds the 1 MiB static buffer (use --grow-buffers)";
                break;
            }
            *buf = grown;
        }
    }
    if (error) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: %s '%s'", error, path);
        return false;
    }
    (*buf)[len] = '\0';
    return true;
}

char *cf_load_source_owned(const char *path) {
    int fd = open_source(path);
    if (fd < 0) return NULL;
    struct stat status;
    size_t capacity = SRC_BUF_INITIAL_SIZE;
    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && status.st_size >= 0 &&
        (uintmax_t)status.st_size < SIZE_MAX &&
        ((uintmax_t)status.st_size < capacity || g_cf.allow_buffer_growth))
        capacity = (size_t)status.st_size + 1;
    char *buf = malloc(capacity);
    if (!buf) snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: cannot allocate source '%s'", path);
    bool ok = buf && read_source(fd, path, &buf, NULL, &capacity);
    close(fd);
    if (ok) return buf;
    free(buf);
    return NULL;
}

/* The returned text is valid until the next file is loaded. */
const char *cf_load_source(const char *path) {
    static char initial[SRC_BUF_INITIAL_SIZE];
    static char *buf = initial;
    static size_t capacity = sizeof(initial);
    int fd = open_source(path);
    if (fd < 0) return NULL;
    bool ok = read_source(fd, path, &buf, initial, &capacity);
    close(fd);
    if (!ok) return NULL;

    /* Resolve quoted includes relative to the translation unit first. */
    const char *slash = strrchr(path, '/');
    size_t dir_len = slash ? (size_t)(slash - path) : 0;
    if (dir_len >= sizeof(g_cf.base_dir)) dir_len = sizeof(g_cf.base_dir) - 1;
    memcpy(g_cf.base_dir, path, dir_len);
    g_cf.base_dir[dir_len] = '\0';
    return buf;
}

/* How this process's own JIT slab is mapped:
 *   1 = MAP_JIT (Apple silicon: W^X is switched per thread by the platform
 *       toggle), 0 = plain anonymous mapping switched by mprotect.
 * The second form is what a *nested* JIT needs -- see cf_fabric_init().
 * Only the Darwin toggle path reads it; Linux always uses mprotect. */
#if CF_ABI_DARWIN
static int s_slab_is_mapjit = 1;
#endif

/* --- Parallel --link planning ---------------------------------------------
 * A parallel link runs one forked worker per batch of TUs.  fork() shares the
 * parent's mappings, but only MAP_SHARED writes are visible after the child
 * exits: the slab and the data arena are therefore MAP_SHARED when (and only
 * when) the CLI planned a parallel link before cf_fabric_init().  A slab that
 * is already mapped is left alone, so libcfabric callers keep the sequential
 * mapping. */
static int s_plan_tus;
static int s_plan_jobs;
static int s_slab_shared;

void cf_link_plan_set(int tus, int jobs) {
    s_plan_tus  = tus  > 0 ? tus  : 0;
    s_plan_jobs = jobs > 1 ? jobs : 1;
}

int cf_link_plan_jobs(void) { return s_plan_jobs; }
int cf_link_plan_tus(void)  { return s_plan_tus; }
int cf_link_slab_shared(void) { return s_slab_shared; }

static size_t cf_planned_slab_size(int *out_shared) {
    *out_shared = 0;
    if (s_plan_jobs <= 1 || s_plan_tus < 2) return JIT_BUF_SIZE;
    size_t need = (size_t)s_plan_tus * CF_LINK_CODE_SLICE + (1u << 20);
    if (need > CF_LINK_SLAB_MAX) return JIT_BUF_SIZE;/* fall back to serial */
    /* Any explicit parallel plan gets the shared mapping, even when the
     * ordinary 4 MB slab is big enough: --jobs N must mean the same thing on a
     * four-TU program as on Doom. */
    *out_shared = 1;
    return need < JIT_BUF_SIZE ? JIT_BUF_SIZE : need;
}

int cf_fabric_init(void) {
    if (g_cf.jit_slab_base != NULL) {
        return 0;
    }

    int slab_shared = 0;
    size_t slab_size = cf_planned_slab_size(&slab_shared);

#if CF_ABI_DARWIN
    /* Are we ourselves JIT-compiled (a self-hosted CFabric)?
     *
     * dladdr() answers this: emitted code is not part of any loaded image, so it
     * returns 0 for it.  That matters because the platform's write-protect
     * toggle is process-wide per thread: an inner write-enable would revoke
     * execute permission from the very code that is running, which is an
     * immediate SIGBUS.  mprotect has no such global state, so a nested JIT
     * takes a private mapping instead.
     *
     * A parallel-link slab is MAP_SHARED, which MAP_JIT rejects (EINVAL), so it
     * also takes the mprotect path and must not use the toggle. */
    Dl_info self_info;
    int have_self = dladdr((void *)(uintptr_t)&cf_fabric_init, &self_info);
    s_slab_is_mapjit = (have_self != 0) && !slab_shared;
#endif

    /* 1. Allocate the executable JIT fabric slab.  A parallel link reserves one
     * fixed code slice per TU; every other mode keeps the 4 MB slab. */
#if CF_ABI_DARWIN
    void *jit = mmap(NULL, slab_size,
                     s_slab_is_mapjit ? (PROT_READ | PROT_WRITE | PROT_EXEC)
                                      : (PROT_READ | PROT_WRITE),
                     (slab_shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANON |
                         (s_slab_is_mapjit ? MAP_JIT : 0), -1, 0);
#else
    void *jit = mmap(NULL, slab_size,
                     PROT_READ | PROT_WRITE,
                     (slab_shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANON, -1, 0);
#endif
    if (jit == MAP_FAILED) {
        return -1;
    }
    g_cf.jit_slab_base = (uint8_t *)jit;
    g_cf.jit_slab_cur  = (uint8_t *)jit;
    g_cf.jit_buf       = (uint8_t *)jit;
    g_cf.jit_slab_size = (uint32_t)slab_size;
    s_slab_shared      = slab_shared;

    /* 2. Allocate the lazy-paged global/static data arena.  Fork workers copy
     * string literals into it, so a parallel link needs MAP_SHARED here too. */
    void *data = mmap(NULL, DATA_ARENA_SIZE,
                      PROT_READ | PROT_WRITE,
                      (slab_shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANON, -1, 0);
    if (data == MAP_FAILED) {
        /* Roll the slab back out.  jit_slab_base is cf_fabric_init()'s
         * idempotency guard, so leaving it set here made every later call
         * return 0 with data_arena still NULL -- and OP_GLOB_ADDR then
         * computed NULL + offset, so the JIT'd program wrote to low memory. */
        munmap(jit, slab_size);
        g_cf.jit_slab_base = NULL;
        g_cf.jit_slab_cur  = NULL;
        g_cf.jit_buf       = NULL;
        g_cf.jit_slab_size = 0;
        s_slab_shared      = 0;
        return -1;
    }
    g_cf.data_arena = (uint8_t *)data;

    if (getenv("CF_JIT_TRACE")) {
#if CF_ABI_DARWIN
        fprintf(stderr, "[jit] slab=%p data_arena=%p (%s; own code %s)\n",
                (void *)g_cf.jit_slab_base, (void *)g_cf.data_arena,
                s_slab_is_mapjit ? "MAP_JIT + toggle" : "private + mprotect",
                have_self ? "in a loaded image" : "JIT-compiled");
#else
        fprintf(stderr, "[jit] slab=%p data_arena=%p (mprotect)\n",
                (void *)g_cf.jit_slab_base, (void *)g_cf.data_arena);
#endif
    }
#if defined(__APPLE__)
    mach_timebase_info(&g_timebase);
#endif
    return 0;
}

/* Is the slab currently writable?  cf_die() uses this to put W^X back before
 * unwinding: an error raised mid-emit longjmps straight out of cf_compile(),
 * skipping the cf_fabric_exec_enable() that the normal path pairs with the
 * cf_fabric_write_enable() above the emitter. */
static int s_write_on;

/* Shared (parallel --link) slab protection, so the per-TU write-enable does not
 * pay an mprotect: 0 = RW, 1 = RX.  The mapping is RW when the workers start
 * and RX after the parent links; a later compile in the same process flips it
 * back. */
static int s_slab_rx;

void cf_fabric_write_enable(void) {
#if CF_ABI_DARWIN
    /* A MAP_JIT slab is switched by the platform toggle -- mprotect cannot make
     * it executable afterwards (empirically: the code then faults on entry).  A
     * private slab (nested JIT) must not use the toggle at all, because it is
     * process-wide per thread. */
    if (s_slab_is_mapjit) {
        pthread_jit_write_protect_np(0);
        s_write_on = 1;
        return;
    }
#endif
    size_t slab_sz = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    if (s_slab_shared) {
        if (s_slab_rx) {
            if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_WRITE) != 0) {
                cf_die(0, "mprotect(RW) failed: %s", strerror(errno));
            }
            s_slab_rx = 0;
        }
        s_write_on = 1;
        return;
    }
    if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_WRITE) != 0) {
        cf_die(0, "mprotect(RW) failed: %s", strerror(errno));
    }
    s_write_on = 1;
}

void cf_fabric_exec_enable(void) {
#if CF_ABI_DARWIN
    if (s_slab_is_mapjit) {
        pthread_jit_write_protect_np(1);
        s_write_on = 0;
        return;
    }
#endif
    size_t slab_sz = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    if (s_slab_shared) {
        if (!s_slab_rx) {
            if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_EXEC) != 0) {
                cf_die(0, "mprotect(RX) failed: %s", strerror(errno));
            }
            s_slab_rx = 1;
        }
        s_write_on = 0;
        return;
    }
    if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_EXEC) != 0) {
        cf_die(0, "mprotect(RX) failed: %s", strerror(errno));
    }
    s_write_on = 0;
}

void cf_fabric_flush_icache(void *ptr, size_t len) {
#if CF_ABI_DARWIN && (defined(__aarch64__) || defined(__riscv))
    /* Split I/D caches: the written range has to be invalidated, and Darwin's
     * call is the platform one.  It is declared by <libkern/OSCacheControl.h>
     * above for a native build and by the virtual <unistd.h> for a
     * CFabric-compiled one. */
    sys_icache_invalidate(ptr, len);
#elif defined(__aarch64__) || defined(__riscv)
    __builtin___clear_cache((char *)ptr, (char *)ptr + len);
#else
    (void)ptr;
    (void)len;
#endif
}

uint32_t cf_jit_capacity(void) {
    /* jit_buf is the slab base for the CLI and for link mode, but an advanced
     * cursor in library mode (cf_compile keeps earlier functions live by moving
     * the cursor forward).  The emitters index from jit_buf, so what they may
     * write is whatever is left to the end of the slab. */
    if (!g_cf.jit_slab_base || !g_cf.jit_buf) return JIT_BUF_SIZE;
    uint32_t slab_size = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    size_t off = (size_t)(g_cf.jit_buf - g_cf.jit_slab_base);
    if (off >= (size_t)slab_size) return 0;
    return (uint32_t)((size_t)slab_size - off);
}

uint32_t cf_grow_object_buffer(uint32_t used, uint32_t additional) {
    uint32_t capacity = cf_jit_capacity();
    uint64_t required = (uint64_t)used + additional;
    if (required <= capacity) return capacity;
    if (!(g_cf.cli_flags & CLI_HOSTED_OBJ) || g_cf.lib_mode || cf_link_active() ||
        s_slab_shared || !g_cf.jit_slab_base || g_cf.jit_buf != g_cf.jit_slab_base ||
        g_cf.jit_slab_cur != g_cf.jit_slab_base || used > capacity || required > INT32_MAX)
        return capacity;

    uint32_t next = capacity;
    while (next < required) next = next <= INT32_MAX / 2 ? next * 2 : INT32_MAX;
    /* Standalone object instructions carry relocations and can move as bytes. */
    void *buffer = mmap(NULL, next, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (buffer == MAP_FAILED) return capacity;
    memcpy(buffer, g_cf.jit_buf, used);
    munmap(g_cf.jit_slab_base, g_cf.jit_slab_size);
#if CF_ABI_DARWIN
    if (s_slab_is_mapjit) {
        pthread_jit_write_protect_np(1);
        s_slab_is_mapjit = 0;
    }
#endif
    g_cf.jit_slab_base = g_cf.jit_slab_cur = g_cf.jit_buf = buffer;
    g_cf.jit_slab_size = next;
    return next;
}

int64_t cf_now_ns(void) {
#if defined(__APPLE__)
    uint64_t t = mach_absolute_time();
    return (int64_t)((t * g_timebase.numer) / g_timebase.denom);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

/* ============================================================================
 * Fork-Join Parallel Loop Runtime (zero malloc, zero dependency)
 *
 * The frontend lowers an eligible `for` loop into an outlined core
 *     void __cf_par_N(int64 chunk, int64 nchunks, void *ctx)
 * and a call here. Workers pull chunk indices from a shared counter so that a
 * slower efficiency core cannot stall the performance cores on a static split,
 * and the calling thread participates as a worker to save one spawn.
 * ============================================================================ */
#define CF_PAR_MAX_THREADS  64
#define CF_PAR_MIN_PER_THR  16   /* below this, run the region inline */

static pthread_t      s_par_tids[CF_PAR_MAX_THREADS];
static pthread_mutex_t s_par_lock = PTHREAD_MUTEX_INITIALIZER;      /* region owner */
static pthread_mutex_t s_par_next_lock = PTHREAD_MUTEX_INITIALIZER; /* chunk ticket */

static struct {
    cf_par_fn fn;
    int64_t   nchunks;
    void     *ctx;
} s_par_job;

/* The ticket counter and the nesting state used to be `atomic_int` and
 * `_Thread_local`.  Both are C11, and a mutex is all this needs: the counter is a
 * single int incremented between chunks (never held across user code), and the
 * nesting check is already answered by s_par_lock -- a thread that is inside a
 * region either owns the lock or watches someone else own it, so its trylock
 * fails either way and the nested region runs inline. */
static int s_par_next;
static int s_par_cap;     /* 0 = use all online CPUs */

void cf_set_par_threads(int n) { s_par_cap = (n > 0) ? n : 0; }

int cf_hw_threads(void) {
    static int s_cached = 0;
    if (s_par_cap > 0) return s_par_cap;
    if (s_cached > 0) return s_cached;
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    s_cached = (n > 0) ? (int)n : 4;
    if (s_cached > CF_PAR_MAX_THREADS) s_cached = CF_PAR_MAX_THREADS;
    return s_cached;
}

static int cf_par_take_chunk(void) {
    pthread_mutex_lock(&s_par_next_lock);
    int c = s_par_next++;
    pthread_mutex_unlock(&s_par_next_lock);
    return c;
}

static void *cf_par_worker(void *arg) {
    (void)arg;
    for (;;) {
        int c = cf_par_take_chunk();
        if ((int64_t)c >= s_par_job.nchunks) break;
        s_par_job.fn((int64_t)c, s_par_job.nchunks, s_par_job.ctx);
    }
    return NULL;
}

void cf_run_parallel(cf_par_fn fn, int nchunks, void *ctx, int64_t trips) {
    if (!fn || nchunks <= 0) return;

    /* Too little work to pay for a spawn: run inline. */
    int hw = cf_hw_threads();
    int nt  = (int)(trips / CF_PAR_MIN_PER_THR);
    if (nt > nchunks) nt = nchunks;
    if (nt > hw)      nt = hw;
    if (nt <= 1) {
        for (int c = 0; c < nchunks; c++) fn((int64_t)c, (int64_t)nchunks, ctx);
        return;
    }
    /* A region is already running -- this thread is inside it (owner), or
     * another host thread is (nested region from a caller).  Degrade to inline
     * rather than deadlock or spawn a second wave. */
    if (pthread_mutex_trylock(&s_par_lock) != 0) {
        for (int c = 0; c < nchunks; c++) fn((int64_t)c, (int64_t)nchunks, ctx);
        return;
    }

    s_par_job.fn      = fn;
    s_par_job.nchunks = nchunks;
    s_par_job.ctx     = ctx;
    s_par_next        = 0;   /* no worker from the previous region is alive */

    int spawned = 0;
    for (int i = 0; i < nt - 1; i++) {
        if (pthread_create(&s_par_tids[spawned], NULL, cf_par_worker, NULL) == 0) spawned++;
    }
    cf_par_worker(NULL);                     /* the calling thread works too */
    for (int i = 0; i < spawned; i++) pthread_join(s_par_tids[i], NULL);

    pthread_mutex_unlock(&s_par_lock);
}

void cf_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (line > 0) {
        int n = g_cf.diagnostic_file ?
            snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: %s:%d: ", g_cf.diagnostic_file, line) :
            snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: line %d: ", line);
        if (n < 0) n = 0;
        if ((size_t)n < sizeof(g_cf.last_err)) {
            vsnprintf(g_cf.last_err + n, sizeof(g_cf.last_err) - (size_t)n, fmt, ap);
        }
    } else {
        int n = snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: ");
        if (n < 0) n = 0;
        if ((size_t)n < sizeof(g_cf.last_err)) {
            vsnprintf(g_cf.last_err + n, sizeof(g_cf.last_err) - (size_t)n, fmt, ap);
        }
    }
    va_end(ap);
    g_cf.diagnostic_file = NULL;

    if (g_cf.lib_mode) {
        /* An error raised while the emitter holds the slab writable would
         * otherwise unwind past cf_fabric_exec_enable(), leaving the whole
         * mapping write-only (Linux: no PROT_EXEC, so the next call into any
         * already-compiled function faults; Darwin: the MAP_JIT toggle left
         * off, i.e. a W^X violation).  Put it back before unwinding. */
        if (s_write_on) cf_fabric_exec_enable();
        longjmp(g_cf.err_jmpbuf, 1);
    }
    fprintf(stderr, "%s\n", g_cf.last_err);
    exit(1);
}

void cf_add_include_dir(const char *dir) {
    static size_t capacity;
    if (g_cf.inc_dir_count == capacity) {
        size_t next = capacity ? capacity * 2 : 8;
        if (next > INT32_MAX || next > SIZE_MAX / sizeof(*g_cf.inc_dirs))
            cf_die(0, "too many include search paths");
        char **dirs = realloc(g_cf.inc_dirs, next * sizeof(*dirs));
        if (!dirs) cf_die(0, "cannot grow include search paths");
        g_cf.inc_dirs = dirs;
        capacity = next;
    }
    char *copy = strdup(dir);
    if (!copy) cf_die(0, "cannot save include search path");
    g_cf.inc_dirs[g_cf.inc_dir_count++] = copy;
}

static void *load_glib_library(bool gobject, int line) {
    const char *setting = gobject ? "CFABRIC_GOBJECT" : "CFABRIC_GLIB";
    const char *library = gobject ? "GObject" : "GLib";
    const char *path = getenv(setting);
    if (path && *path) {
        void *handle = dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
        if (!handle) cf_die(line, "cannot load %s from '%s': %s", library, path, dlerror());
        return handle;
    }
#ifdef __APPLE__
    const char *names[] = {
        gobject ? "libgobject-2.0.0.dylib" : "libglib-2.0.0.dylib",
        gobject ? "/opt/homebrew/lib/libgobject-2.0.0.dylib" : "/opt/homebrew/lib/libglib-2.0.0.dylib",
    };
#else
    const char *names[] = {
        gobject ? "libgobject-2.0.so.0" : "libglib-2.0.so.0",
        gobject ? "libgobject-2.0.so" : "libglib-2.0.so",
    };
#endif
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        void *handle = dlopen(names[i], RTLD_LAZY | RTLD_GLOBAL);
        if (handle) return handle;
    }
    cf_die(line, "%s is required for this call; set %s to its shared library", library, setting);
}

void cf_load_host_runtime_libraries(uint32_t libraries, int line) {
    static void *glib, *gobject;
    if ((libraries & CF_RUNTIME_GLIB) && !glib) glib = load_glib_library(false, line);
    if ((libraries & CF_RUNTIME_GOBJECT) && !gobject) gobject = load_glib_library(true, line);
}

void cf_load_runtime_libraries(uint32_t libraries, int line) {
    if ((g_cf.cli_flags & (CLI_HOSTED | CLI_VERILOG | CLI_BARE_METAL)) ||
        g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS) return;
    cf_load_host_runtime_libraries(libraries, line);
}

static void *cf_resolve_internal(const char *name, int loud) {
    /* 0. Link mode: only the program's *own* symbols may bind at emit time.
     *
     * Binding to the host here is wrong for a multi-translation-unit program: a
     * reference to a symbol that a *later* translation unit defines would bind
     * to the host's copy of that name instead, and the link would silently mix
     * two programs.  Self-hosting CFabric is what exposed it -- every cf_*
     * internal resolved to the running compiler's own copy, so the JIT'd
     * compiler shared the host's g_cf and overwrote the host's code.
     *
     * Everything not yet published becomes a relocation, and cf_link_finalize()
     * resolves it from the link table, falling back to the host for libc.  A
     * miss here is therefore normal, not an error, so nothing is printed. */
    if (cf_link_active() && !cf_link_resolving()) {
        return cf_link_lookup(name);
    }

    /* 1. Check host-registered symbols from cf_add_symbol() */
    for (uint32_t i = 0; i < g_cf.user_sym_count; i++) {
        if (strcmp(g_cf.user_syms[i].name, name) == 0) {
            return g_cf.user_syms[i].addr;
        }
    }
    /* 2. Fast pre-bound table for common libc functions (avoids cold dlsym overhead!) */
    if (strcmp(name, "printf")   == 0) return (void *)(uintptr_t)&printf;
    if (strcmp(name, "fprintf")  == 0) return (void *)(uintptr_t)&fprintf;
    if (strcmp(name, "snprintf") == 0) return (void *)(uintptr_t)&snprintf;
    if (strcmp(name, "puts")     == 0) return (void *)(uintptr_t)&puts;
    if (strcmp(name, "putchar")  == 0) return (void *)(uintptr_t)&putchar;
    if (strcmp(name, "malloc")   == 0) return (void *)(uintptr_t)&malloc;
    if (strcmp(name, "calloc")   == 0) return (void *)(uintptr_t)&calloc;
    if (strcmp(name, "realloc")  == 0) return (void *)(uintptr_t)&realloc;
    if (strcmp(name, "free")     == 0) return (void *)(uintptr_t)&free;
    if (strcmp(name, "getenv")   == 0) return (void *)(uintptr_t)&getenv;
    if (strcmp(name, "memcpy")   == 0) return (void *)(uintptr_t)&memcpy;
    if (strcmp(name, "memmove")  == 0) return (void *)(uintptr_t)&memmove;
    if (strcmp(name, "memset")   == 0) return (void *)(uintptr_t)&memset;
    if (strcmp(name, "memcmp")   == 0) return (void *)(uintptr_t)&memcmp;
    if (strcmp(name, "strlen")   == 0) return (void *)(uintptr_t)&strlen;
    if (strcmp(name, "strcmp")   == 0) return (void *)(uintptr_t)&strcmp;
    /* Darwin binds the standard streams under their libc-specific names. */
    if (strcmp(name, "stdin")    == 0) return (void *)(uintptr_t)&stdin;
    if (strcmp(name, "stdout")   == 0) return (void *)(uintptr_t)&stdout;
    /* Support JIT sources that declare errno as an extern variable. */
    if (strcmp(name, "errno") == 0) return (void *)(uintptr_t)&errno;
    if (strcmp(name, "stderr")   == 0) return (void *)(uintptr_t)&stderr;
    if (strcmp(name, "fopen")    == 0) return (void *)(uintptr_t)&fopen;
    if (strcmp(name, "fread")    == 0) return (void *)(uintptr_t)&fread;
    if (strcmp(name, "fwrite")   == 0) return (void *)(uintptr_t)&fwrite;
    if (strcmp(name, "fclose")   == 0) return (void *)(uintptr_t)&fclose;
    /* Bind the libc entry points selected by the same headers as the layout. */
    if (strcmp(name, "stat")     == 0) return (void *)(uintptr_t)&stat;
    if (strcmp(name, "fstat")    == 0) return (void *)(uintptr_t)&fstat;
    if (strcmp(name, "readdir")  == 0) return (void *)(uintptr_t)&readdir;
    if (strcmp(name, "signal")   == 0) return (void *)(uintptr_t)&signal;
    if (strcmp(name, "exit")     == 0) return (void *)(uintptr_t)&exit;
    if (strcmp(name, "atexit")   == 0) return (void *)(uintptr_t)&atexit;
    if (strcmp(name, "cf_run_parallel") == 0) return (void *)(uintptr_t)&cf_run_parallel;
#if CF_FRONTEND_TS
    if (strncmp(name, "__cf_ts_", sizeof("__cf_ts_") - 1) == 0) {
        void *address = cf_ts_resolve_runtime(name);
        if (address) return address;
    }
#endif

    /* 3. Dynamic lookup in host libc/libSystem/libm via dlsym */
    void *sym = dlsym(RTLD_DEFAULT, name);
    if (sym != NULL) {
        return sym;
    }
    if (cf_uses_arm_quad() && name[0] == '_' && name[1] == '_' && strstr(name, "tf")) {
        static void *libgcc;
        if (!libgcc) libgcc = dlopen("libgcc_s.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (libgcc && (sym = dlsym(libgcc, name))) return sym;
    }
    if (loud) fprintf(stderr, "cf_resolve: MISS '%s'\n", name);
    return NULL;
}

void *cf_resolve_extern(const char *name) { return cf_resolve_internal(name, 1); }

/* Link mode: a miss is not (yet) an error -- a later translation unit may
 * define the symbol, so the reference is recorded as a relocation instead. */
void *cf_resolve_extern_quiet(const char *name) { return cf_resolve_internal(name, 0); }



/* ============================================================================
 * Multi-translation-unit link state (separate compilation)
 *
 * Each input is compiled on its own: its code is appended to the JIT slab at
 * g_cf.jit_base_off, its data to the arena at g_cf.data_base.  A reference to a
 * symbol that this TU neither defines nor finds in libc becomes a relocation
 * (an address immediate left at zero) and is patched once every TU
 * has published its symbols.
 * ========================================================================== */
#define CF_LINK_MAX_SYMS   8192
#define CF_LINK_MAX_RELOCS 16384
#define CF_LINK_MAX_INITS  1024
/* Bucket count for the symbol index; a power of two so the hash can be masked. */
#define CF_LINK_HASH_BUCKETS CF_LINK_MAX_SYMS

typedef struct { char name[CF_IDENT_SIZE]; uint32_t value; uint32_t body_value; uint8_t is_code; } CfLinkSym;
typedef struct { uint32_t patch_off; char name[CF_IDENT_SIZE]; } CfLinkReloc;

typedef struct {
    CfLinkSym   syms[CF_LINK_MAX_SYMS];
    uint32_t    sym_count;
    /* FNV-1a index over syms[]: sym_head[b] is entry index + 1 (0 = empty) and
     * sym_next chains entries that share a bucket.  Chains are prepended, so a
     * bucket lists indices in descending order and the *last* match is the
     * lowest index -- exactly what the linear scans below returned.  The index
     * lives in here on purpose: cf_link_begin()'s memset is its reset, so it
     * cannot outlive the table it describes. */
    uint32_t    sym_head[CF_LINK_HASH_BUCKETS];
    uint32_t    sym_next[CF_LINK_MAX_SYMS];
    uint32_t    sym_indexed;   /* entries already hashed */
    CfLinkReloc relocs[CF_LINK_MAX_RELOCS];
    uint32_t    reloc_count;
    uint32_t    inits[CF_LINK_MAX_INITS];
    uint32_t    init_count;
    uint32_t    data_end;      /* next free byte in the data arena */
    int         active;
} CfLinkState;

static CfLinkState s_link;

void cf_link_begin(void) {
    g_cf.jit_unit_data = NULL;
    memset(&s_link, 0, sizeof(s_link));
    s_link.active = 1;
}

/* Leave link mode.  The symbol/reloc tables are deliberately kept (cf_link_get_fn
 * and friends read them after cf_link_files returns); only the mode bit is
 * cleared.  This must run on EVERY exit from cf_link_files -- including the
 * cf_die longjmp -- because cf_compile() keys four things off cf_link_active():
 * whether to restore W^X and flush the icache, which jit_base_off to start at,
 * whether an unresolved extern becomes a relocation or a direct dlsym, and
 * where OP_STR_ADDR resolves.  Leaving it set made a cf_compile() *after* a
 * link skip the W^X transition entirely, emit `blr` to address 0 for any
 * extern it could not resolve, and read string literals from the wrong place. */
void cf_link_end(void) { s_link.active = 0; }

int cf_link_active(void) { return s_link.active; }

uint32_t cf_link_data_end(void) { return s_link.data_end; }
uint32_t cf_link_reloc_count(void) { return s_link.reloc_count; }
void cf_link_set_data_end(uint32_t end) { s_link.data_end = end; }

/* CF_LINK_TRACE gates a per-symbol trace, so it must not cost a getenv() per
 * symbol; read it once per process. */
static int link_trace_enabled(void) {
    static int cached = -1;
    if (cached < 0) cached = getenv("CF_LINK_TRACE") != NULL;
    return cached;
}

void cf_link_add_sym(const char *name, int is_code, uint32_t value, uint32_t body_value) {
    /* Dropping the symbol here used to be silent: the program's own definition
     * never entered the table, so a later reference fell through to the host
     * dlsym() and bound to whatever same-named libc/Host symbol existed -- or
     * was reported as undefined. */
    if (s_link.sym_count >= CF_LINK_MAX_SYMS)
        cf_die(0, "too many link symbols (max %d)", CF_LINK_MAX_SYMS);
    CfLinkSym *sy = &s_link.syms[s_link.sym_count++];
    memset(sy, 0, sizeof(*sy));
    snprintf(sy->name, sizeof(sy->name), "%s", name);
    sy->is_code = (uint8_t)(is_code ? 1 : 0);
    sy->value   = value;
    sy->body_value = body_value;
    if (link_trace_enabled()) fprintf(stderr, "sym %u %s %d %u\n", value, name, is_code, body_value);
}

static uint32_t link_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h;
}

/* Hash any symbols published since the previous lookup.  Lookups run during
 * emit, interleaved with the per-TU cf_link_add_sym() calls, so the index is
 * built lazily rather than at insert time. */
static void link_index_sync(void) {
    for (uint32_t i = s_link.sym_indexed; i < s_link.sym_count; i++) {
        uint32_t b = link_hash(s_link.syms[i].name) & (CF_LINK_HASH_BUCKETS - 1);
        s_link.sym_next[i] = s_link.sym_head[b];
        s_link.sym_head[b] = i + 1;
    }
    s_link.sym_indexed = s_link.sym_count;
}

/* Lowest index whose name matches; code_only skips data symbols.  Returns -1. */
static int link_find(const char *name, int code_only) {
    link_index_sync();
    int found = -1;
    for (uint32_t e = s_link.sym_head[link_hash(name) & (CF_LINK_HASH_BUCKETS - 1)];
         e; e = s_link.sym_next[e - 1]) {
        const CfLinkSym *sy = &s_link.syms[e - 1];
        if (strcmp(sy->name, name) == 0 && (!code_only || sy->is_code))
            found = (int)(e - 1);   /* keep scanning: last hit is the lowest index */
    }
    return found;
}

void *cf_link_lookup(const char *name) {
    int i = link_find(name, 0);
    if (i < 0) return NULL;
    return s_link.syms[i].is_code
         ? (void *)(g_cf.jit_buf + s_link.syms[i].value)
         : (void *)(g_cf.data_arena + s_link.syms[i].value);
}

/* Layout-independent lookup for the Windows image writer.  A code symbol's
 * offset is within the text blob; a data symbol's offset is within the data
 * arena. */
int cf_link_lookup_off(const char *name, int *is_code, uint32_t *offset) {
    int i = link_find(name, 0);
    if (i < 0) return 0;
    if (is_code) *is_code = s_link.syms[i].is_code;
    if (offset) *offset = s_link.syms[i].value;
    return 1;
}

/* Entry point *after* the prologue (the backend's tail-call target).  Used by
 * the debugger hook to stop once the frame is laid out. */
void *cf_link_lookup_body(const char *name) {
    int i = link_find(name, 1);
    if (i < 0) return NULL;
    return (void *)(g_cf.jit_buf + s_link.syms[i].body_value);
}

void cf_link_record_reloc(uint32_t patch_off, const char *name) {
    if (s_link.reloc_count >= CF_LINK_MAX_RELOCS) {
        cf_die(0, "link: too many relocations (max %d)", CF_LINK_MAX_RELOCS);
    }
    CfLinkReloc *r = &s_link.relocs[s_link.reloc_count++];
    r->patch_off = patch_off;
    snprintf(r->name, sizeof(r->name), "%s", name);
}

/* Read-only views of the link tables, used by the parallel linker to import a
 * forked worker's symbols and relocations.  The structs themselves stay private
 * to this file. */
uint32_t cf_link_sym_count(void) { return s_link.sym_count; }

void cf_link_sym_get(uint32_t i, char *name, size_t cap,
                     int *is_code, uint32_t *value, uint32_t *body_value) {
    if (i >= s_link.sym_count) { name[0] = '\0'; return; }
    const CfLinkSym *sy = &s_link.syms[i];
    size_t n = strlen(sy->name);
    if (n >= cap) n = cap - 1;
    memcpy(name, sy->name, n);
    name[n] = '\0';
    if (is_code) *is_code = sy->is_code;
    if (value) *value = sy->value;
    if (body_value) *body_value = sy->body_value;
}

void cf_link_reloc_get(uint32_t i, uint32_t *patch_off, char *name, size_t cap) {
    if (i >= s_link.reloc_count) { name[0] = '\0'; if (patch_off) *patch_off = 0; return; }
    const CfLinkReloc *r = &s_link.relocs[i];
    size_t n = strlen(r->name);
    if (n >= cap) n = cap - 1;
    memcpy(name, r->name, n);
    name[n] = '\0';
    if (patch_off) *patch_off = r->patch_off;
}

void cf_link_note_init(uint32_t jit_off) {
    /* One entry per TU that has a global-initializer core.  Skipping one left
     * that TU's globals zero-initialised with no diagnostic. */
    if (s_link.init_count >= CF_LINK_MAX_INITS)
        cf_die(0, "too many translation units with global initializers (max %d)",
               CF_LINK_MAX_INITS);
    s_link.inits[s_link.init_count++] = jit_off;
}

/* Patch the 4-insn movz/movk sequence that a_mov_imm64 emitted with a zero
 * immediate.  Same encoding the backend's AFIX_CORE_MOV64 uses. */
static void link_patch_mov64(uint32_t off, uint64_t addr) {
    for (int k = 0; k < 4; k++) {
        uint32_t insn = 0;
        memcpy(&insn, g_cf.jit_buf + off + (uint32_t)k * 4u, 4);
        insn |= (uint32_t)((addr >> (k * 16)) & 0xFFFFu) << 5;
        memcpy(g_cf.jit_buf + off + (uint32_t)k * 4u, &insn, 4);
    }
}

/* Set while cf_link_finalize() is patching: the host fallback must be available
 * then, even though the link is still active. */
static int s_link_resolving;
int cf_link_resolving(void) { return s_link_resolving; }

/* Resolve every recorded reference and patch it.  Returns the number of
 * symbols that are still undefined (0 = the program is fully linked). */
int cf_link_finalize(void) {
    int64_t fin_t0 = cf_now_ns();
    int unresolved = 0;
    struct { uint64_t addr; uint32_t off; } veneers[512];
    uint32_t veneer_cnt = 0;
    if (g_cf.target_arch == ARCH_ARM64 && s_link.reloc_count > 0) {
        cf_fabric_write_enable();
    }
    s_link_resolving = 1;   /* allow the host fallback for libc symbols */
    for (uint32_t i = 0; i < s_link.reloc_count; i++) {
        CfLinkReloc *r = &s_link.relocs[i];
        void *addr = cf_link_lookup(r->name);
        if (!addr) addr = cf_resolve_extern_quiet(r->name);
        if (!addr) {
            fprintf(stderr, "cfabric: undefined symbol '%s'\n", r->name);
            unresolved++;
            continue;
        }
        uint64_t value = (uint64_t)(uintptr_t)addr;
        if (g_cf.target_arch == ARCH_X64 || g_cf.target_arch == ARCH_RV64) {
            /* Both record the address of a plain 8-byte immediate slot: an
             * absolute imm64 for x86-64, the literal loaded by auipc+ld on RV64. */
            memcpy(g_cf.jit_buf + r->patch_off, &value, sizeof(value));
        } else {
            uint32_t insn0 = 0;
            memcpy(&insn0, g_cf.jit_buf + r->patch_off, 4);
            if ((insn0 & 0xFC000000u) == 0x94000000u) {
                intptr_t delta = (intptr_t)value - (intptr_t)(g_cf.jit_buf + r->patch_off);
                if (delta < -0x08000000LL || delta >= 0x08000000LL || (delta & 3) != 0) {
                    uint32_t voff = UINT32_MAX;
                    for (uint32_t v = 0; v < veneer_cnt; v++) {
                        if (veneers[v].addr == value) { voff = veneers[v].off; break; }
                    }
                    if (voff == UINT32_MAX) {
                        if (g_cf.jit_len + 20u > cf_jit_capacity()) {
                            cf_die(0, "ARM64 link veneer overflow");
                        }
                        voff = g_cf.jit_len;
                        for (int k = 0; k < 4; k++) {
                            uint32_t mov = (k == 0 ? 0xD2800010u : 0xF2800010u) |
                                           ((uint32_t)k << 21) |
                                           (((uint32_t)(value >> (k * 16)) & 0xFFFFu) << 5);
                            memcpy(g_cf.jit_buf + g_cf.jit_len, &mov, 4);
                            g_cf.jit_len += 4;
                        }
                        uint32_t br = 0xD61F0200u; /* br x16 */
                        memcpy(g_cf.jit_buf + g_cf.jit_len, &br, 4);
                        g_cf.jit_len += 4;
                        if (veneer_cnt < 512) {
                            veneers[veneer_cnt].addr = value;
                            veneers[veneer_cnt].off  = voff;
                            veneer_cnt++;
                        }
                    }
                    delta = (intptr_t)(g_cf.jit_buf + voff) - (intptr_t)(g_cf.jit_buf + r->patch_off);
                }
                uint32_t bl = 0x94000000u | (((uint32_t)delta >> 2) & 0x03FFFFFFu);
                memcpy(g_cf.jit_buf + r->patch_off, &bl, 4);
            } else {
                link_patch_mov64(r->patch_off, value);
            }
        }
    }
    s_link_resolving = 0;
    if (link_trace_enabled()) {
        fprintf(stderr, "[link] finalize %.3f ms, %u symbols, %u relocs\n",
                (double)(cf_now_ns() - fin_t0) / 1e6,
                s_link.sym_count, s_link.reloc_count);
    }
    return unresolved;
}

void cf_link_run_inits(void) {
    for (uint32_t i = 0; i < s_link.init_count; i++) {
        void (*fn)(void) = (void (*)(void))(void *)(g_cf.jit_buf + s_link.inits[i]);
        fn();
    }
}

uint32_t cf_link_init_count(void) { return s_link.init_count; }
uint32_t cf_link_init_at(uint32_t i) { return i < s_link.init_count ? s_link.inits[i] : 0u; }
