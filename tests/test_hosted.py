#!/usr/bin/env python3
"""The hosted surface: POSIX declarations that must match the platform ABI.

`<unistd.h>`, `<fcntl.h>`, `<sys/stat.h>`, `<sys/time.h>`, `<sys/mman.h>`, `<dlfcn.h>`,
`<pthread.h>` and `<setjmp.h>` are declared by the compiler itself, because
unknown system headers are ignored -- nothing would tell you a prototype is
missing until the code failed.

Declarations describe an ABI, so this test *runs* them and compares against
clang:

  * file I/O, stat field offsets and timestamps, and the timeval layout;
  * mmap/mprotect/munmap over a page of anonymous memory;
  * a pthread mutex around a shared counter from two threads;
  * setjmp/longjmp thrown through nested frames and caught.

Native only: wasm has no host libc, and bare-metal/Verilog reject extern calls.
"""
import os
import platform
import re
import signal
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")

SOURCE = r"""
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <string.h>
#include <inttypes.h>
#include <dirent.h>
#include <limits.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <setjmp.h>

static long g_counter;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_once_calls;
static jmp_buf g_jb;

static void call_once(void) { g_once_calls++; }

#if defined(__CFABRIC__) && defined(__aarch64__)
static volatile _Atomic(unsigned long) attempts;
static int payload;
static unsigned published;

static void *count_atomic(void *arg) {
    for (int i = 0; i < 10000; i++) __atomic_fetch_add(&(attempts), 1, __ATOMIC_RELAXED);
    return arg;
}

static void *publish(void *arg) {
    payload = 42;
    __atomic_store_n(&published, 1, __ATOMIC_RELEASE);
    return arg;
}

static int check_atomics(void) {
    _Atomic signed char narrow;
    narrow = -3;
    if (narrow++ != -3 || ++narrow != -1 || (narrow += 2) != 1) return 1;
    int data[3] = {0, 7, 9};
    int * _Atomic cursor = data;
    if (cursor++ != data || *cursor != 7) return 1;
    unsigned short s;
    __atomic_store_n(&s, 11, __ATOMIC_RELEASE);
    if (__atomic_fetch_sub(&s, 2, __ATOMIC_ACQ_REL) != 11 ||
        __atomic_load_n(&s, __ATOMIC_ACQUIRE) != 9) return 1;
    unsigned char byte = 0;
    unsigned int word = 0;
    unsigned long long quad = 0;
    __atomic_store_n(&byte, 3, 0);
    __atomic_store_n(&word, 8, 3);
    __atomic_store_n(&quad, 9000000000ULL, 3);
    if (__atomic_load_n(&byte, 0) != 3 || __atomic_load_n(&word, 2) != 8 ||
        __atomic_load_n(&quad, 2) != 9000000000ULL) return 1;
    unsigned int expected = 0;
    if (__atomic_compare_exchange_n(&word, &expected, 9u, 0, 4, 2) || expected != 8 ||
        !__atomic_compare_exchange_n(&word, &expected, 9u, 0, 3, 0)) return 1;
    pthread_t a, b;
    if (pthread_create(&a, 0, count_atomic, 0) || pthread_create(&b, 0, count_atomic, 0) ||
        pthread_join(a, 0) || pthread_join(b, 0)) return 1;
    if (attempts != 20000 || pthread_create(&a, 0, publish, 0)) return 1;
    while (!__atomic_load_n(&published, __ATOMIC_ACQUIRE)) {}
    return payload != 42 || pthread_join(a, 0);
}
#endif

static void *bump(void *arg) {
    (void)arg;
    for (int i = 0; i < 1000; i++) {
        pthread_mutex_lock(&g_lock);
        g_counter++;
        pthread_mutex_unlock(&g_lock);
    }
    return 0;
}

static void deep(int n) { if (n == 0) longjmp(g_jb, 77); deep(n - 1); }

int main(void) {
    if (!stdin) return 1;
    int channel[2];
    if (pipe(channel) || write(channel[1], "x", 1) != 1) return 1;
#ifdef F_SETNOSIGPIPE
    printf("F_SETNOSIGPIPE=%d\n", F_SETNOSIGPIPE);
#endif
    fd_set readers;
    FD_ZERO(&readers);
    FD_SET(channel[0], &readers);
    FD_SET(FD_SETSIZE - 1, &readers);
    if (!FD_ISSET(FD_SETSIZE - 1, &readers)) return 1;
    FD_CLR(FD_SETSIZE - 1, &readers);
    struct timeval no_wait = {0, 0};
    if (select(channel[0] + 1, &readers, 0, 0, &no_wait) != 1 ||
        !FD_ISSET(channel[0], &readers)) return 1;
    close(channel[0]);
    close(channel[1]);
    printf("fd_set=%zu/%zu\n", sizeof(readers), _Alignof(fd_set));
    pthread_key_t key;
    if (pthread_once(&g_once, call_once) || pthread_once(&g_once, call_once) ||
        g_once_calls != 1 || pthread_key_create(&key, 0) ||
        pthread_setspecific(key, &g_once_calls) ||
        pthread_getspecific(key) != &g_once_calls || pthread_key_delete(key)) return 1;
    pthread_mutexattr_t lock_attrs;
    pthread_mutex_t recursive;
    if (pthread_mutexattr_init(&lock_attrs) ||
        pthread_mutexattr_settype(&lock_attrs, PTHREAD_MUTEX_RECURSIVE) ||
        pthread_mutex_init(&recursive, &lock_attrs) || pthread_mutexattr_destroy(&lock_attrs) ||
        pthread_mutex_lock(&recursive) || pthread_mutex_trylock(&recursive) ||
        pthread_mutex_unlock(&recursive) || pthread_mutex_unlock(&recursive) ||
        pthread_mutex_destroy(&recursive) || pthread_cond_signal(&g_cond) ||
        pthread_cond_destroy(&g_cond)) return 1;
    printf("pthread=%zu/%zu %zu/%zu %zu/%zu\n",
           sizeof(pthread_mutex_t), _Alignof(pthread_mutex_t),
           sizeof(pthread_cond_t), _Alignof(pthread_cond_t),
           sizeof(pthread_mutexattr_t), _Alignof(pthread_mutexattr_t));
    sigset_t signal_set;
    if (sigemptyset(&signal_set) || sigaddset(&signal_set, SIGUSR1) ||
        sigismember(&signal_set, SIGUSR1) != 1) return 1;
    printf("sigset_t=%zu/%zu\n", sizeof(signal_set), _Alignof(sigset_t));
    wchar_t wide[5];
    char narrow[5];
    if (mbstowcs(wide, "abcd", 5) != 4 || wcslen(wide) != 4 ||
        wcstombs(narrow, wide, 5) != 4 || strcmp(narrow, "abcd")) return 1;
    printf("wchar_t=%zu/%zu %d\n", sizeof(wchar_t), _Alignof(wchar_t), (wchar_t)-1 > 0);
#if defined(__CFABRIC__) && defined(__aarch64__)
    if (check_atomics()) return 1;
#endif
    const char *path = "cf_hosted_surface.tmp";
    const char *msg = "hello,host";
    size_t len = strlen(msg);
    long total = 0;

    /* write, then check the size the kernel reports */
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0) { printf("open-w failed\n"); return 1; }
    if (write(fd, msg, len) != (long)len) { printf("write failed\n"); return 1; }
    if (ftruncate(fd, (off_t)len) || fsync(fd)) return 1;
    close(fd);

    struct stat st;
    if (stat(path, &st) != 0) { printf("stat failed\n"); return 1; }
    if (!S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode) ||
        (st.st_mode & S_IFMT) != S_IFREG || (unsigned long)UINT_MAX != 4294967295UL) return 1;
    total += st.st_size;                       /* must be len, via the layout */
#ifdef __APPLE__
#define MTIME st_mtimespec
#else
#define MTIME st_mtim
#endif
#define STAT_OFFSET(f) ((const char *)&st.f - (const char *)&st)
    printf("stat=%zu/%zu %td %td %td %td\n", sizeof(st), _Alignof(struct stat),
           STAT_OFFSET(st_ino), STAT_OFFSET(st_mode), STAT_OFFSET(st_size), STAT_OFFSET(MTIME));
    if (st.st_mtime <= 0 || st.st_mtime != st.MTIME.tv_sec) return 1;

    /* read it back */
    char buf[32];
    fd = open(path, O_RDONLY);
    long n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n != (long)len) { printf("read failed\n"); return 1; }
    buf[n] = 0;
    total += n;
    total += (strcmp(buf, msg) == 0) ? 1 : 0;
    FILE *stream = fopen(path, "r");
    struct stat stream_stat;
    if (!stream || fstat(fileno(stream), &stream_stat) ||
        stream_stat.st_size != st.st_size || stream_stat.st_mtime != st.st_mtime ||
        fgets(buf, sizeof(buf), stream) != buf || strcmp(buf, msg)) return 1;
    fclose(stream);

    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd)) || chdir(cwd)) return 1;
    DIR *dir = opendir(".");
    if (!dir) return 1;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && strcmp(entry->d_name, path)) {}
    if (!entry || !entry->d_ino) return 1;
    printf("dirent=%zu/%zu %zu %td\n", sizeof(*entry), _Alignof(struct dirent),
           sizeof(entry->d_name), entry->d_name - (char *)entry);
    if (closedir(dir)) return 1;
    unlink(path);

    char scratch[] = "cf_hosted_XXXXXX";
    mode_t original_mask = umask(077);
    int temp = mkstemp(scratch);
    mode_t active_mask = umask(original_mask);
    if (temp < 0 || close(temp) || unlink(scratch) || active_mask != 077) return 1;
    printf("mode_t=%zu\n", sizeof(mode_t));
    printf("sem_t=%zu/%zu %d\n", sizeof(sem_t), _Alignof(sem_t), SEM_FAILED == NULL);

    struct timeval now;
    if (gettimeofday(&now, 0) || now.tv_sec <= 0 || now.tv_usec < 0 ||
        now.tv_usec >= 1000000 || sleep(0)) return 1;
    printf("timeval=%zu/%zu %zu %zu\n", sizeof(now), _Alignof(struct timeval),
           sizeof(now.tv_sec), sizeof(now.tv_usec));
    time_t instant = 1700000000;
    struct { struct tm value; long guard; } local;
    local.guard = 1234;
    if (localtime_r(&instant, &local.value) != &local.value || local.guard != 1234) return 1;
    printf("tm=%zu/%zu %d-%d-%d %d:%d:%d %ld\n", sizeof(local.value), _Alignof(struct tm),
           local.value.tm_year, local.value.tm_mon, local.value.tm_mday, local.value.tm_hour,
           local.value.tm_min, local.value.tm_sec, local.value.tm_gmtoff);
    printf("format=%" PRIx64 " %" PRIu64 " %" PRId64 "\n",
           (uint64_t)0x123456789abULL, (uint64_t)st.st_size, (int64_t)-42);

    /* anonymous mapping, then make it executable and drop it */
    void *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) { printf("mmap failed\n"); return 1; }
    memset(m, 0x5a, 4096);
    total += ((unsigned char *)m)[4095] == 0x5a ? 1 : 0;
    if (mprotect(m, 4096, PROT_READ) != 0) { printf("mprotect failed\n"); return 1; }
    total += munmap(m, 4096) == 0 ? 1 : 0;

    /* a mutex from PTHREAD_MUTEX_INITIALIZER, used from two threads */
    pthread_t a, b;
    pthread_create(&a, 0, bump, 0);
    pthread_create(&b, 0, bump, 0);
    pthread_join(a, 0);
    pthread_join(b, 0);
    total += g_counter == 2000 ? 1 : 0;

    /* throw through 50 frames and catch */
    int r = setjmp(g_jb);
    if (r == 0) deep(50);
    total += r == 77 ? 1 : 0;

    printf("surface=%ld\n", total);
    return 0;
}
"""


def run(cmd, cwd=None):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=300)


def check_atomic_diagnostics(directory):
    for expr, diagnostic in (
        ("__atomic_load_n(&value, 3)", "invalid atomic memory order"),
        ("(__atomic_store_n(&value, 1, 2), 0)", "invalid atomic memory order"),
        ("__atomic_compare_exchange_n(&value, &expected, 1, 0, 5, 3)", "invalid atomic memory order"),
        ("__atomic_compare_exchange_n(&value, &expected, 1, 0, 3, 2)", "failure order exceeds"),
    ):
        source = f"int main(void) {{ int value = 0, expected = 0; return {expr}; }}"
        result = run([CF, "--arch=arm64", "--emit-only", "-e", source], directory)
        assert result.returncode == 1 and diagnostic in result.stderr, result
    if platform.machine() in ("arm64", "aarch64"):
        source = ("int main(void) { unsigned long long value = 0;"
                  "return __atomic_load_n((unsigned int *)((char *)&value + 1), 0); }")
        result = run([CF, "-e", source], directory)
        assert result.returncode == -signal.SIGTRAP and "misaligned atomic address" in result.stderr, result


def check_gc_functions(directory):
    if sys.platform not in ("darwin", "linux") or platform.machine() not in (
            "arm64", "aarch64", "x86_64", "riscv64"):
        return
    prefix = "_" if sys.platform == "darwin" else ""
    src = os.path.join(directory, "gc.c")
    binary = os.path.join(directory, "gc")
    with open(src, "w") as f:
        f.write("""
            #include <string.h>

            static __attribute__((noinline)) int add_one(int n) { return n + 1; }
            static __attribute__((noinline)) int tail(int n) { return add_one(n); }
            static int double_value(int n) { return 2 * n; }
            int (*callback)(int) = double_value;

            int unused_leaf(void) { return 99; }
            int unused_path(void) { return unused_leaf(); }
            int unused_callback(int n) { return n + 3; }
            int (*unused_pointer)(int) = unused_callback;

            static __attribute__((noinline)) int dispatch(int n) {
                static void *targets[] = {&&fail, &&ok};
                goto *targets[n];
            fail:
                return 1;
            ok:
                return 0;
            }

            int keep_me(void) {
                char buffer[64];
                memset(buffer, 0, sizeof buffer);
                return 42;
            }

            int main(void) {
                char buffer[64];
                memset(buffer, 1, sizeof buffer);
                return callback(tail(20)) != 42 || dispatch(1);
            }
        """)

    def build_and_inspect(*args, extra=()):
        result = run([CF, *args, "-o", binary, src, *extra], directory)
        assert result.returncode == 0, result
        result = run([binary], directory)
        assert result.returncode == 0, result
        result = run(["nm", binary], directory)
        assert result.returncode == 0, result
        symbols = (line.split()[-1] for line in result.stdout.splitlines() if line)
        return {symbol[len(prefix):].split("@", 1)[0] for symbol in symbols if symbol.startswith(prefix)}

    unused = {"unused_leaf", "unused_path", "unused_callback", "unused_pointer"}
    baseline = build_and_inspect(f"-Wl,-u,{prefix}main")
    assert unused | {"keep_me"} <= baseline, baseline
    for opt in ("-O0", "-O2"):
        symbols = build_and_inspect(opt, "--gc-functions")
        assert not (unused | {"keep_me"}) & symbols, symbols
        assert "memset" in symbols, symbols
        symbols = build_and_inspect(opt, "--gc-functions", f"-Wl,-u,{prefix}keep_me")
        assert "keep_me" in symbols and not unused & symbols, symbols
    extra = os.path.join(directory, "gc-extra.c")
    with open(extra, "w") as f:
        f.write("int unused_translation_unit(void) { return 1; }\n")
    symbols = build_and_inspect("--gc-functions", extra=(extra,))
    assert "unused_translation_unit" not in symbols, symbols
    symbols = build_and_inspect("--gc-functions", "--keep-function=keep_me", extra=(extra,))
    assert "keep_me" in symbols and not unused & symbols, symbols


def check_gc_inprocess(directory):
    source = """
        static __attribute__((noinline)) int dependency(void) { return 7; }
        static int retain(void) { return dependency(); }
        static int retain_unused(void) { return 9; }
        int main(void) { return 0; }
    """
    result = run([CF, "-O2", "--gc-functions", "--keep-function=retain",
                  "--netlist", "--emit-only", "-e", source], directory)
    assert result.returncode == 0, result
    assert "IP Core: retain (" in result.stderr, result
    assert "IP Core: dependency (" in result.stderr, result
    assert "IP Core: retain_unused (" not in result.stderr, result

    a = os.path.join(directory, "gc-link-main.c")
    b = os.path.join(directory, "gc-link-library.c")
    with open(a, "w") as f:
        f.write("""
            extern int answer(int);
            static int (*entry)(int) = answer;
            int main(void) { return entry(40) != 42; }
        """)
    with open(b, "w") as f:
        f.write("""
            extern int absent_link_symbol(int);
            static int used(int x) { return x + 2; }
            static int (*live_pointer)(int) = used;
            static int unused(int x) { return absent_link_symbol(x); }
            int (*discarded_pointer)(int) = unused;
            int answer(int x) { return live_pointer(x); }
        """)
    for jobs in (1, 2):
        result = run([CF, "--gc-functions", "--link", f"--jobs={jobs}", a, b], directory)
        assert result.returncode == 0, result
    result = run([CF, "--gc-functions", "--keep-function=unused", "--link", a, b], directory)
    assert result.returncode != 0 and "absent_link_symbol" in result.stderr, result


def main():
    print("\n=== Hosted surface (POSIX declarations against the real ABI) ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric not built")
        return 0
    with tempfile.TemporaryDirectory() as td:
        check_atomic_diagnostics(td)
        check_gc_functions(td)
        check_gc_inprocess(td)
        src = os.path.join(td, "hosted.c")
        open(src, "w").write(SOURCE)

        ref = os.path.join(td, "ref")
        r = run(["clang", "-O1", "-o", ref, src])
        if r.returncode != 0:
            print("  [FAIL] clang rejected the test source: %s"
                  % (r.stderr or "").strip()[:300])
            return 1
        want = run([ref], td).stdout.strip()

        r = run([CF, src], td)
        got = r.stdout.strip()
        if r.returncode != 0 or got != want:
            print("  [FAIL] cfabric: rc=%d got=%r want=%r err=%r"
                  % (r.returncode, got, want, (r.stderr or "").strip()[:300]))
            return 1
        print("  [PASS] %s (matches clang)" % got)

        if sys.platform == "linux":
            with open(src, "w") as f:
                f.write("""
                    #include <semaphore.h>
                    int main(void) {
                        struct { sem_t sem; unsigned long guard; } state;
                        state.guard = 1234;
                        if (sem_init(&state.sem, 0, 0) || sem_post(&state.sem) ||
                            sem_wait(&state.sem) || sem_destroy(&state.sem)) return 1;
                        return state.guard != 1234;
                    }
                """)
            r = run([CF, src], td)
            if r.returncode != 0:
                print(f"  [FAIL] semaphore lifecycle: {r.stderr.strip()[:300]}")
                return 1

        # A symbol that exists nowhere must be reported, not called through 0.
        bad = os.path.join(td, "missing.c")
        open(bad, "w").write("extern int not_a_real_symbol_xyz(int);\n"
                             "int main(void) { return not_a_real_symbol_xyz(1); }\n")
        r = run([CF, bad], td)
        if r.returncode == 0 or "not_a_real_symbol_xyz" not in (r.stderr + r.stdout):
            print("  [FAIL] an unresolvable extern was not diagnosed: rc=%d %r"
                  % (r.returncode, (r.stderr or "").strip()[:200]))
            return 1
        print("  [PASS] an unresolvable extern is diagnosed, not called through 0")
    return 0


if __name__ == "__main__":
    sys.exit(main())
