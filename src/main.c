/* ============================================================================
 * CFabric — Dual-ISA (ARM64 & x86-64) CLI Driver, Netlist/Disasm Dumper & Stats
 * Usage:
 *   ./cfabric [options] <file.c|file.s> [prog_args...]
 *   ./cfabric [options] -e "<c_code>"
 * Options:
 *   --arch=arm64|x64  Select target ISA (defaults to host ISA)
 *   --netlist         Dump synthesized FPGA circuit netlist
 *   --disasm          Dump raw emitted machine-code hex bytes/words
 *   --stats           Print synthesis, optimization, compile & execution telemetry
 *   --verilog         Emit synthesizable Verilog-2001 HLS RTL (-o out.v or stdout)
 *   --bare-metal      Emit bootable bare-metal kernel (-o kernel.bin / kernel.elf)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "frontend/frontend.h"
#include "arch/object.h"
#include "arch/i8086_enc.h"
#if CF_FRONTEND_VALA
#include "frontend/vala/cli.h"
#endif
#if CF_FRONTEND_V
#include "cf_vec.h"
#include "frontend/v/cbridge.h"
#endif
#include "pkgconfig/pkgconfig.h"
#include "link.h"
#include "util.h"

static CfLanguage g_language = CF_LANG_AUTO;
static bool g_verilog_tb = false;

static CfLanguage input_language(const char *path) {
    if (g_language != CF_LANG_AUTO) return g_language;
    return cf_frontend_detect((g_cf.cli_flags & CLI_INLINE_CODE) ? NULL : path);
}
#include "cfabric.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <limits.h>

#define GPU_DEVICE_HEAP_BYTES (1024u * 1024u)
#include <unistd.h>
#include <sys/stat.h>
#include "binopt/binopt.h"

#if defined(__linux__) || defined(__APPLE__)
#define CF_HOSTED_POSIX 1
#include <limits.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;
#endif

static bool path_ends_with(const char *path, const char *suffix) {
    if (!path) return false;
    size_t n = strlen(path), m = strlen(suffix);
    return n >= m && strcmp(path + n - m, suffix) == 0;
}

static bool i8086_exe_path(const char *path) {
    return path_ends_with(path, ".exe") || path_ends_with(path, ".EXE");
}

static const char *arch_label(int arch) {
    if (arch == ARCH_ARM64) return "ARM64";
    if (arch == ARCH_X86)   return g_cf.target_cpu == CF_CPU_X86_I686 ? "i686" : "i386";
    if (arch == ARCH_RV64)  return "RV64";
    if (arch == ARCH_XTENSA) return "Xtensa/ESP32";
    if (arch == ARCH_Z80)    return "Z80";
    if (arch == ARCH_6502)   return "6502";
    if (arch == ARCH_M68K)   return "68000";
    if (arch == ARCH_I8086)  return "8086/MS-DOS";
    if (arch == ARCH_PDP11)  return "PDP-11";
    if (arch == ARCH_CUDA)  return "CUDA/PTX";
    if (arch == ARCH_HIP)   return "HIP/ROCm";
    if (arch == ARCH_METAL) return "Metal/MSL";
    return "x86-64";
}

static bool is_ignored_option(const char *arg) {
    /* Accept these build-system flags as intentional no-ops. In particular,
     * dependency flags do not write depfiles and codegen uses its normal settings. */
    static const char *const ignored[] = {
        "-MD", "-MMD", "-MP",
        "-g", "-w", "-pipe",
        "-fno-common", "-fvisibility=hidden", "-fwrapv",
        /* Freestanding bare-metal builds: CFabric always compiles without a
         * hosted runtime, and its own codegen already omits frame pointers and
         * stack protectors where it chooses. */
        "-ffreestanding", "-fno-builtin", "-fomit-frame-pointer",
        "-fno-stack-protector", "-fno-unwind-tables",
        "-fno-asynchronous-unwind-tables", "-fno-ident",
        "-fno-pic", "-fno-pie", "-fno-plt", "-fno-exceptions",
        "-fdata-sections", "-ffunction-sections",
        "-m32", "-mno-red-zone", "-mno-sse", "-mno-sse2", "-mno-mmx",
        "-mno-80387", "-mstackrealign", "-fshort-wchar",
    };
    /* Leave -Wl,..., -Wa,..., and -Wp,... to their respective drivers. */
    if (!strncmp(arg, "-W", 2) && (!arg[2] || arg[3] != ',')) return true;
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        if (strcmp(arg, ignored[i]) == 0) return true;
    }
    return false;
}

static void dump_disasm(void) {
    fprintf(stderr, "=== Emitted %s Bitstream (%u bytes) ===\n",
            arch_label(g_cf.target_arch), g_cf.jit_len);
    if (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_RV64) {
        for (uint32_t off = 0; off + 4 <= g_cf.jit_len; off += 4) {
            uint32_t w = 0;
            memcpy(&w, g_cf.jit_buf + off, 4);
            fprintf(stderr, "  %04x: %08x\n", off, w);
        }
    } else {
        for (uint32_t off = 0; off < g_cf.jit_len; off += 16) {
            fprintf(stderr, "  %04x:", off);
            for (uint32_t j = 0; j < 16 && off + j < g_cf.jit_len; j++) {
                fprintf(stderr, " %02x", g_cf.jit_buf[off + j]);
            }
            fprintf(stderr, "\n");
        }
    }
}

static void print_usage(void) {
    fprintf(stderr,
        "CFabric — Quad-target (ARM64, x86-64, RISC-V 64 & wasm32) C99 Compiler & Micro-JIT\n"
        "Usage: cfabric [options] <file.c|file.s> [prog_args...]\n"
        "       cfabric [options] -e \"<c_code>\"\n"
        "Options:\n"
        "  --arch=arm64|x64|rv64|wasm  Target ISA (default: %s)\n"
        "  --arch=i686|i386          32-bit IA-32 (i686 adds cmov/bswap/fcmov)\n"
        "  --cpu=i686|i386           IA-32 instruction level\n"
        "  --target=x86_64-windows   Cross-compile Windows x64 (PE32+/COFF)\n"
        "  --os=windows              Target the Windows ABI (use with --arch=x64)\n"
        "  --arch=xtensa           ESP32/S2/S3 (Xtensa LX6/LX7); requires --bare-metal\n"
        "  --arch=z80              Zilog Z80 (CP/M .COM, ZX Spectrum .SNA, MSX1 .ROM)\n"
        "  --arch=6502             MOS 6502 (C64 .prg, Apple II .a2, Apple I .a1/.mon)\n"
        "  --arch=8086             Intel 8086 MS-DOS real-mode .COM (run in DOSBox)\n"
        "  --arch=pdp11            Digital PDP-11 raw image (DL11 console, 01000)\n"
        "  --gpu=cuda|hip|metal    Emit PTX, HIP C or MSL kernel source (in-process)\n"
        "  --gpu-dump=<path>       Write GPU source to a file (default: stdout or -o)\n"
        "  --gpu-run               Launch the emitted kernel in-process and print args[255]\n"
        "  --gpu-arg=<int>         Kernel argument (repeatable, up to 16)\n"
        "  --gpu-threads=<N>       Threads per kernel launch (default: 1)\n"
        "  --gpu-persistent-dump   Emit the persistent kernel form (testing)\n"
        "  --gpu-auto-loop         Rewrite simple counted loops as per-thread GPU work\n"
        "  --gpu-kernel=<name>     Emit only that kernel function (skip host main)\n"
        "  --lang=<name>          Select frontend (auto by extension, asm for assembly)\n"
        "  --pkg <name>           Resolve compiler and linker flags from a .pc package\n"
        "  --version              Print the CFabric version and host ISA\n"
        "  --zbb                  RV64: use Zbb (cpop/ctz) instead of SWAR sequences\n"
        "  --density              Prefer compact encodings (Xtensa .n, RV64 RVC, x86 rel8/imm8)\n"
        "  --wasm-names           wasm: emit the \"name\" section (debug symbols)\n"
        "  --netlist              Print synthesized FPGA circuit netlist\n"
        "  --timing[=<ns>]        Print static timing (longest/shortest path) per IP core\n"
        "  --disasm               Dump emitted machine-code hex bitstream\n"
        "  --stats                Print compile/run telemetry\n"
        "  --checked              Verify the restricted C subset before emitting code\n"
        "  --overflow-checks      Check C integer arithmetic and conversions\n"
        "  --tforth-unsafe        Allow raw extern declarations in Typed Forth\n"
        "  --tforth-direct        Lower the supported Typed Forth subset directly\n"
        "  --emit-only            Compile and emit, then stop before running (native)\n"
        "  --link a.c b.s ...     Compile each file separately and link them (native or Windows x64)\n"
        "  --jobs[=N]             Compile TUs concurrently for hosted links and --link\n"
        "  --gc-functions        Discard unreachable functions from generated programs\n"
        "  --keep-function=NAME  Keep a function and its dependencies with --gc-functions\n"
        "  --parallel[=N]         Split eligible loops across N threads (default: all CPUs)\n"
        "  --par-unroll[=N]       Force spatial unroll (N lanes, no threads; testing)\n"
        "  --verilog              Emit Verilator-clean Verilog-2001 RTL\n"
        "  --bare-metal           Emit bootable bare-metal kernel (-o path)\n"
        "  --exe                  Emit a native executable or Windows x64 PE32+ (default: a.out / a.exe)\n"
        "  -c                     Emit an ELF, Mach-O, or Windows x64 COFF object\n"
        "  -shared                Link a native shared library (default: a.out)\n"
        "  -dynamiclib            macOS: Alias for -shared\n"
        "  -dynamic               macOS: Use dynamic linking\n"
        "  <object> ...           Link native objects and libraries into an executable\n"
        "  -M [-MT target]       Print C source and header dependencies as a make rule\n"
        "  -fPIC                  Enable the PIC macros for hosted output\n"
        "  --grow-buffers         Allow larger sources, headers, and label tables (default: static)\n"
        "  -o <path>              Output path (before source, or after it in an output mode)\n"
        "  -I <dir>               Add #include search directory\n"
        "  -D NAME[=VAL]          Define macro\n",
        HOST_ARCH == ARCH_ARM64 ? "arm64" : (HOST_ARCH == ARCH_RV64 ? "rv64" : "x64"));
    cf_frontend_help_topics();
}

static bool link_option_has_arg(const char *arg) {
#ifdef __APPLE__
    if (strcmp(arg, "-install_name") == 0) return true;
#endif
    return strcmp(arg, "-L") == 0 || strcmp(arg, "-l") == 0 || strcmp(arg, "-Xlinker") == 0 ||
           strcmp(arg, "-T") == 0;
}

static bool is_link_option(const char *arg) {
#ifdef __APPLE__
    if (!strcmp(arg, "-dynamic") || !strcmp(arg, "-install_name")) return true;
#endif
    return !strncmp(arg, "-l", 2) || !strncmp(arg, "-L", 2) || !strncmp(arg, "-Wl,", 4) ||
           !strncmp(arg, "--defsym=", 9) || !strncmp(arg, "--keep-section=", 15) ||
           !strcmp(arg, "--gc-sections") ||
           !strcmp(arg, "--no-warn-rwx-segments") || !strcmp(arg, "-T") ||
           !strcmp(arg, "-Xlinker") || !strcmp(arg, "-pthread") || !strcmp(arg, "-rdynamic") ||
           !strcmp(arg, "-nostdlib") || !strcmp(arg, "-nodefaultlibs") || !strcmp(arg, "-pie") ||
           !strcmp(arg, "-no-pie") || !strcmp(arg, "-static") || !strcmp(arg, "-s");
}

static bool is_shared_option(const char *arg) {
#ifdef __APPLE__
    if (strcmp(arg, "-dynamiclib") == 0) return true;
#endif
    return strcmp(arg, "-shared") == 0;
}

static bool is_link_artifact(const char *arg) {
    const char *name = strrchr(arg, '/');
    name = name ? name + 1 : arg;
    const char *suffix = strrchr(name, '.');
    return suffix && (!strcmp(suffix, ".o") || !strcmp(suffix, ".a") || !strcmp(suffix, ".dylib") ||
                      !strcmp(suffix, ".so") || strstr(name, ".so."));
}

static bool source_suffix(const char *path, const char *extension) {
    const char *suffix = strrchr(path, '.');
    return suffix && !strcasecmp(suffix, extension);
}

#if CF_FRONTEND_VALA
static bool uses_vala_source(char *const inputs[], int count) {
    for (int i = 0; i < count; i++) {
        const char *input = inputs[i];
        if (link_option_has_arg(input)) i++;
        else if (input[0] != '-' && !is_link_artifact(input) && input_language(input) == CF_LANG_VALA)
            return true;
    }
    return false;
}
#endif

static void add_define(const char *definition) {
    if (!definition || g_cf.cli_def_count >= 64) return;
    const char *eq = strchr(definition, '=');
    size_t length = eq ? (size_t)(eq - definition) : strlen(definition);
    uint32_t index = g_cf.cli_def_count++;
    if (length >= sizeof(g_cf.cli_defs_name[index])) length = sizeof(g_cf.cli_defs_name[index]) - 1;
    memcpy(g_cf.cli_defs_name[index], definition, length);
    g_cf.cli_defs_name[index][length] = '\0';
    snprintf(g_cf.cli_defs_val[index], sizeof(g_cf.cli_defs_val[index]), "%s", eq ? eq + 1 : "1");
}

static void configure_packages(void) {
    if (!g_cf.packages) return;
    cf_pkg_config_resolve(g_cf.packages);
    size_t count;
    char *const *flags = cf_pkg_config_cflags(g_cf.packages, &count);
    for (size_t i = 0; i < count; i++) {
        const char *flag = flags[i];
        if (!strncmp(flag, "-I", 2) || !strncmp(flag, "-isystem", 8)) {
            const char *dir = flag + (flag[1] == 'I' ? 2 : 8);
            if (!*dir && i + 1 < count) dir = flags[++i];
            if (*dir) cf_add_include_dir(dir);
        } else if (!strncmp(flag, "-D", 2)) {
            const char *definition = flag + 2;
            if (!*definition && i + 1 < count) definition = flags[++i];
            add_define(definition);
        } else if (!strcmp(flag, "-pthread")) {
            add_define("_REENTRANT");
        }
    }
}

/* A trailing argument that names a compilable or linkable file is almost
 * always a second input, not a program argument.  `cfabric --exe -o app a.c
 * b.c` used to fail with the generic "pass program arguments to the generated
 * executable", which hides the actual mistake. */
static bool prog_arg_is_input_file(const char *arg) {
    return is_link_artifact(arg) || source_suffix(arg, ".c") || source_suffix(arg, ".i") ||
           source_suffix(arg, ".vala") || source_suffix(arg, ".v") || source_suffix(arg, ".s");
}

static void die_trailing_args(int argc, char **argv, int start) {
    if (start >= argc) return;
    if (prog_arg_is_input_file(argv[start]))
        cf_die(0, "'%s' looks like another input file: use --link to compile several files",
               argv[start]);
    cf_die(0, "pass program arguments to the generated executable");
}

static bool needs_native_link(int argc, char **argv, bool *compile_only, bool *windows_link) {
    bool output = false, first_artifact = false, artifact = false, link_flag = false, jobs = false;
    bool vala_source = false, v_source = false, c_source = false, ts_source = false, typed_forth_source = false;
    bool asm_source = false, gc_functions = false, windows = false;
    int files = 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--")) break;
        if (!files && !strcmp(arg, "-M")) return false;
        if (!strcmp(arg, "-MT") || !strcmp(arg, "--pkg") || cf_frontend_option_has_arg(arg)) { i++; continue; }
        if (!strcmp(arg, "-c")) { *compile_only = true; return false; }
        if (!strcmp(arg, "-e") || !strcmp(arg, "--link")) return false;
        if (is_shared_option(arg) && (!files || output || artifact)) return true;
        if (!strcmp(arg, "--exe")) output = true;
        if (!strcmp(arg, "--gc-functions")) gc_functions = true;
        if (!strcmp(arg, "--windows") || !strcmp(arg, "--os=windows") ||
            !strcmp(arg, "--target=x86_64-windows") || !strcmp(arg, "--target=x64-windows") ||
            !strcmp(arg, "--target=x86_64-pc-windows-msvc")) windows = true;
        else if (!strncmp(arg, "--os=", 5)) windows = false;
        if (!strcmp(arg, "-o")) { output = true; i++; continue; }
        if (!strcmp(arg, "--jobs") || !strncmp(arg, "--jobs=", 7)) {
            jobs = true;
            if (!arg[6]) i++;
            continue;
        }
        if (!strcmp(arg, "-I") || !strcmp(arg, "-D") || !strcmp(arg, "-x")) { i++; continue; }
        if (is_link_option(arg)) {
            if (!files || output) link_flag = true;
            if (link_option_has_arg(arg)) i++;
        } else if (arg[0] != '-') {
            bool binary = is_link_artifact(arg);
            if (!files) first_artifact = binary;
            artifact |= binary;
            if (!binary) {
                vala_source |= source_suffix(arg, ".vala");
                v_source |= CF_FRONTEND_V && cf_frontend_detect(arg) == CF_LANG_V;
                c_source |= source_suffix(arg, ".c") || source_suffix(arg, ".i");
                asm_source |= source_suffix(arg, ".s");
                ts_source |= CF_FRONTEND_TS && source_suffix(arg, ".ts");
                typed_forth_source |= CF_FRONTEND_TYPED_FORTH && cf_frontend_detect(arg) == CF_LANG_TYPED_FORTH;
            }
            files++;
        }
    }
    if (windows) {
        *windows_link = gc_functions && output && files > 1 && !artifact && !link_flag;
        return false;
    }
    return first_artifact || link_flag ||
           (output && (artifact || ((vala_source || v_source) && c_source) ||
                       ((jobs || gc_functions || ts_source || typed_forth_source || asm_source) && files > 1)));
}

static enum {
    OS_SEL_HOST, OS_SEL_LINUX, OS_SEL_MACOS,
    OS_SEL_FREEBSD, OS_SEL_NETBSD, OS_SEL_OPENBSD, OS_SEL_ANDROID, OS_SEL_IOS
} g_os_sel = OS_SEL_HOST;

static bool same_file(const char *input, const char *output) {
    struct stat src, dst;
    return stat(input, &src) == 0 && stat(output, &dst) == 0 &&
           src.st_dev == dst.st_dev && src.st_ino == dst.st_ino;
}

#ifdef CF_HOSTED_POSIX
static bool uses_macho_objects(void) {
#ifdef __APPLE__
    if (g_os_sel == OS_SEL_HOST) return true;
#endif
    return g_os_sel == OS_SEL_MACOS || g_os_sel == OS_SEL_IOS;
}

static bool native_object_target(void) {
    return g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64 ||
           g_cf.target_arch == ARCH_X86 ||
           (g_cf.target_arch == ARCH_RV64 && !uses_macho_objects());
}

static bool native_link_target(void) {
    if (cf_target_windows() || !native_object_target() || g_cf.target_arch != HOST_ARCH) return false;
#ifdef __APPLE__
    return g_os_sel == OS_SEL_HOST || g_os_sel == OS_SEL_MACOS;
#else
    return g_os_sel == OS_SEL_HOST || g_os_sel == OS_SEL_LINUX;
#endif
}

static char *native_gc_flag(void) {
    if (!(g_cf.cli_flags & CLI_GC_FUNCTIONS)) return NULL;
    return uses_macho_objects() ? "-Wl,-dead_strip" : "-Wl,--gc-sections";
}

static unsigned native_root_count(void) {
    unsigned count = 0;
    while (cf_function_gc_root(count)) count++;
    return count;
}

static void native_root_flags(char **args, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        const char *name = cf_function_gc_root(i);
        const char *prefix = uses_macho_objects() ? "-Wl,-u,_" : "-Wl,-u,";
        size_t size = strlen(prefix) + strlen(name) + 1;
        args[i] = malloc(size);
        if (!args[i]) cf_die(0, "cannot allocate linker root");
        snprintf(args[i], size, "%s%s", prefix, name);
    }
}

static int wait_for_tool(pid_t pid, const char *action) {
    if (!cf_wait_child(pid)) {
        fprintf(stderr, "cfabric: could not %s\n", action);
        return 1;
    }
    return 0;
}

static int run_cc(char *const args[], const char *action) {
    pid_t pid;
    int err = posix_spawnp(&pid, args[0], NULL, NULL, args, environ);
    if (err) {
        fprintf(stderr, "cfabric: cannot run %s to %s: %s\n", args[0], action, strerror(err));
        return 1;
    }
    return wait_for_tool(pid, action);
}

#ifdef __APPLE__
typedef struct {
    pid_t pid;
    int filelist;
    FILE *diagnostics;
} NativeLink;

static bool uses_system_cc(void) {
    const char *entry = getenv("PATH");
    if (!entry) return false;
    do {
        const char *end = strchr(entry, ':');
        size_t len = end ? (size_t)(end - entry) : strlen(entry);
        char path[PATH_MAX];
        if (len <= sizeof(path) - sizeof("/cc")) {
            if (len) {
                memcpy(path, entry, len);
                memcpy(path + len, "/cc", sizeof("/cc"));
            } else {
                memcpy(path, "./cc", sizeof("./cc"));
            }
            if (access(path, X_OK) == 0) {
                struct stat st;
                if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                    return same_file(path, "/usr/bin/cc");
            }
        }
        if (!end) break;
        entry = end + 1;
    } while (true);
    return false;
}

#include "macos_link_plan.inc"

static NativeLink start_native_link(char **args, char **object, const char *source) {
    if (!uses_system_cc() || strpbrk(*object, "\r\n")) return (NativeLink){0};
    FILE *log = tmpfile();
    if (!log) return (NativeLink){0};
    int fd[2];
    if (pipe(fd) != 0) {
        fclose(log);
        return (NativeLink){0};
    }

    /* ld reads this file list at the original position of the object in
     * the link. cc can resolve its SDK and launch ld while we compile. */
    pid_t pid = 0;
    bool usable_pipe = fd[0] > STDERR_FILENO && fd[1] > STDERR_FILENO &&
                       fileno(log) > STDERR_FILENO && fcntl(fd[1], F_SETNOSIGPIPE, 1) == 0;
    char filelist[64];
    snprintf(filelist, sizeof(filelist), "-Wl,-filelist,/dev/fd/%d", fd[0]);
    bool plan = usable_pipe && plan_sdk_aliases(args, source);
    char *path = *object;
    *object = filelist;
    if (plan) {
        pid = fork();
        if (pid == 0) {
            close(fd[1]);
            if (dup2(fileno(log), STDERR_FILENO) < 0) _exit(1);
            close(fileno(log));
            run_planned_link(args, filelist + sizeof("-Wl,-filelist,") - 1);
        }
        if (pid < 0) pid = 0;
    }

    posix_spawn_file_actions_t actions;
    if (!pid && usable_pipe && posix_spawn_file_actions_init(&actions) == 0) {
        if (posix_spawn_file_actions_addclose(&actions, fd[1]) == 0 &&
            posix_spawn_file_actions_adddup2(&actions, fileno(log), STDERR_FILENO) == 0 &&
            posix_spawn_file_actions_addclose(&actions, fileno(log)) == 0) {
            if (posix_spawn(&pid, "/usr/bin/cc", &actions, NULL, args, environ) != 0)
                pid = 0;
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    *object = path;
    close(fd[0]);
    if (pid) return (NativeLink){pid, fd[1], log};
    close(fd[1]);
    fclose(log);
    return (NativeLink){0};
}

static bool wait_native_link(NativeLink link, const char *object, bool compiled) {
    bool sent = false;
    if (compiled) {
        char line[PATH_MAX + 32];
        int n = snprintf(line, sizeof(line), "%s\n", object);
        if (n > 0 && (size_t)n < sizeof(line)) {
            size_t pos = 0;
            while (pos < (size_t)n) {
                ssize_t wrote = write(link.filelist, line + pos, (size_t)n - pos);
                if (wrote < 0 && errno == EINTR) continue;
                if (wrote <= 0) break;
                pos += (size_t)wrote;
            }
            sent = pos == (size_t)n;
        }
    }
    close(link.filelist);
    bool ok = cf_wait_child(link.pid) && sent;
    if (ok) {
        rewind(link.diagnostics);
        char buf[1024];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), link.diagnostics)) != 0)
            fwrite(buf, 1, n, stderr);
    }
    fclose(link.diagnostics);
    return ok;
}
#endif

/* Stage beside the output so the final rename is atomic. */
static void stage_output(const char *output, char temp_dir[PATH_MAX]) {
    const char *slash = strrchr(output, '/');
    size_t dir_len = slash ? (size_t)(slash - output) + 1 : 0;
    if (!output[0] || (slash && !slash[1])) cf_die(0, "expected an output filename");
    if (dir_len >= PATH_MAX ||
        snprintf(temp_dir, PATH_MAX, "%s%.*s.cfabric-XXXXXX",
                 output[0] == '/' ? "" : "./", (int)dir_len, output) >= PATH_MAX) {
        cf_die(0, "output path is too long");
    }
    if (!mkdtemp(temp_dir)) cf_die(0, "cannot stage '%s': %s", output, strerror(errno));
}

static int publish_output(int rc, const char *staged, const char *output) {
    if (rc == 0 && rename(staged, output) != 0) {
        fprintf(stderr, "cfabric: cannot write '%s': %s\n", output, strerror(errno));
        return 1;
    }
    return rc;
}

static int write_par_runtime_c(const char *path, int max_threads) {
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "cfabric: cannot write parallel runtime helper '%s': %s\n",
                path, strerror(errno));
        return 1;
    }
    fprintf(f,
        "#include <stdint.h>\n"
        "#include <stdlib.h>\n"
        "#include <unistd.h>\n"
        "#include <pthread.h>\n"
        "typedef void (*cf_par_fn)(int64_t, int64_t, void *);\n"
        "static pthread_mutex_t s_par_lock = PTHREAD_MUTEX_INITIALIZER;\n"
        "static pthread_mutex_t s_par_next_lock = PTHREAD_MUTEX_INITIALIZER;\n"
        "static struct { cf_par_fn fn; int64_t nchunks; void *ctx; } s_par_job;\n"
        "static int s_par_next;\n"
        "static int cf_par_threads(void) {\n"
        "    int cap = %d;\n"
        "    if (cap <= 0) {\n"
        "        long n = sysconf(_SC_NPROCESSORS_ONLN);\n"
        "        cap = (n > 0) ? (int)n : 4;\n"
        "    }\n"
        "    if (cap > 64) cap = 64;\n"
        "    return cap;\n"
        "}\n"
        "static void *cf_par_worker(void *arg) {\n"
        "    (void)arg;\n"
        "    for (;;) {\n"
        "        pthread_mutex_lock(&s_par_next_lock);\n"
        "        int c = s_par_next++;\n"
        "        pthread_mutex_unlock(&s_par_next_lock);\n"
        "        if ((int64_t)c >= s_par_job.nchunks) break;\n"
        "        s_par_job.fn((int64_t)c, s_par_job.nchunks, s_par_job.ctx);\n"
        "    }\n"
        "    return NULL;\n"
        "}\n"
        "void cf_run_parallel(cf_par_fn fn, int nchunks, void *ctx, int64_t trips) {\n"
        "    if (!fn || nchunks <= 0) return;\n"
        "    int hw = cf_par_threads();\n"
        "    int nt = (int)(trips / 16);\n"
        "    if (nt > nchunks) nt = nchunks;\n"
        "    if (nt > hw) nt = hw;\n"
        "    if (nt <= 1 || pthread_mutex_trylock(&s_par_lock) != 0) {\n"
        "        for (int c = 0; c < nchunks; c++) fn((int64_t)c, (int64_t)nchunks, ctx);\n"
        "        return;\n"
        "    }\n"
        "    pthread_t tids[64];\n"
        "    s_par_job.fn = fn; s_par_job.nchunks = nchunks; s_par_job.ctx = ctx;\n"
        "    s_par_next = 0;\n"
        "    int spawned = 0;\n"
        "    for (int i = 0; i < nt - 1; i++) {\n"
        "        if (pthread_create(&tids[spawned], NULL, cf_par_worker, NULL) == 0) spawned++;\n"
        "    }\n"
        "    cf_par_worker(NULL);\n"
        "    for (int i = 0; i < spawned; i++) pthread_join(tids[i], NULL);\n"
        "    pthread_mutex_unlock(&s_par_lock);\n"
        "}\n", max_threads);
    int err = ferror(f);
    if (fclose(f) != 0 || err) {
        fprintf(stderr, "cfabric: cannot write parallel runtime helper '%s'\n", path);
        return 1;
    }
    return 0;
}

#if CF_FRONTEND_VALA
static int merge_vala_header_bridges(const char *path) {
    char directory[PATH_MAX];
    stage_output(path, directory);
    char source[PATH_MAX + sizeof("/headers.c")], bridge[PATH_MAX + sizeof("/headers.o")];
    char output[PATH_MAX + sizeof("/merged.o")];
    snprintf(source, sizeof(source), "%s/headers.c", directory);
    snprintf(bridge, sizeof(bridge), "%s/headers.o", directory);
    snprintf(output, sizeof(output), "%s/merged.o", directory);
    int result = 1;
    if (vala_compile_header_bridges(source, bridge)) {
        char *args[] = {"cc", "-nostdlib",
#ifndef __APPLE__
                        "-no-pie",
#endif
                        "-Wl,-r", (char *)path, bridge, "-o", output, NULL};
        result = publish_output(run_cc(args, "merge Vala C header bridges"), output, path);
    } else {
        fprintf(stderr, "cfabric: cannot compile Vala C header bridges\n");
    }
    unlink(source);
    unlink(bridge);
    unlink(output);
    rmdir(directory);
    return result;
}
#endif

#if CF_FRONTEND_V
static int compile_v_header_bridge(const char *source, const char *object) {
    size_t includes = g_cf.inc_dir_count, defines = g_cf.cli_def_count;
    size_t flag_count, pkg_count;
    char *const *flags = v_source_cflags(&flag_count);
    char *const *pkg_flags = cf_pkg_config_cflags(g_cf.packages, &pkg_count);
    char **args = calloc(12 + includes * 2 + defines + flag_count + pkg_count, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate V C header compiler arguments");
    size_t argc = 0;
    args[argc++] = "cc";
    args[argc++] = "-std=gnu99";
    args[argc++] = "-Werror=implicit-function-declaration";
    args[argc++] = "-fPIC";
#ifdef __APPLE__
    if (g_cf.target_arch == ARCH_X64) {
        args[argc++] = "-arch";
        args[argc++] = "x86_64";
    }
#endif
    for (size_t i = 0; i < includes; i++) {
        args[argc++] = "-I";
        args[argc++] = g_cf.inc_dirs[i];
    }
    char definitions[sizeof(g_cf.cli_defs_name) / sizeof(*g_cf.cli_defs_name)]
                    [sizeof(*g_cf.cli_defs_name) + sizeof(*g_cf.cli_defs_val) + 4];
    for (size_t i = 0; i < defines; i++) {
        snprintf(definitions[i], sizeof(definitions[i]), "-D%s=%s", g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
        args[argc++] = definitions[i];
    }
    if (pkg_count) memcpy(args + argc, pkg_flags, pkg_count * sizeof(*args));
    argc += pkg_count;
    if (flag_count) memcpy(args + argc, flags, flag_count * sizeof(*args));
    argc += flag_count;
    args[argc++] = "-c";
    args[argc++] = (char *)source;
    args[argc++] = "-o";
    args[argc++] = (char *)object;
    int result = run_cc(args, "compile a V C header bridge");
    free(args);
    return result;
}

static char *const *v_cflags_for_link(char *const *inputs, size_t count, size_t *flags) {
    for (size_t i = 0; i < count; i++)
        if (inputs[i][0] == '/' && source_suffix(inputs[i], ".c")) return v_source_cflags(flags);
    *flags = 0;
    return NULL;
}

typedef CF_VEC(char *) NativeLinkArgs;

static void v_link_manifest_path(const char *object, char path[PATH_MAX + 32]) {
    snprintf(path, PATH_MAX + 32, "%s.vlink", object);
}

static bool write_v_link_manifest(const char *object) {
    size_t links, flags;
    char *const *inputs = v_link_artifacts(&links);
    if (!links) return true;
    char *const *cflags = v_cflags_for_link(inputs, links, &flags);
    char path[PATH_MAX + 32];
    v_link_manifest_path(object, path);
    FILE *file = fopen(path, "wb");
    bool ok = file != NULL;
    for (size_t i = 0; ok && i < flags + links; i++) {
        const char *arg = i < flags ? cflags[i] : inputs[i - flags];
        size_t length = strlen(arg) + 1;
        ok = fwrite(arg, 1, length, file) == length;
    }
    if (file && fclose(file) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot stage V linker arguments for '%s'\n", object);
    return ok;
}

static bool read_v_link_manifest(const char *object, NativeLinkArgs *args) {
    char path[PATH_MAX + 32];
    v_link_manifest_path(object, path);
    FILE *file = fopen(path, "rb");
    if (!file && errno == ENOENT) return true;
    bool ok = file != NULL;
    char *arg = NULL;
    size_t capacity = 0;
    for (ssize_t n; ok && (n = getdelim(&arg, &capacity, '\0', file)) >= 0;) {
        if (n < 2 || arg[n - 1]) {
            ok = false;
            break;
        }
        bool seen = false;
        if (arg[0] == '/') {
            for (size_t i = 0; i < args->count; i++)
                if (!strcmp(args->data[i], arg)) { seen = true; break; }
        }
        if (seen) continue;
        char **data = cf_vec_reserve(args->data, &args->capacity, args->count + 1, sizeof(*data));
        if (!data) { ok = false; break; }
        args->data = data;
        data[args->count++] = arg;
        arg = NULL;
        capacity = 0;
    }
    free(arg);
    if (file) {
        ok = ok && feof(file) && !ferror(file);
        if (fclose(file) != 0) ok = false;
    }
    if (!ok) fprintf(stderr, "cfabric: cannot read V linker arguments for '%s'\n", object);
    return ok;
}

static int merge_v_header_bridges(const char *path, size_t count) {
    char directory[PATH_MAX];
    stage_output(path, directory);
    char output[PATH_MAX + sizeof("/merged.o")];
    snprintf(output, sizeof(output), "%s/merged.o", directory);
    char **args = calloc(count + 10, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate V C header linker arguments");
    size_t argc = 0;
    args[argc++] = "cc";
    args[argc++] = "-nostdlib";
#ifdef __APPLE__
    if (g_cf.target_arch == ARCH_X64) {
        args[argc++] = "-arch";
        args[argc++] = "x86_64";
    }
#else
    args[argc++] = "-no-pie";
#endif
    args[argc++] = "-Wl,-r";
    args[argc++] = (char *)path;
    size_t first_object = argc;
    int result = 0;
    for (size_t i = 0; i < count; i++) {
        char source[PATH_MAX + 32], object[PATH_MAX + 32];
        snprintf(source, sizeof(source), "%s/headers_%zu.c", directory, i);
        snprintf(object, sizeof(object), "%s/headers_%zu.o", directory, i);
        FILE *out = fopen(source, "w");
        bool ok = out && v_write_header_bridges(out, i);
        if (out && fclose(out) != 0) ok = false;
        if (!ok) {
            fprintf(stderr, "cfabric: cannot write V C header bridge '%s'\n", source);
            result = 1;
        } else {
            result = compile_v_header_bridge(source, object);
        }
        unlink(source);
        if (result) {
            unlink(object);
            break;
        }
        args[argc] = strdup(object);
        if (!args[argc++]) cf_die(0, "cannot allocate V C header object path");
    }
    size_t object_end = argc;
    if (!result) {
        args[argc++] = "-o";
        args[argc++] = output;
        result = publish_output(run_cc(args, "merge V C header bridges"), output, path);
    }
    for (size_t i = first_object; i < object_end; i++) {
        unlink(args[i]);
        free(args[i]);
    }
    free(args);
    unlink(output);
    rmdir(directory);
    return result;
}
#endif

static int assemble_hosted_object(const char *path) {
    char source[PATH_MAX + 32];
    if (snprintf(source, sizeof(source), "%s.s", path) >= (int)sizeof(source))
        cf_die(0, "temporary assembly path is too long");
    FILE *out = fopen(source, "w");
    if (!out) cf_die(0, "cannot create temporary assembly: %s", strerror(errno));
    bool ok = cf_object_write_asm(out, uses_macho_objects());
    if (fclose(out) != 0) ok = false;
    int rc = 1;
    if (ok) {
        char target[96], *args[12] = {"cc"};
        int argc = 1;
        if (!native_link_target()) {
            const char *arch = g_cf.target_arch == ARCH_RV64 ? "riscv64" : "x86_64";
            const char *os = "unknown-linux-gnu";
            if (uses_macho_objects()) os = g_os_sel == OS_SEL_IOS ? "apple-ios13.0-simulator" : "apple-macos11";
            else if (g_os_sel == OS_SEL_FREEBSD) os = "unknown-freebsd";
            else if (g_os_sel == OS_SEL_NETBSD) os = "unknown-netbsd";
            else if (g_os_sel == OS_SEL_OPENBSD) os = "unknown-openbsd";
            else if (g_os_sel == OS_SEL_ANDROID) os = "linux-android";
            snprintf(target, sizeof(target), "--target=%s-%s", arch, os);
            args[0] = "clang";
            args[argc++] = target;
        } else if (uses_macho_objects() && g_cf.target_arch == ARCH_X64) {
            /* cfabric-x64 can run under Rosetta on an arm64 host where
             * native_link_target() is true, but the host `cc` defaults to
             * arm64.  Force the assembler to emit x86-64. */
            args[argc++] = "-arch";
            args[argc++] = "x86_64";
        }
        const char *assembler = getenv("CF_ASSEMBLER");
        if (assembler && *assembler) args[0] = (char *)assembler;
        if (g_cf.target_arch == ARCH_RV64) {
            args[argc++] = g_cf.cli_flags & CLI_ZBB ? "-march=rv64gc_zbb" : "-march=rv64gc";
            args[argc++] = "-mabi=lp64d";
        }
        args[argc++] = "-c";
        args[argc++] = source;
        args[argc++] = "-o";
        args[argc++] = (char *)path;
        args[argc] = NULL;
        rc = run_cc(args, "assemble native object");
    }
    unlink(source);
    return rc;
}

static int write_arm64_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create temporary object: %s\n", strerror(errno));
        return 1;
    }
    bool ok;
    if (uses_macho_objects()) {
        ok = cf_arm64_write_macho_platform(out, g_os_sel == OS_SEL_IOS ? 2u : 1u) && !ferror(out);
    } else {
        uint8_t osabi = 0;
        if (g_os_sel == OS_SEL_FREEBSD) osabi = 9;
        else if (g_os_sel == OS_SEL_NETBSD) osabi = 2;
        else if (g_os_sel == OS_SEL_OPENBSD) osabi = 12;
        ok = cf_arm64_write_elf_osabi(out, osabi) && !ferror(out);
    }
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write temporary object\n");
    return ok ? 0 : 1;
}

static int write_x86_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create IA-32 object '%s': %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = cf_elf32_x86_write(out);
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write IA-32 object '%s'\n", path);
    return ok ? 0 : 1;
}

static int write_hosted_object(const char *path) {
    int result = g_cf.target_arch == ARCH_ARM64 ? write_arm64_object(path)
               : g_cf.target_arch == ARCH_X86 ? write_x86_object(path)
               : assemble_hosted_object(path);
#if CF_FRONTEND_VALA
    if (!result && vala_has_header_bridges()) return merge_vala_header_bridges(path);
#endif
#if CF_FRONTEND_V
    size_t bridges = v_header_bridge_units();
    if (!result && bridges) return merge_v_header_bridges(path, bridges);
#endif
    return result;
}

static void require_native_package(const char *name) {
    if (cf_pkg_config_has(g_cf.packages, name)) return;
    if (!g_cf.packages) g_cf.packages = cf_pkg_config_new();
    cf_pkg_config_add(g_cf.packages, name);
    cf_pkg_config_resolve(g_cf.packages);
}

#if CF_FRONTEND_TS
static int stage_ts_runtime(const char *dir, char *path, size_t capacity) {
    static const unsigned char archive[] = {
#include "cf_ts_runtime.inc"
    };
    snprintf(path, capacity, "%s/libcf_ts_runtime.a", dir);
    FILE *file = fopen(path, "wb");
    if (file) {
        size_t bytes = fwrite(archive, 1, sizeof(archive), file);
        if (fclose(file) == 0 && bytes == sizeof(archive)) return 0;
    }
    fprintf(stderr, "cfabric: cannot stage TypeScript runtime '%s'\n", path);
    return 1;
}
#endif

static int link_hosted(char *const base[], const char *dir) {
    if (g_cf.required_libraries & CF_RUNTIME_GOBJECT) require_native_package("gobject-2.0");
    if (g_cf.required_libraries & CF_RUNTIME_GLIB) require_native_package("glib-2.0");
    size_t count;
    char *const *libs = cf_pkg_config_libs(g_cf.packages, &count);
    size_t artifacts = 0, cflags = 0;
    char *const *v_inputs = NULL;
    char *const *v_flags = NULL;
#if CF_FRONTEND_V
    v_inputs = v_link_artifacts(&artifacts);
    v_flags = v_cflags_for_link(v_inputs, artifacts, &cflags);
#endif
    char ts_archive[PATH_MAX + sizeof("/libcf_ts_runtime.a")] = "";
#if CF_FRONTEND_TS
    if ((g_cf.required_libraries & CF_RUNTIME_TS) &&
        stage_ts_runtime(dir, ts_archive, sizeof(ts_archive)) != 0) {
        unlink(ts_archive);
        return 1;
    }
#else
    (void)dir;
#endif
    unsigned roots = native_root_count();
    if (!count && !roots && !artifacts && !ts_archive[0]) return run_cc(base, "link executable");
    size_t argc = 0;
    while (base[argc]) argc++;
    char **args = calloc(argc + artifacts + cflags + count + roots + 2, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate package linker arguments");
    size_t first_lib = 0;
    while (first_lib < argc && strcmp(base[first_lib], "-lm")) first_lib++;
    memcpy(args, base, first_lib * sizeof(*args));
    if (cflags) memcpy(args + first_lib, v_flags, cflags * sizeof(*args));
    if (artifacts) memcpy(args + first_lib + cflags, v_inputs, artifacts * sizeof(*args));
    memcpy(args + first_lib + cflags + artifacts, base + first_lib, (argc - first_lib) * sizeof(*args));
    argc += cflags + artifacts;
    native_root_flags(args + argc, roots);
    if (count) memcpy(args + argc + roots, libs, count * sizeof(*args));
    if (ts_archive[0]) args[argc + roots + count] = ts_archive;
    int rc = run_cc(args, "link executable");
    if (ts_archive[0]) unlink(ts_archive);
    for (unsigned i = 0; i < roots; i++) free(args[argc + i]);
    free(args);
    return rc;
}

/* A host link started before frontend compilation, so the clang driver's SDK
 * resolution and ld overlap parse/opt/codegen instead of running after them.
 * Only the plain single-TU C -> executable case qualifies: package libraries,
 * the parallel runtime, GC roots and the TS runtime all add objects that are
 * not known until after compilation, so those keep the serial path. */
typedef struct {
    bool active;
    char temp_dir[PATH_MAX];
    char object_path[PATH_MAX + sizeof("/program.o")];
    char binary[PATH_MAX + sizeof("/program")];
    char *args[8];
    char *gc_flag;
#ifdef __APPLE__
    NativeLink link;
#endif
} HostedPending;

static void hosted_pending_begin(HostedPending *p, const char *input, const char *output,
                                 CfLanguage lang, bool object) {
    memset(p, 0, sizeof(*p));
#ifdef __APPLE__
    if (object || !output || lang != CF_LANG_C) return;
    /* --exe is demoted to CLI_HOSTED_OBJ above on Mach-O, so gate on the
     * resolved output kind (object==false) plus CLI_HOSTED instead. */
    if (!(g_cf.cli_flags & CLI_HOSTED) || (g_cf.cli_flags & CLI_EMIT_ONLY)) return;
    if (cf_target_windows()) return;
    if (g_cf.par_threads > 0 && !g_cf.par_unroll) return;
    if (!(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input, output)) return;
    size_t pkg_n = 0;
    (void)cf_pkg_config_libs(g_cf.packages, &pkg_n);
    if (pkg_n != 0 || native_root_count() != 0) return;
    stage_output(output, p->temp_dir);
    snprintf(p->object_path, sizeof(p->object_path), "%s/program.o", p->temp_dir);
    snprintf(p->binary, sizeof(p->binary), "%s/program", p->temp_dir);
    p->gc_flag = native_gc_flag();
    p->args[0] = "cc"; p->args[1] = p->object_path; p->args[2] = "-o";
    p->args[3] = p->binary; p->args[4] = "-lm"; p->args[5] = p->gc_flag;
    p->args[6] = NULL;
    p->active = true;
    p->link = start_native_link(p->args, &p->args[1], input);
#else
    (void)input; (void)output; (void)lang; (void)object;
#endif
}

static int write_hosted(const char *input, const char *output, bool object,
                        HostedPending *pending) {
    bool pre = (pending && pending->active && !object);
    if (!object) {
        g_cf.main_core_id = -1;
        for (uint32_t i = 0; i < g_cf.core_count; i++) {
            const IPCore *core = &g_cf.cores[i];
            const char *entry = core->is_asm && uses_macho_objects() ? "_main" : "main";
            if (core->is_asm && (core->is_static || core->jit_offset >= g_cf.jit_len)) continue;
            if (core->is_defined && strcmp(core->name, entry) == 0) {
                g_cf.main_core_id = (int32_t)i;
                break;
            }
        }
        if (g_cf.main_core_id < 0) {
            if (pre) {
                unlink(pending->object_path);
#ifdef __APPLE__
                if (pending->link.pid)
                    (void)wait_native_link(pending->link, pending->object_path, false);
#endif
                rmdir(pending->temp_dir);
            }
            cf_die(0, "--exe requires main()");
        }
    }

    if (!(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input, output)) {
        cf_die(0, "output '%s' is the input source file", output);
    }
    char temp_dir[PATH_MAX];
    if (pre) snprintf(temp_dir, sizeof(temp_dir), "%s", pending->temp_dir);
    else stage_output(output, temp_dir);

    char binary[PATH_MAX + sizeof("/program")];
    if (pre) snprintf(binary, sizeof(binary), "%s", pending->binary);
    else snprintf(binary, sizeof(binary), "%s/program", temp_dir);

    int rc;
    if (object) {
        rc = write_hosted_object(binary);
    } else {
#ifdef __APPLE__
        if (g_os_sel == OS_SEL_LINUX) cf_die(0, "--os=linux only supports -c (object emission) on macOS");
#endif
        char object_buf[PATH_MAX + sizeof("/program.o")];
        char par_rt_path[PATH_MAX + sizeof("/cf_par_rt.c")];
        char *object_path;
        if (pre) {
            object_path = pending->object_path;
        } else {
            snprintf(object_buf, sizeof(object_buf), "%s/program.o", temp_dir);
            object_path = object_buf;
        }
        par_rt_path[0] = '\0';
        char *gc_flag = pre ? pending->gc_flag : native_gc_flag();
        bool want_par = !pre && g_cf.par_threads > 0 && !g_cf.par_unroll;
#ifdef __APPLE__
        bool link_done = false;
#endif
        rc = write_hosted_object(object_path);
        if (rc == 0 && want_par) {
            snprintf(par_rt_path, sizeof(par_rt_path), "%s/cf_par_rt.c", temp_dir);
            rc = write_par_runtime_c(par_rt_path, g_cf.par_threads);
        }
        if (rc == 0) {
            if (par_rt_path[0]) {
#ifdef __APPLE__
                char *args[] = {"cc", "-O2", object_path, par_rt_path,
                                "-o", binary, "-lm", "-lpthread", gc_flag, NULL};
#else
                char *args[] = {"cc", "-O2", "-pie", object_path, par_rt_path,
                                "-o", binary, "-lm", "-ldl", "-lpthread", gc_flag, NULL};
#endif
                rc = link_hosted(args, temp_dir);
            } else {
#ifdef __APPLE__
                if (pre) {
                    /* The link was started before compilation; feed it the
                     * object path now and wait for it. */
                    if (pending->link.pid) {
                        rc = wait_native_link(pending->link, object_path, true) ? 0 : 1;
                        link_done = true;
                    }
                    if (!link_done) rc = link_hosted(pending->args, temp_dir);
                } else {
                    char *args[] = {"cc", object_path, "-o", binary, "-lm", gc_flag, NULL};
                    rc = link_hosted(args, temp_dir);
                }
#else
                char *args[] = {"cc", "-pie", object_path, "-o", binary, "-lm", "-ldl", gc_flag, NULL};
                rc = link_hosted(args, temp_dir);
#endif
            }
        }
#ifdef __APPLE__
        if (pre && pending->link.pid && !link_done)
            (void)wait_native_link(pending->link, object_path, false);
#endif
        if (par_rt_path[0]) unlink(par_rt_path);
        unlink(object_path);
    }
    rc = publish_output(rc, binary, output);
    unlink(binary);
    rmdir(temp_dir);
    return rc;
}

#if CF_FRONTEND_V
static int run_v_linked(const char *input, int argc, char **argv, int prog_arg_start) {
    char directory[] = "/tmp/cfabric-v-run.XXXXXX";
    if (!mkdtemp(directory)) cf_die(0, "cannot create V executable staging directory: %s", strerror(errno));
    char binary[sizeof(directory) + sizeof("/program")];
    snprintf(binary, sizeof(binary), "%s/program", directory);
    int result = write_hosted(input, binary, false, NULL);
    if (!result) {
        size_t count = (size_t)(argc - prog_arg_start);
        char **args = calloc(count + 2, sizeof(*args));
        if (!args) cf_die(0, "cannot allocate V program arguments");
        args[0] = (char *)input;
        memcpy(args + 1, argv + prog_arg_start, count * sizeof(*args));
        pid_t pid;
        int error = posix_spawn(&pid, binary, NULL, NULL, args, environ);
        free(args);
        result = 1;
        if (error) {
            fprintf(stderr, "cfabric: cannot run the linked V program: %s\n", strerror(error));
        } else {
            int status;
            pid_t waited;
            do {
                waited = waitpid(pid, &status, 0);
            } while (waited < 0 && errno == EINTR);
            if (waited == pid) {
                if (WIFEXITED(status)) result = WEXITSTATUS(status);
                else if (WIFSIGNALED(status)) result = 128 + WTERMSIG(status);
            }
        }
    }
    unlink(binary);
    rmdir(directory);
    return result;
}
#endif

static pid_t start_link_input(const char *source, const char *object, bool parallel,
                              const char *const *vala_paths, int vala_count) {
    /* A failed translation unit exits in cf_die. Keep it in a child so the
     * driver can still remove all the staged files. */
    pid_t worker = fork();
    if (worker < 0) {
        fprintf(stderr, "cfabric: cannot start compiler: %s\n", strerror(errno));
        return -1;
    }
    if (worker) return worker;

    /* A multi-TU build already has a pool. Keep per-object parallelism available
     * when the caller provides an explicit CF_OBJECT_JOBS setting. */
    if (parallel && setenv("CF_OBJECT_JOBS", "1", 0) != 0)
        cf_die(0, "could not configure native link worker");
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    if (cf_fabric_init() != 0) cf_die(0, "failed to initialize JIT fabric");
#if CF_FRONTEND_VALA
    if (vala_count > 1) {
        vala_compile_files(vala_paths, vala_count);
        _exit(write_hosted_object(object));
    }
#else
    (void)vala_paths;
    (void)vala_count;
#endif
    CfLanguage language = input_language(source);
#if CF_FRONTEND_V
    if (language == CF_LANG_V) v_set_output_path(object, false);
#endif
    const char *text = language == CF_LANG_V ? NULL : cf_load_source(source);
    if (!text && language != CF_LANG_V) {
        fprintf(stderr, "%s\n", g_cf.last_err);
        _exit(1);
    }
    cf_frontend_compile(language, text, source);
#if CF_FRONTEND_V
    if (language == CF_LANG_V && !write_v_link_manifest(object)) _exit(1);
#endif
    _exit(write_hosted_object(object));
}

static int link_native(char *const inputs[], int count, const char *output, bool shared, int jobs) {
    bool has_input = false;
    for (int i = 0; i < count; i++) {
        if (strncmp(inputs[i], "-l", 2) == 0) has_input = true;
        if (link_option_has_arg(inputs[i])) i++;
        else if (inputs[i][0] != '-') {
            has_input = true;
            if (same_file(inputs[i], output)) cf_die(0, "output '%s' is an input file", output);
        }
    }
    if (!has_input) cf_die(0, "native linking requires an input file");
#if CF_FRONTEND_VALA
    if (g_cf.vala_profile == CF_VALA_PROFILE_GOBJECT && uses_vala_source(inputs, count))
        require_native_package("gobject-2.0");
#endif

    size_t pkg_count;
    char *const *pkg_libs = cf_pkg_config_libs(g_cf.packages, &pkg_count);
    unsigned roots = native_root_count();
    char **args = calloc((size_t)count + pkg_count + roots + 16, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate linker arguments");
    char temp_dir[PATH_MAX], binary[PATH_MAX + 16];
#if CF_FRONTEND_VALA
    const char *destinations[VALA_OUTPUT_COUNT];
    char stages[VALA_OUTPUT_COUNT][PATH_MAX] = {{0}};
    char staged[VALA_OUTPUT_COUNT][PATH_MAX + 16];
    memcpy(destinations, vala_cli.api_output, sizeof(destinations));
    for (unsigned i = 0; i < VALA_OUTPUT_COUNT; i++) {
        if (!destinations[i]) continue;
        if (same_file(output, destinations[i]))
            cf_die(0, "Vala metadata output '%s' conflicts with the library output", destinations[i]);
        for (unsigned j = 0; j < i; j++)
            if (destinations[j] && same_file(destinations[i], destinations[j]))
                cf_die(0, "duplicate Vala metadata output '%s'", destinations[i]);
        for (int j = 0; j < count; j++) {
            if (link_option_has_arg(inputs[j])) { j++; continue; }
            if (inputs[j][0] != '-' && same_file(destinations[i], inputs[j]))
                cf_die(0, "Vala metadata output '%s' is an input file", destinations[i]);
        }
    }
#endif
    stage_output(output, temp_dir);
    snprintf(binary, sizeof(binary), "%s/output", temp_dir);
#if CF_FRONTEND_VALA
    for (unsigned i = 0; i < VALA_OUTPUT_COUNT; i++) {
        if (!destinations[i]) continue;
        stage_output(destinations[i], stages[i]);
        snprintf(staged[i], sizeof(staged[i]), "%s/output", stages[i]);
        vala_cli.api_output[i] = staged[i];
    }
    vala_cli.library_file = strrchr(output, '/');
    vala_cli.library_file = vala_cli.library_file ? vala_cli.library_file + 1 : output;

#endif
    int first = 0;
    args[first++] = "cc";
    char *gc_flag = native_gc_flag();
    if (gc_flag) args[first++] = gc_flag;
    int root_start = first;
    native_root_flags(args + first, roots);
    first += roots;
    if (shared) {
#ifdef __APPLE__
        args[first++] = "-dynamiclib";
        /* Use the published path for the default dylib install name. */
        args[first++] = "-Xlinker";
        args[first++] = "-final_output";
        args[first++] = "-Xlinker";
        args[first++] = (char *)output;
#else
        args[first++] = "-shared";
#endif
    }
    char par_rt_path[PATH_MAX + sizeof("/cf_par_rt.c")];
    par_rt_path[0] = '\0';
    int rc = 0;
    if (g_cf.par_threads > 0 && !g_cf.par_unroll) {
        snprintf(par_rt_path, sizeof(par_rt_path), "%s/cf_par_rt.c", temp_dir);
        rc = write_par_runtime_c(par_rt_path, g_cf.par_threads);
        if (rc == 0) {
            args[first++] = par_rt_path;
            args[first++] = "-lpthread";
        }
    }
    memcpy(args + first, inputs, (size_t)count * sizeof(*args));
    int arg_end = count + first;
    args[arg_end++] = "-o";
    args[arg_end++] = binary;
    if (pkg_count) memcpy(args + arg_end, pkg_libs, pkg_count * sizeof(*args));
    int link_arg_count = arg_end + (int)pkg_count;
    char ts_archive[PATH_MAX + sizeof("/libcf_ts_runtime.a")] = "";
#if CF_FRONTEND_TS
    for (int i = 0; i < count && rc == 0; i++) {
        const char *input = inputs[i];
        if (link_option_has_arg(input)) { i++; continue; }
        if (input[0] == '-') continue;
        if (is_link_artifact(input) || input_language(input) == CF_LANG_TS) {
            rc = stage_ts_runtime(temp_dir, ts_archive, sizeof(ts_archive));
            if (rc == 0) args[link_arg_count++] = ts_archive;
            break;
        }
    }
#endif
    int source_count = 0, vala_count = 0, first_vala = -1;
    const char **vala_paths = calloc((size_t)count, sizeof(*vala_paths));
    if (!vala_paths) cf_die(0, "cannot allocate Vala linker inputs");
#ifdef __APPLE__
    int source_index = 0;
    bool can_overlap = pkg_count == 0;
#endif
    for (int i = 0; i < count && rc == 0; i++) {
#ifdef __APPLE__
        /* Arbitrary pass-through flags can write separate outputs during
         * linking. Leave them to the normal serial path. */
        const char *arg = inputs[i];
        const char stack_flag[] = "-Wl,-stack_size,";
        if (!strcmp(arg, "-Xlinker") ||
            (!strncmp(arg, "-Wl,", 4) &&
             (strncmp(arg, stack_flag, sizeof(stack_flag) - 1) ||
              strchr(arg + sizeof(stack_flag) - 1, ','))))
            can_overlap = false;
#endif
        if (link_option_has_arg(inputs[i])) { i++; continue; }
        if (inputs[i][0] == '-' || is_link_artifact(inputs[i])) continue;
        const char *suffix = strrchr(inputs[i], '.');
        bool c_source = suffix && (!strcmp(suffix, ".c") || !strcmp(suffix, ".i"));
        CfLanguage language = input_language(inputs[i]);
#if defined(__APPLE__) && CF_FRONTEND_V
        if (language == CF_LANG_V) can_overlap = false;
#endif
        if (!c_source && language != CF_LANG_VALA && language != CF_LANG_V && language != CF_LANG_TS &&
            language != CF_LANG_FAB && language != CF_LANG_TYPED_FORTH && language != CF_LANG_ASM)
            continue;
        if (language == CF_LANG_VALA) {
            vala_paths[vala_count++] = inputs[i];
            if (first_vala >= 0) {
                args[i + first] = NULL;
                continue;
            }
            first_vala = i;
        }
        char path[PATH_MAX + 32];
        snprintf(path, sizeof(path), "%s/input-%d.o", temp_dir, i);
        char *object = strdup(path);
        if (!object) {
            fprintf(stderr, "cfabric: cannot allocate a temporary object path\n");
            rc = 1;
            break;
        }
        args[i + first] = object;
        source_count++;
#ifdef __APPLE__
        source_index = i + first;
#endif
    }
#ifdef __APPLE__
    NativeLink link = {0};
    if (rc == 0 && can_overlap && vala_count <= 1 && source_count == 1 && !(g_cf.par_threads > 0 && !g_cf.par_unroll))
        link = start_native_link(args, &args[source_index], inputs[source_index - first]);
#endif
    if (jobs < 1) jobs = 1;
    if (jobs > 32) jobs = 32;
    if (jobs > source_count) jobs = source_count;
    const char *action = "compile native link input";
    int active = 0;
    for (int i = 0; i < count && rc == 0; i++) {
        if (!args[i + first] || args[i + first] == inputs[i]) continue;
        pid_t pid = start_link_input(inputs[i], args[i + first], jobs > 1,
                                     vala_paths, i == first_vala ? vala_count : 0);
        if (pid < 0) {
            rc = 1;
            break;
        }
        if (++active == jobs) {
            /* A single-input macOS build can also have a linker child. */
            rc = wait_for_tool(jobs == 1 ? pid : -1, action);
            active--;
        }
    }
    while (active-- > 0) rc |= wait_for_tool(-1, action);
    size_t v_arg_count = 0;
#if CF_FRONTEND_V
    NativeLinkArgs v_args = {0};
    for (int i = 0; i < count && rc == 0; i++) {
        if (!args[i + first] || args[i + first] == inputs[i]) continue;
        if (!read_v_link_manifest(args[i + first], &v_args)) rc = 1;
    }
    v_arg_count = v_args.count;
#endif
    bool linked = false;
#ifdef __APPLE__
    if (link.pid) linked = wait_native_link(link, args[source_index], rc == 0);
#endif
    if (rc == 0 && !linked && vala_count <= 1 && !v_arg_count) {
        rc = run_cc(args, shared ? "link shared library" : "link executable");
    } else if (rc == 0 && !linked) {
        char **link_args = calloc((size_t)link_arg_count + v_arg_count + 1, sizeof(*link_args));
        if (!link_args) {
            fprintf(stderr, "cfabric: cannot allocate native linker arguments\n");
            rc = 1;
        } else {
            size_t used = 0;
            for (int i = 0; i < arg_end; i++)
                if (args[i]) link_args[used++] = args[i];
#if CF_FRONTEND_V
            if (v_arg_count) memcpy(link_args + used, v_args.data, v_arg_count * sizeof(*link_args));
            used += v_arg_count;
#endif
            for (int i = arg_end; i < link_arg_count; i++)
                if (args[i]) link_args[used++] = args[i];
            rc = run_cc(link_args, shared ? "link shared library" : "link executable");
            free(link_args);
        }
    }
    rc = publish_output(rc, binary, output);
#if CF_FRONTEND_VALA
    for (unsigned i = 0; i < VALA_OUTPUT_COUNT; i++) {
        if (!destinations[i]) continue;
        rc = publish_output(rc, staged[i], destinations[i]);
        unlink(staged[i]);
        rmdir(stages[i]);
        vala_cli.api_output[i] = destinations[i];
    }
#endif
    for (int i = 0; i < count; i++) {
        if (!args[i + first] || args[i + first] == inputs[i]) continue;
#if CF_FRONTEND_V
        char manifest[PATH_MAX + 32];
        v_link_manifest_path(args[i + first], manifest);
        unlink(manifest);
#endif
        unlink(args[i + first]);
        free(args[i + first]);
    }
#if CF_FRONTEND_V
    for (size_t i = 0; i < v_args.count; i++) free(v_args.data[i]);
    free(v_args.data);
#endif
    free(vala_paths);
    unlink(binary);
    if (par_rt_path[0]) unlink(par_rt_path);
    if (ts_archive[0]) unlink(ts_archive);
    rmdir(temp_dir);
    for (unsigned i = 0; i < roots; i++) free(args[root_start + i]);
    free(args);
    return rc;
}
#endif

/* Separate compilation: every input is compiled on its own and appended to
 * the JIT slab / data arena, then the recorded cross-TU references are
 * resolved and patched.  This is what turns 80 Doom TUs into one program. */
static int run_link(char **inputs, int n_inputs, int argc, char **argv, int prog_start,
                    const char *out_path) {
    int64_t t0 = cf_now_ns();

    if (g_cf.target_os == CF_OS_WINDOWS) {
        if (g_cf.target_arch != ARCH_X64) {
            fprintf(stderr, "cfabric: Windows support currently targets x86-64 only\n");
            return 1;
        }
    } else if (g_cf.target_arch != HOST_ARCH ||
               (HOST_ARCH != ARCH_ARM64 && HOST_ARCH != ARCH_X64 && HOST_ARCH != ARCH_RV64)) {
        fprintf(stderr, "cfabric: --link requires a native ARM64, x86-64 or RV64 target\n");
        return 1;
    }
    if (g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG)) {
        fprintf(stderr, "cfabric: --link cannot be combined with --bare-metal/--verilog\n");
        return 1;
    }

    /* Hand the CLI's -I/-D state to the library entry point. */
    char defbuf[64][192];
    const char *defp[64];
    uint32_t n_def = g_cf.cli_def_count;
    for (uint32_t i = 0; i < n_def; i++) {
        snprintf(defbuf[i], sizeof(defbuf[i]), "%s=%s",
                 g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
        defp[i] = defbuf[i];
    }

    int emit_only = (g_cf.cli_flags & CLI_EMIT_ONLY) != 0;
    if (cf_link_sources(g_language, (const char *const *)inputs, n_inputs,
                      (const char *const *)g_cf.inc_dirs, (int)g_cf.inc_dir_count,
                      defp, (int)n_def, emit_only) != 0) {
        if (g_cf.last_err[0]) fprintf(stderr, "%s\n", g_cf.last_err);
        return 1;
    }
    g_cf.lib_mode = 0;

    if (getenv("CF_LINK_DUMP")) {
        FILE *df = fopen(getenv("CF_LINK_DUMP"), "wb");
        if (df) { fwrite(g_cf.jit_buf, 1, g_cf.jit_len, df); fclose(df); }
    }
    if (getenv("CF_LINK_TRACE")) {
        fprintf(stderr, "jit_buf=%p data_arena=%p len=%u data=%u\n",
                (void *)g_cf.jit_buf, (void *)g_cf.data_arena,
                g_cf.jit_len, cf_link_data_end());
    }

    int64_t t1 = cf_now_ns();
    if (g_cf.cli_flags & CLI_DUMP_STATS) {
        fprintf(stderr, "[CFabric link] %d TUs | code=%u B | data=%u B | relocs=%u | compile=%.1f us\n",
                n_inputs, cf_link_code_size(), cf_link_data_size(),
                cf_link_relocation_count(), (double)(t1 - t0) / 1000.0);
    }
    if (emit_only) return 0;

    if (g_cf.target_os == CF_OS_WINDOWS)
        return cf_pe_x64_write(out_path, true);

    void *entry = cf_link_entry();
    if (!entry) {
        fprintf(stderr, "cfabric: linked program has no main()\n");
        return 1;
    }

    char *p_argv[64];
    int pi = 0;
    p_argv[pi++] = (char *)inputs[0];
    for (int i = prog_start; i < argc && pi < 63; i++) p_argv[pi++] = argv[i];
    p_argv[pi] = NULL;

    int (*entry_fn)(int, char **) = (int (*)(int, char **))entry;
    return entry_fn(pi, p_argv);
}

int main(int argc, char **argv) {
    g_cf.lib_mode    = 0;
    g_cf.cli_flags   = 0;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os   = HOST_OS;
    g_cf.cli_def_count = 0;
    g_cf.base_dir[0]   = '\0';
    const char *grow_env = getenv("CF_GROW_BUFFERS");
    if (grow_env && grow_env[0] && strcmp(grow_env, "0") != 0)
        g_cf.allow_buffer_growth = true;

    uint64_t gpu_args[256] = {0};
    int      gpu_nargs = 0;
    unsigned gpu_threads = 1;
    const char *input_arg = NULL;
    const char *out_path  = NULL;
    int prog_arg_start    = argc;
    char *link_inputs[256];
    const char *vala_inputs[256];
    int vala_input_count = 0;
    char **native_inputs = NULL;
    int   native_count = 0;
    const char *dependency_target = NULL;
    bool  dependency_scan = false;
    bool  shared = false;
    bool  compile_only = false;
    bool  checked_no_opt = false;
    bool link_mode = false;
    bool cf_linker = false;   /* --linker=cfabric: link native inputs in-process */
    if (needs_native_link(argc, argv, &compile_only, &link_mode)) {
        native_inputs = malloc((size_t)argc * sizeof(*native_inputs));
        if (!native_inputs) cf_die(0, "cannot allocate linker inputs");
    }
    if (compile_only) g_cf.cli_flags |= CLI_HOSTED_OBJ;
    int   link_count = 0;
    int   link_jobs  = 0;   /* 0 = pick a default at link time */
#if CF_FRONTEND_VALA
    bool  posix_package = false;
#endif

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--version") == 0) {
            printf("cfabric %s (%s)\n", CFABRIC_VERSION, arch_label(HOST_ARCH));
            return 0;
        }
        if (link_mode && strcmp(a, "--") == 0) { prog_arg_start = i + 1; break; }
        if (link_mode && a[0] != '-') {
            if (link_count >= 256) {
                fprintf(stderr, "cfabric: too many input files (max 256)\n");
                return 1;
            }
            link_inputs[link_count++] = argv[i];
            continue;
        }
        if (input_arg && !(g_cf.cli_flags & CLI_INLINE_CODE) &&
            input_language(input_arg) == CF_LANG_VALA && a[0] != '-' &&
            source_suffix(a, ".vala")) {
            if (!vala_input_count) vala_inputs[vala_input_count++] = input_arg;
            if (vala_input_count == 256) cf_die(0, "too many Vala inputs (max 256)");
            vala_inputs[vala_input_count++] = a;
            continue;
        }
        if (vala_input_count && !strcmp(a, "-o")) {
            if (i + 1 >= argc) cf_die(0, "-o requires an output path");
            out_path = argv[++i];
            continue;
        }
        if (input_arg != NULL && !(g_cf.cli_flags & CLI_HOSTED_OBJ)) {
            bool vala_separator = !(g_cf.cli_flags & CLI_INLINE_CODE) &&
                input_language(input_arg) == CF_LANG_VALA && !strcmp(a, "--");
            prog_arg_start = i + vala_separator;
            break;
        }
        /* In ordinary mode these remain compiler-driver compatibility flags. */
        if (strcmp(a, "-O0") == 0) { checked_no_opt = true; continue; }
        if (strcmp(a, "--gc-functions") == 0) { g_cf.cli_flags |= CLI_GC_FUNCTIONS; continue; }
        if (strncmp(a, "--keep-function=", 16) == 0) {
            cf_function_gc_add_root(a + 16);
            continue;
        }
        if (strcmp(a, "-O1") == 0 || strcmp(a, "-O2") == 0 || strcmp(a, "-O3") == 0 ||
            strcmp(a, "-Os") == 0 || strcmp(a, "-Og") == 0) {
            checked_no_opt = false;
            continue;
        }
        if (is_ignored_option(a)) continue;
        if (strcmp(a, "-M") == 0) {
            dependency_scan = true;
            g_cf.cli_flags |= CLI_HOSTED_OBJ;
            continue;
        }
        if (strcmp(a, "-MT") == 0) {
            if (i + 1 >= argc) cf_die(0, "-MT requires a dependency target");
            dependency_target = argv[++i];
            continue;
        }
        if (strcmp(a, "--grow-buffers") == 0) { g_cf.allow_buffer_growth = true; continue; }
        if (strncmp(a, "-x", 2) == 0) {
            if (!a[2]) {
                if (i + 1 >= argc || argv[i + 1][0] == '-') cf_die(0, "-x requires a language");
                i++;
            }
            /* Consume the language switch and keep the usual input detection. */
            continue;
        }
        if ((compile_only || dependency_scan) && !native_inputs && is_link_option(a)) {
            if (link_option_has_arg(a) && ++i >= argc) cf_die(0, "%s requires an argument", a);
            continue;
        }
        if (strcmp(a, "--link") == 0) { link_mode = true; continue; }
        if (strcmp(a, "--linker=cfabric") == 0) { cf_linker = true;  continue; }
        if (strcmp(a, "--linker=system")  == 0) { cf_linker = false; continue; }
        if (strcmp(a, "--jobs") == 0) {
            if (i + 1 >= argc) cf_die(0, "--jobs requires a worker count");
            link_jobs = atoi(argv[++i]);
            continue;
        }
        if (strncmp(a, "--jobs=", 7) == 0) {
            link_jobs = atoi(a + 7);
            continue;
        }
        if (strcmp(a, "--netlist") == 0)    { g_cf.cli_flags |= CLI_DUMP_NETLIST; continue; }
        if (strcmp(a, "--heatmap") == 0)    { g_cf.cli_flags |= CLI_HEATMAP;      continue; }
        if (strcmp(a, "--timing") == 0)     { g_cf.cli_flags |= CLI_TIMING;       continue; }
        if (strncmp(a, "--timing=", 9) == 0) {
            cf_set_timing_unit(atof(a + 9));
            g_cf.cli_flags |= CLI_TIMING;
            continue;
        }
        if (strncmp(a, "--profile-gen=", 14) == 0) {
            snprintf(g_cf_pgo_gen_path, sizeof(g_cf_pgo_gen_path), "%s", a + 14);
            continue;
        }
        if (strncmp(a, "--profile-use=", 14) == 0) {
            snprintf(g_cf_pgo_use_path, sizeof(g_cf_pgo_use_path), "%s", a + 14);
            continue;
        }
        if (strcmp(a, "--disasm") == 0)     { g_cf.cli_flags |= CLI_DUMP_DISASM;  continue; }
        if (strcmp(a, "--stats") == 0)      { g_cf.cli_flags |= CLI_DUMP_STATS;   continue; }
        if (strcmp(a, "--checked") == 0)    { g_cf.cli_flags |= CLI_CHECKED;      continue; }
        if (strcmp(a, "--overflow-checks") == 0) { g_cf.cli_flags |= CLI_OVERFLOW; continue; }
        if (strcmp(a, "--tforth-unsafe") == 0) { g_cf.cli_flags |= CLI_TFORTH_UNSAFE; continue; }
        if (strcmp(a, "--tforth-direct") == 0) { g_cf.cli_flags |= CLI_TFORTH_DIRECT; continue; }
        if (strcmp(a, "--opt-bin") == 0 && i + 1 < argc) {
            const char *in_bin = argv[++i];
            const char *out_bin = in_bin;
            for (int j = i + 1; j + 1 < argc; j++) {
                if (strcmp(argv[j], "-o") == 0) { out_bin = argv[j + 1]; break; }
            }
            return cf_binopt_file(in_bin, out_bin, 1, NULL);
        }
        if (strcmp(a, "--emit-only") == 0)  { g_cf.cli_flags |= CLI_EMIT_ONLY;    continue; }
        if (!strcmp(a, "--pkg") || !strncmp(a, "--pkg=", 6)) {
            const char *name = a[5] == '=' ? a + 6 : (i + 1 < argc ? argv[++i] : "");
#if CF_FRONTEND_VALA
            if (!strcmp(name, "posix")) {
                posix_package = true;
                continue;
            }
#endif
            if (!g_cf.packages) g_cf.packages = cf_pkg_config_new();
            cf_pkg_config_add(g_cf.packages, name);
            continue;
        }
        CfFrontendOption frontend_option = cf_frontend_option(argc, argv, &i);
        if (frontend_option == CF_FRONTEND_EXIT) {
            free(native_inputs);
            return 0;
        }
        if (frontend_option == CF_FRONTEND_HANDLED) continue;
        if (strncmp(a, "--lang=", 7) == 0) {
            g_language = cf_frontend_parse(a + 7);
            if (g_language == CF_LANG_AUTO && strcmp(a + 7, "auto") != 0)
                cf_die(0, "unknown --lang=%s", a + 7);
            continue;
        }
        if (strcmp(a, "--verilog") == 0)          { g_cf.cli_flags |= CLI_VERILOG;          continue; }
        if (strcmp(a, "--verilog-comb-div") == 0) { g_cf.cli_flags |= CLI_VERILOG_COMB_DIV; continue; }
        if (strcmp(a, "--verilog-stream") == 0)   { g_cf.cli_flags |= CLI_VERILOG_STREAM;   continue; }
        if (strcmp(a, "--tb") == 0)               { g_verilog_tb = true;                    continue; }
        if (strcmp(a, "--bare-metal") == 0) { g_cf.cli_flags |= CLI_BARE_METAL;   continue; }
        if (strcmp(a, "--exe") == 0)        { g_cf.cli_flags |= CLI_HOSTED_EXE;  continue; }
        if (strcmp(a, "-c") == 0)           { g_cf.cli_flags |= CLI_HOSTED_OBJ;  continue; }
        if (strcmp(a, "-fPIC") == 0)        { g_cf.cli_flags |= CLI_PIC;         continue; }
        if (strncmp(a, "-std=", 5) == 0) {
            const char *s = a + 5;
            if (strcmp(s, "c99") == 0 || strcmp(s, "gnu99") == 0 || strcmp(s, "iso9899:1999") == 0) {
                g_cf.c_std = 99;
            } else if (strcmp(s, "c11") == 0 || strcmp(s, "gnu11") == 0 || strcmp(s, "iso9899:2011") == 0) {
                g_cf.c_std = 11;
            } else if (strcmp(s, "c17") == 0 || strcmp(s, "c18") == 0 ||
                       strcmp(s, "gnu17") == 0 || strcmp(s, "gnu18") == 0 ||
                       strcmp(s, "iso9899:2017") == 0 || strcmp(s, "iso9899:2018") == 0) {
                g_cf.c_std = 17;
            } else if (strcmp(s, "c23") == 0 || strcmp(s, "c2x") == 0 ||
                       strcmp(s, "gnu23") == 0 || strcmp(s, "gnu2x") == 0 ||
                       strcmp(s, "iso9899:2024") == 0) {
                g_cf.c_std = 23;
            } else {
                cf_die(0, "unsupported C standard '%s'", a);
            }
            continue;
        }
        if (is_shared_option(a)) {
            shared = true;
            if (!native_inputs) native_inputs = malloc((size_t)argc * sizeof(*native_inputs));
            if (!native_inputs) cf_die(0, "cannot allocate linker inputs");
            continue;
        }
        if (strcmp(a, "--arch=arm64") == 0 || strcmp(a, "--arch=aarch64") == 0) {
            g_cf.target_arch = ARCH_ARM64; continue;
        }
        if (strcmp(a, "--arch=x64") == 0 || strcmp(a, "--arch=x86_64") == 0 || strcmp(a, "--arch=x86-64") == 0) {
            g_cf.target_arch = ARCH_X64; continue;
        }
        if (strcmp(a, "--arch=i686") == 0 || strcmp(a, "--arch=i386") == 0 ||
            strcmp(a, "--arch=x86") == 0 || strcmp(a, "--arch=ia32") == 0) {
            g_cf.target_arch = ARCH_X86;
            if (g_cf.target_cpu == CF_CPU_DEFAULT)
                g_cf.target_cpu = strcmp(a, "--arch=i686") == 0 ? CF_CPU_X86_I686 : CF_CPU_X86_I386;
            continue;
        }
        if (strcmp(a, "--cpu=i686") == 0 || strcmp(a, "--cpu=pentiumpro") == 0) {
            g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I686; continue;
        }
        if (strncmp(a, "-march=", 7) == 0) {
            const char *m = a + 7;
            if (!strcmp(m, "i386") || !strcmp(m, "i486") || !strcmp(m, "i586")) {
                g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I386;
            } else if (!strcmp(m, "i686") || !strcmp(m, "pentiumpro")) {
                g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I686;
            }
            continue;
        }
        if (strcmp(a, "--cpu=i386") == 0) {
            g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I386; continue;
        }
        if (strcmp(a, "--target=x86_64-windows") == 0 ||
            strcmp(a, "--target=x64-windows") == 0 ||
            strcmp(a, "--target=x86_64-pc-windows-msvc") == 0) {
            g_cf.target_arch = ARCH_X64;
            g_cf.target_os   = CF_OS_WINDOWS;
            continue;
        }
        if (strcmp(a, "--os=windows") == 0 || strcmp(a, "--windows") == 0) {
            g_cf.target_os = CF_OS_WINDOWS; continue;
        }
        if (strcmp(a, "--os=host") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_HOST; continue;
        }
        if (strcmp(a, "--os=linux") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_LINUX; continue;
        }
        if (strcmp(a, "--os=macos") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_MACOS; continue;
        }
        if (strcmp(a, "--os=ios") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_IOS; continue;
        }
        if (strcmp(a, "--os=freebsd") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_FREEBSD; continue;
        }
        if (strcmp(a, "--os=netbsd") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_NETBSD; continue;
        }
        if (strcmp(a, "--os=openbsd") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_OPENBSD; continue;
        }
        if (strcmp(a, "--os=android") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_ANDROID; continue;
        }
        if (strcmp(a, "--arch=rv64") == 0 || strcmp(a, "--arch=riscv64") == 0 || strcmp(a, "--arch=riscv") == 0) {
            g_cf.target_arch = ARCH_RV64; continue;
        }
        if (strcmp(a, "--arch=xtensa") == 0 || strcmp(a, "--arch=esp32") == 0 ||
            strcmp(a, "--arch=esp32s2") == 0 || strcmp(a, "--arch=esp32s3") == 0) {
            g_cf.target_arch = ARCH_XTENSA; continue;
        }
        if (strcmp(a, "--arch=z80") == 0) {
            g_cf.target_arch = ARCH_Z80;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=gb") == 0 || strcmp(a, "--arch=sm83") == 0) {
            g_cf.target_arch = ARCH_Z80;
            g_cf.z80_is_gb = 1u;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=6502") == 0) {
            g_cf.target_arch = ARCH_6502;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=68000") == 0 || strcmp(a, "--arch=m68k") == 0) {
            g_cf.target_arch = ARCH_M68K;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=8086") == 0 || strcmp(a, "--arch=i8086") == 0 ||
            strcmp(a, "--arch=msdos") == 0 || strcmp(a, "--arch=dos16") == 0 ||
            strcmp(a, "--target=i8086-msdos") == 0 || strcmp(a, "--target=msdos") == 0) {
            g_cf.target_arch = ARCH_I8086;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=pdp11") == 0 || strcmp(a, "--arch=pdp") == 0 ||
            strcmp(a, "--arch=pdp-11") == 0 || strcmp(a, "--target=pdp11") == 0 ||
            strcmp(a, "--target=pdp11-bare") == 0) {
            g_cf.target_arch = ARCH_PDP11;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=wasm") == 0 || strcmp(a, "--wasm") == 0) {
            g_cf.target_arch = ARCH_WASM; continue;
        }
        if (strcmp(a, "--gpu=cuda") == 0 || strcmp(a, "--arch=cuda") == 0) {
            g_cf.target_arch = ARCH_CUDA; continue;
        }
        if (strcmp(a, "--gpu=hip") == 0 || strcmp(a, "--arch=hip") == 0) {
            g_cf.target_arch = ARCH_HIP; continue;
        }
        if (strcmp(a, "--gpu=metal") == 0 || strcmp(a, "--arch=metal") == 0) {
            g_cf.target_arch = ARCH_METAL; continue;
        }
        if (strncmp(a, "--gpu-dump=", 11) == 0) {
            out_path = a + 11;
            g_cf.cli_flags |= CLI_GPU_DUMP;
            continue;
        }
        if (strcmp(a, "--gpu-run") == 0) { g_cf.cli_flags |= CLI_GPU_RUN; continue; }
        if (strcmp(a, "--gpu-persistent-dump") == 0) { g_cf.cli_flags |= CLI_GPU_PERSIST; continue; }
        if (strcmp(a, "--gpu-auto-loop") == 0) { g_cf.cli_flags |= CLI_GPU_AUTOLOOP; continue; }
        if (strncmp(a, "--gpu-kernel=", 13) == 0) {
            g_cf.cli_flags |= CLI_GPU_KERNEL;
            cf_gpu_set_kernel_filter(a + 13);
            continue;
        }
        if (strncmp(a, "--gpu-threads=", 14) == 0) {
            gpu_threads = (unsigned)strtoul(a + 14, NULL, 0);
            if (!gpu_threads) gpu_threads = 1;
            continue;
        }
        if (strncmp(a, "--gpu-arg=", 10) == 0) {
            if (gpu_nargs >= 16) cf_die(0, "at most 16 --gpu-arg values");
            gpu_args[gpu_nargs++] = (uint64_t)strtoll(a + 10, NULL, 0);
            continue;
        }
        if (strcmp(a, "--wasm-names") == 0) {
            g_cf.target_arch = ARCH_WASM;
            g_cf.cli_flags |= CLI_WASM_NAMES;
            continue;
        }
        if (strcmp(a, "--parallel") == 0) {
            g_cf.par_threads = cf_hw_threads(); continue;
        }
        if (strncmp(a, "--parallel=", 11) == 0) {
            int n = atoi(a + 11);
            g_cf.par_threads = (n > 0) ? n : 0;
            continue;
        }
        if (strncmp(a, "--par-unroll=", 13) == 0) {
            int n = atoi(a + 13);
            g_cf.par_threads = (n > 0) ? n : 0;
            g_cf.par_unroll  = 1;
            continue;
        }
        if (strcmp(a, "--zbb") == 0 || strcmp(a, "--arch=rv64_zbb") == 0 ||
            strcmp(a, "--arch=rv64-zbb") == 0) {
            g_cf.target_arch = ARCH_RV64;
            g_cf.cli_flags |= CLI_ZBB;
            continue;
        }
        if (strcmp(a, "--density") == 0) {
            g_cf.cli_flags |= CLI_DENSITY;
            continue;
        }
        if (strcmp(a, "-o") == 0) {
            if (i + 1 >= argc) cf_die(0, "-o requires an output path");
            out_path = argv[++i];
            continue;
        }
        if (strcmp(a, "-e") == 0 && i + 1 < argc) {
            if (input_arg) cf_die(0, "-c expects a single input");
            g_cf.cli_flags |= CLI_INLINE_CODE;
            input_arg = argv[++i];
            continue;
        }
        if (strncmp(a, "-I", 2) == 0) {
            const char *dir = (a[2] != '\0') ? (a + 2) : ((i + 1 < argc) ? argv[++i] : NULL);
            if (dir) cf_add_include_dir(dir);
            continue;
        }
        if (strncmp(a, "-D", 2) == 0) {
            const char *def = (a[2] != '\0') ? (a + 2) : ((i + 1 < argc) ? argv[++i] : NULL);
            add_define(def);
            continue;
        }
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_usage();
            free(native_inputs);
            return 0;
        }
        if (native_inputs) {
            if (a[0] == '-' && !is_link_option(a)) cf_die(0, "unsupported link option '%s'", a);
            native_inputs[native_count++] = argv[i];
            if (link_option_has_arg(a)) {
                if (i + 1 >= argc) cf_die(0, "%s requires an argument", a);
                native_inputs[native_count++] = argv[++i];
            }
            continue;
        }
        if ((g_cf.cli_flags & CLI_HOSTED_OBJ) && a[0] == '-') cf_die(0, "unsupported option '%s'", a);
        if (input_arg) cf_die(0, "-c expects a single input");
        input_arg = a;
    }

#if CF_FRONTEND_V
    static const char *const platform_names[] = {
        [OS_SEL_LINUX] = "linux", [OS_SEL_MACOS] = "macos", [OS_SEL_IOS] = "ios",
        [OS_SEL_FREEBSD] = "freebsd", [OS_SEL_NETBSD] = "netbsd", [OS_SEL_OPENBSD] = "openbsd",
        [OS_SEL_ANDROID] = "android",
    };
    g_cf.target_platform = cf_target_windows() ? "windows" : platform_names[g_os_sel];
#endif
    bool gpu_mode = (g_cf.target_arch == ARCH_CUDA || g_cf.target_arch == ARCH_HIP ||
                     g_cf.target_arch == ARCH_METAL);
#if CF_FRONTEND_VALA
    vala_cli_prepare_api(shared && uses_vala_source(native_inputs, native_count));
#endif
    if ((g_cf.cli_flags & CLI_OVERFLOW) && !cf_target_checks_overflow())
        cf_die(0, "--overflow-checks requires ARM64, x86-64, RV64 or wasm");
    if (g_cf.cli_flags & CLI_CHECKED) {
        if (!CF_FRONTEND_CHECKED_C) cf_die(0, "checked C was disabled at build time");
        g_cf.no_opt = checked_no_opt;
        bool native_arch = g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64;
        bool trailing_rtl_path = (g_cf.cli_flags & CLI_VERILOG) && !out_path &&
                                 prog_arg_start == argc - 2 && prog_arg_start >= 0 &&
                                 !strcmp(argv[prog_arg_start], "-o");
        if (dependency_scan || link_mode || native_inputs || g_cf.par_threads || g_cf.par_unroll ||
            (g_cf.cli_flags & (CLI_HOSTED_EXE | CLI_BARE_METAL)) || !native_arch ||
            g_cf.target_os != HOST_OS ||
            (prog_arg_start < argc && !trailing_rtl_path) ||
            (!(g_cf.cli_flags & (CLI_VERILOG | CLI_HOSTED_OBJ)) &&
             (!(g_cf.cli_flags & CLI_EMIT_ONLY) || out_path)))
            cf_die(0, "--checked requires --emit-only, native ARM64 -c, or --verilog on a single C input");
    }
    if (g_cf.target_os == CF_OS_WINDOWS) {
        if (g_cf.target_arch != ARCH_X64)
            cf_die(0, "Windows support currently targets x86-64 only");
        if (g_cf.par_threads > 0)
            cf_die(0, "--parallel is not available for the Windows target yet");
        if (shared || native_inputs)
            cf_die(0, "Windows DLL/shared-library output is not implemented yet");
        if (g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG) ||
            g_cf.target_arch == ARCH_WASM || g_cf.target_arch == ARCH_CUDA ||
            g_cf.target_arch == ARCH_HIP || g_cf.target_arch == ARCH_METAL ||
            g_cf.target_arch == ARCH_XTENSA)
            cf_die(0, "Windows x64 is a hosted PE/COFF target; --bare-metal/--verilog/--wasm/GPU are not available");
    }
    if (gpu_mode) {
        if (link_mode || native_inputs)
            cf_die(0, "GPU targets cannot be combined with native linking or --link");
        if (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_HOSTED))
            cf_die(0, "GPU targets cannot be combined with --verilog, --bare-metal, -c or --exe");
        if (g_cf.par_threads > 0)
            cf_die(0, "GPU targets replace --parallel; remove it");
        if (out_path) g_cf.cli_flags |= CLI_GPU_DUMP;
    }

    bool special_output = gpu_mode || g_cf.target_arch == ARCH_WASM ||
                          (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL));
#if CF_FRONTEND_VALA
    size_t checked_packages;
    char *const *checked_requests = cf_pkg_config_requests(g_cf.packages, &checked_packages);
    bool checked_package_set = !checked_packages ||
        (checked_packages == 1 && !strcmp(checked_requests[0], "gio-2.0"));
    if ((g_cf.cli_flags & CLI_CHECKED_VIEWS) &&
        (dependency_scan || link_mode || native_inputs || vala_input_count || special_output || !checked_package_set ||
         g_cf.par_threads || g_cf.par_unroll || g_cf.target_os != HOST_OS ||
         (g_cf.target_arch != HOST_ARCH && !(g_cf.cli_flags & CLI_EMIT_ONLY)) ||
         (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
         (g_cf.cli_flags & (CLI_CHECKED | CLI_HOSTED)) || out_path))
        cf_die(0, "--checked-views requires a single Vala source in native JIT or --emit-only mode");
#endif
    if ((g_cf.cli_flags & CLI_DENSITY) && (gpu_mode || (g_cf.cli_flags & CLI_VERILOG)))
        cf_die(0, "--density is not meaningful for GPU or Verilog output");
    /* The Xtensa backend currently emits a bare-metal image only; there is no
     * hosted/object path and no in-process execution on a non-Xtensa host. */
    if (g_cf.target_arch == ARCH_XTENSA && !(g_cf.cli_flags & CLI_BARE_METAL))
        cf_die(0, "Xtensa requires --bare-metal -o <output.elf> (ESP32 image)");
    /* IA-32 is available as a bare-metal Multiboot image or (-c) as an
     * ELF32 relocatable object; there is no in-process IA-32 JIT. */
    if (g_cf.target_arch == ARCH_X86 && !cf_linker &&
        !(g_cf.cli_flags & (CLI_BARE_METAL | CLI_HOSTED_OBJ)))
        cf_die(0, "IA-32 requires --bare-metal -o <output.elf> or -c -o <output.o>");
    /* 8086 is a real-mode MS-DOS .COM target; there is no hosted path. */
    if (g_cf.target_arch == ARCH_I8086 && !(g_cf.cli_flags & CLI_BARE_METAL))
        cf_die(0, "8086 requires -o <output.com> (MS-DOS real-mode image)");
    if (g_cf.target_arch == ARCH_I8086 && g_cf.par_threads > 0)
        cf_die(0, "--parallel is not available for the 8086 target");
    if (g_cf.target_arch == ARCH_PDP11 && g_cf.par_threads > 0)
        cf_die(0, "--parallel is not available for the PDP-11 target");
    if (g_cf.target_arch == ARCH_PDP11 && !out_path)
        cf_die(0, "PDP-11 requires -o <output.bin|output.lda|output.sav>");
    if (g_cf.target_arch == ARCH_PDP11)
        g_cf.pdp11_rt11 = (out_path != NULL &&
                           (path_ends_with(out_path, ".sav") ||
                            path_ends_with(out_path, ".SAV"))) ? 1u : 0u;
    if (g_cf.target_arch == ARCH_Z80) {
        g_cf.z80_code_base = 0x010Cu;
        if (out_path) {
            size_t olen = strlen(out_path);
            if (olen >= 4 && strcmp(out_path + olen - 4, ".sna") == 0)
                g_cf.z80_code_base = 0x8000u;
            else if (olen >= 4 && strcmp(out_path + olen - 4, ".rom") == 0)
                g_cf.z80_code_base = 0x4011u;
            else if (olen >= 3 && strcmp(out_path + olen - 3, ".gb") == 0)
                g_cf.z80_is_gb = 1u;
        }
        if (g_cf.z80_is_gb) g_cf.z80_code_base = 0x015Du;
    }
    if (g_cf.target_arch == ARCH_6502) {
        g_cf.m6502_target = 0u;
        g_cf.m6502_code_base = 0x0810u;
        g_cf.m6502_stack_top = 0x9FFFu;
        if (out_path) {
            size_t olen = strlen(out_path);
            if (olen >= 4 && strcmp(out_path + olen - 4, ".prg") == 0) {
                g_cf.m6502_target = 1u;
                g_cf.m6502_code_base = 0x081Du;
                g_cf.m6502_stack_top = 0x9FFFu;
            } else if (olen >= 3 && strcmp(out_path + olen - 3, ".a2") == 0) {
                g_cf.m6502_target = 2u;
                g_cf.m6502_code_base = 0x0810u;
                g_cf.m6502_stack_top = 0x95FFu;
            } else if ((olen >= 3 && strcmp(out_path + olen - 3, ".a1") == 0) ||
                       (olen >= 4 && strcmp(out_path + olen - 4, ".mon") == 0)) {
                g_cf.m6502_target = 3u;
                g_cf.m6502_code_base = 0x0310u;
                g_cf.m6502_stack_top = 0x7FFFu;
            }
        }
    }
    if (g_cf.target_arch == ARCH_M68K) {
        g_cf.m68k_target = 0u;
        g_cf.m68k_code_base = 0x00001000u;
        if (out_path) {
            size_t olen = strlen(out_path);
            if ((olen >= 4 && strcmp(out_path + olen - 4, ".prg") == 0) ||
                (olen >= 4 && strcmp(out_path + olen - 4, ".tos") == 0)) {
                g_cf.m68k_target = 1u;
                g_cf.m68k_code_base = 0x00000000u; /* relocatable / PC-relative GEMDOS TEXT */
            } else if (olen >= 4 && strcmp(out_path + olen - 4, ".adf") == 0) {
                g_cf.m68k_target = 2u;
                g_cf.m68k_code_base = 0x00020000u; /* Chip RAM load address */
            }
        }
    }
    if (g_cf.target_arch == ARCH_I8086)
        g_cf.i8086_code_base = i8086_exe_path(out_path) ? I8086_EXE_CODE_ORG
                                                        : I8086_COM_CODE_ORG;
#if CF_FRONTEND_VALA
    bool vala_source = (input_arg && input_language(input_arg) == CF_LANG_VALA) ||
        ((g_cf.cli_flags & CLI_INLINE_CODE) && g_language == CF_LANG_VALA) ||
        uses_vala_source(native_inputs, native_count) || uses_vala_source(link_inputs, link_count);
    if (vala_source) {
        vala_prepare_bindings(posix_package);
    } else if (posix_package) {
        if (!g_cf.packages) g_cf.packages = cf_pkg_config_new();
        cf_pkg_config_add(g_cf.packages, "posix");
    }
#endif
    configure_packages();
    if (dependency_scan && (g_cf.cli_flags & CLI_GC_FUNCTIONS))
        cf_die(0, "--gc-functions requires code generation");
    if (cf_function_gc_root(0) && !(g_cf.cli_flags & CLI_GC_FUNCTIONS))
        cf_die(0, "--keep-function requires --gc-functions");
    if (g_cf.packages && (special_output || g_cf.target_os != HOST_OS || g_cf.target_arch != HOST_ARCH))
        cf_die(0, "--pkg currently requires the native hosted target");
    if (dependency_target && !dependency_scan) cf_die(0, "-MT requires -M");
    if (dependency_scan) {
        if (!input_arg || native_inputs || link_mode || special_output || out_path ||
            (g_cf.cli_flags & (CLI_HOSTED_EXE | CLI_INLINE_CODE | CLI_EMIT_ONLY)))
            cf_die(0, "-M expects a C source and writes dependencies to standard output");
        const char *source = cf_load_source(input_arg);
        if (!source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            return 1;
        }
#if CF_FRONTEND_C
        if (input_language(input_arg) == CF_LANG_C) {
            if (!cf_write_dependencies(stdout, source, input_arg, dependency_target))
                cf_die(0, "cannot write dependencies");
            return 0;
        }
#endif
        (void)source;
        (void)dependency_target;
        cf_die(0, "-M requires the C frontend");
    }
    /* CF_OBJECT_JOBS also opts x86-64 into serial object-IR batching. */
    if (getenv("CF_OBJECT_JOBS")) g_cf.object_batching = true;
    if (native_inputs) {
        if (link_mode || special_output || (g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_INLINE_CODE | CLI_EMIT_ONLY)) ||
            (shared && (g_cf.cli_flags & CLI_HOSTED_EXE)))
            cf_die(0, "native linking cannot be combined with another output mode");
        if (cf_linker) {
            int rc = cf_link_objects_cli(native_inputs, native_count, out_path ? out_path : "a.out");
            free(native_inputs);
            return rc;
        }
#ifdef CF_HOSTED_POSIX
        if (!native_link_target()) cf_die(0, "native linking requires the host architecture and object format");
        /* A shared library's C sources must be compiled position-independent,
         * whether the serial system-cc path or the --jobs worker compiles them. */
        if (shared) g_cf.cli_flags |= CLI_PIC;
        int rc = link_native(native_inputs, native_count, out_path ? out_path : "a.out", shared, link_jobs);
        free(native_inputs);
        return rc;
#else
        cf_die(0, "native linking is available on Linux and macOS");
#endif
    }
    /* A trailing -o belongs to the program unless an output mode was selected. */
    if (input_arg && !out_path && (special_output || (g_cf.cli_flags & CLI_HOSTED_EXE)) &&
        prog_arg_start == argc - 2 && strcmp(argv[prog_arg_start], "-o") == 0) {
        out_path = argv[prog_arg_start + 1];
        prog_arg_start = argc;
        if (gpu_mode) g_cf.cli_flags |= CLI_GPU_DUMP;
    }
    if (link_mode && g_cf.target_os == CF_OS_WINDOWS)
        g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    if (link_mode && (g_cf.cli_flags & CLI_HOSTED)) {
        cf_die(0, "--link does not write an object or executable in this mode");
    }
    if (link_mode && out_path && g_cf.target_os != CF_OS_WINDOWS)
        cf_die(0, "--link does not write an output file");
    if (link_mode && g_cf.target_os == CF_OS_WINDOWS && !out_path)
        out_path = "a.exe";
    if (out_path && !link_mode && !special_output && !(g_cf.cli_flags & CLI_HOSTED_OBJ))
        g_cf.cli_flags |= CLI_HOSTED_EXE;
#if CF_FRONTEND_VALA
    if (vala_cli.c_header_count) {
#ifdef CF_HOSTED_POSIX
        if (!(g_cf.cli_flags & CLI_HOSTED) || !native_link_target())
#endif
            cf_die(0, "--vala-c-header requires native hosted -c or executable output");
    }
#endif
    if ((g_cf.cli_flags & CLI_PIC) && !(g_cf.cli_flags & CLI_HOSTED)) cf_die(0, "-fPIC requires -c or executable output");
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    const char *hosted_mode = object ? "-c" : "--exe";
    char default_object[PATH_MAX];
    if (g_cf.cli_flags & CLI_HOSTED) {
        if ((g_cf.cli_flags & CLI_HOSTED) == CLI_HOSTED) cf_die(0, "-c and --exe are mutually exclusive");
        if (special_output) cf_die(0, "%s cannot be combined with --wasm, --verilog or --bare-metal", hosted_mode);
        if (g_cf.target_os == CF_OS_WINDOWS) {
            if (g_cf.target_arch != ARCH_X64) cf_die(0, "Windows support currently targets x86-64 only");
            die_trailing_args(argc, argv, prog_arg_start);
            if (!out_path && input_arg && object) {
                const char *source_name = (g_cf.cli_flags & CLI_INLINE_CODE) ? "a" : input_arg;
                const char *slash = strrchr(source_name, '/');
                const char *name = slash ? slash + 1 : source_name;
                const char *suffix = strrchr(name, '.');
                size_t len = suffix && suffix != name ? (size_t)(suffix - name) : strlen(name);
                if (len + sizeof(".obj") > sizeof(default_object)) cf_die(0, "output path is too long");
                snprintf(default_object, sizeof(default_object), "%.*s.obj", (int)len, name);
                out_path = default_object;
            }
            if (!out_path && !object) out_path = "a.exe";
        } else {
#ifdef CF_HOSTED_POSIX
        if (object ? !native_object_target() : !native_link_target())
            cf_die(0, "%s is unavailable for this architecture and object format", hosted_mode);
        die_trailing_args(argc, argv, prog_arg_start);
        if (!out_path && input_arg && object) {
            const char *source_name = (g_cf.cli_flags & CLI_INLINE_CODE) ? "a" : input_arg;
            const char *slash = strrchr(source_name, '/');
            const char *name = slash ? slash + 1 : source_name;
            const char *suffix = strrchr(name, '.');
            size_t len = suffix && suffix != name ? (size_t)(suffix - name) : strlen(name);
            if (len + sizeof(".o") > sizeof(default_object)) cf_die(0, "output path is too long");
            snprintf(default_object, sizeof(default_object), "%.*s.o", (int)len, name);
            out_path = default_object;
        }
        if (!out_path && !object) out_path = "a.out";
#else
        cf_die(0, "%s is available on Linux and macOS", hosted_mode);
#endif
        }
    }

    if (link_jobs != 0 && !link_mode) {
        /* --jobs means "compile these TUs concurrently"; without --link there
         * is exactly one TU, so accepting it would silently do nothing. */
        cf_die(0, "--jobs requires --link or a hosted link");
    }
    if (!(g_cf.cli_flags & CLI_HOSTED)) cf_pkg_config_load(g_cf.packages);
    if (link_mode && link_count > 0) {
        /* The parallel linker needs MAP_SHARED slab/arena mappings, which can
         * only be chosen before the fabric is initialised.  Default to a small
         * worker pool only when there is enough work to pay for the forks. */
        int jobs = link_jobs;
        if (jobs <= 0) {
            const char *env = getenv("CF_LINK_JOBS");
            jobs = env ? atoi(env) : 0;
        }
        if (jobs <= 0) {
            /* Default to parallel only when the link is big enough for the
             * forks to disappear in the compile work.  An explicit --jobs is
             * honoured as given. */
            struct stat st;
            long long src_bytes = 0;
            for (int i = 0; i < link_count; i++)
                if (stat(link_inputs[i], &st) == 0) src_bytes += st.st_size;
            /* Scale the worker pool to the host instead of a fixed 4: an
             * 82-TU Doom link drops from ~120 ms to ~94 ms at 8 workers on an
             * 8-core M1.  Cap at 8 to bound the shared slab/arena footprint. */
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            if (ncpu < 1) ncpu = 4;
            if (ncpu > 8) ncpu = 8;
            if (ncpu > link_count) ncpu = link_count;
            jobs = (link_count >= 8 && src_bytes >= 512 * 1024) ? (int)ncpu : 1;
        }
        if (jobs > 32) jobs = 32;
        if (g_cf.target_os == CF_OS_WINDOWS) jobs = 1;
        cf_link_plan_set(link_count, jobs);
        if (cf_fabric_init() != 0) {
            fprintf(stderr, "cfabric: failed to initialize JIT fabric\n");
            return 1;
        }
        return run_link(link_inputs, link_count, argc, argv,
                        prog_arg_start < argc ? prog_arg_start : argc, out_path);
    }
    if (!input_arg) {
        if (object) cf_die(0, "-c requires an input file");
        print_usage();
        return 1;
    }

#ifdef CF_HOSTED_POSIX
    /* The requested output kind is still tracked by object. */
    if ((g_cf.cli_flags & CLI_HOSTED_EXE) && !cf_target_windows() &&
        (g_cf.target_arch != ARCH_ARM64 || uses_macho_objects() ||
         (g_cf.cli_flags & CLI_GC_FUNCTIONS))) {
        g_cf.cli_flags &= ~CLI_HOSTED_EXE;
        g_cf.cli_flags |= CLI_HOSTED_OBJ;
    }
#endif

    if (cf_fabric_init() != 0) {
        fprintf(stderr, "cfabric: failed to initialize JIT fabric\n");
        return 1;
    }

    CfLanguage lang = input_language(input_arg);
    const char *source = input_arg;
    if (lang == CF_LANG_V && !(g_cf.cli_flags & CLI_INLINE_CODE)) {
        source = NULL; /* The V loader owns its files and accepts directories. */
    } else if (!(g_cf.cli_flags & CLI_INLINE_CODE) && !vala_input_count) {
        source = cf_load_source(input_arg);
        if (!source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            return 1;
        }
    }
    if ((g_cf.cli_flags & CLI_GPU_AUTOLOOP) && lang == CF_LANG_C) {
        const char *rewritten = cf_gpu_autoloop(source);
        if (rewritten == source && g_cf.target_arch == ARCH_METAL)
            g_cf.cli_flags |= CLI_GPU_SERIAL_LOOP;
        source = rewritten;
    }

    if (g_cf_pgo_use_path[0]) cf_pgo_load(g_cf_pgo_use_path);
    if (g_cf_pgo_gen_path[0]) {
        memset(g_cf_pgo_core_counts, 0, sizeof(g_cf_pgo_core_counts));
        memset(g_cf_pgo_lbl_counts,  0, sizeof(g_cf_pgo_lbl_counts));
    }
    HostedPending pending;
    hosted_pending_begin(&pending, input_arg, out_path, lang, object);
#if CF_FRONTEND_V
    if (lang == CF_LANG_V) v_set_output_path(out_path, object);
#endif
#if CF_FRONTEND_VALA
    if (vala_input_count) {
#ifdef CF_HOSTED_POSIX
        if (out_path) {
            for (int i = 0; i < vala_input_count; i++)
                if (same_file(vala_inputs[i], out_path)) cf_die(0, "output '%s' is an input file", out_path);
        }
#endif
        vala_compile_files(vala_inputs, vala_input_count);
    } else
#endif
    cf_frontend_compile(lang, source, (g_cf.cli_flags & CLI_INLINE_CODE) ? NULL : input_arg);
    cf_set_par_threads(g_cf.par_threads);

    bool batched_object = g_cf.object_ir_batched;
    if ((g_cf.cli_flags & CLI_DUMP_NETLIST) && !batched_object) cf_netlist_dump(stderr, NULL);
    if ((g_cf.cli_flags & CLI_HEATMAP) && !batched_object) cf_dump_heatmap();
    if ((g_cf.cli_flags & CLI_TIMING) && !batched_object) cf_dump_timing();
    if ((g_cf.cli_flags & CLI_DUMP_DISASM) && !(g_cf.cli_flags & CLI_VERILOG) &&
        g_cf.target_arch != ARCH_WASM) dump_disasm();

    if (g_cf.target_os == CF_OS_WINDOWS && (g_cf.cli_flags & CLI_HOSTED)) {
        if (g_cf.cli_flags & CLI_EMIT_ONLY) return 0;
        if (lang == CF_LANG_ASM && !(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input_arg, out_path))
            cf_die(0, "output '%s' is the input source file", out_path);
        int rc = object ? cf_coff_x64_write(out_path) : cf_pe_x64_write(out_path, false);
        if (rc == 0 && (g_cf.cli_flags & CLI_DUMP_STATS))
            fprintf(stderr, "[CFabric Windows x64 %s] compile=%.1f us | code=%u B | out=%s\n",
                    object ? "object" : "executable",
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, out_path);
        return rc;
    }
#ifdef CF_HOSTED_POSIX
#if CF_FRONTEND_V
    if (lang == CF_LANG_V && (g_cf.cli_flags & CLI_HOSTED) && !out_path) {
        if (g_cf.cli_flags & CLI_EMIT_ONLY) return 0;
        return run_v_linked(input_arg, argc, argv, prog_arg_start);
    }
#endif
    if (g_cf.cli_flags & CLI_HOSTED) {
        int rc = write_hosted(input_arg, out_path, object, &pending);
        if (rc == 0 && (g_cf.cli_flags & CLI_DUMP_STATS))
            fprintf(stderr, "[CFabric %s] compile=%.1f us (parse=%.1f ir=%.1f opt=%.1f codegen=%.1f) | code=%u B | out=%s\n",
                    object ? "object" : "executable", (double)g_cf.compile_ns / 1000.0,
                    (double)g_cf.parse_ns / 1000.0, (double)g_cf.ir_gen_ns / 1000.0,
                    (double)g_cf.opt_ns / 1000.0, (double)g_cf.codegen_ns / 1000.0,
                    g_cf.jit_len, out_path);
        return rc;
    }
#endif

    /* GPU source emission (PTX or HIP C): no in-process JIT slab is used. */
    if (gpu_mode) {
        if (g_cf.cli_flags & CLI_GPU_PERSIST) cf_gpu_emit_persistent();
        const char *text = cf_gpu_source();
        size_t len = cf_gpu_source_len();
        if (out_path) {
            if (!cf_write_file(out_path, text, len))
                cf_die(0, "cannot write GPU source file '%s': %s", out_path, strerror(errno));
        } else if (!(g_cf.cli_flags & CLI_GPU_RUN) && len && fwrite(text, 1, len, stdout) != len) {
            cf_die(0, "short write of GPU source");
        }
        if (g_cf.cli_flags & CLI_GPU_RUN) {
            if (cf_gpu_launch(text, gpu_args, 256,
                              g_cf.target_arch != ARCH_METAL && g_cf.data_used ? g_cf.data_arena : NULL,
                              cf_gpu_device_extra_bytes(gpu_threads),
                              1, gpu_threads) != 0) {
                fprintf(stderr, "cfabric: %s\n", g_cf.last_err);
                return 1;
            }
            printf("result=%llu\n", (unsigned long long)gpu_args[255]);
        }
        return 0;
    }

    /* Mode 1: Verilog-2001 HLS RTL emission */
    if (g_cf.cli_flags & CLI_VERILOG) {
        int out_fd = STDOUT_FILENO;
        if (out_path) {
            out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd < 0) cf_die(0, "cannot create Verilog file '%s'", out_path);
        }
        cf_verilog_emit(out_fd);
        if (g_verilog_tb) cf_verilog_emit_tb(out_fd);
        if (out_path) close(out_fd);
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Verilog] compile=%.1f us | nodes=%u live=%u mux=%u dsp=%u\n",
                    (double)g_cf.compile_ns / 1000.0, g_cf.node_count, g_cf.stat_nodes_live,
                    g_cf.stat_mux_gates, g_cf.stat_dsp_fusions);
        }
        return 0;
    }

    /* Mode 2: WebAssembly module emission */
    if (g_cf.target_arch == ARCH_WASM) {
        if (!out_path) cf_die(0, "--wasm requires -o <output.wasm>");
        if (!cf_write_file(out_path, g_cf.jit_buf, g_cf.jit_len))
            cf_die(0, "cannot write '%s': %s", out_path, strerror(errno));
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric WASM] compile=%.1f us | module=%u B | out=%s\n",
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, out_path);
        }
        return 0;
    }

    /* Mode 2: Bare-Metal Kernel Emission (ARM64 EL1, x86-64 Long Mode, or RISC-V 64 M-Mode) */
    if (g_cf.cli_flags & CLI_BARE_METAL) {
        if (!out_path) cf_die(0, "--bare-metal requires -o <output_path>");
        if (g_cf.target_arch == ARCH_ARM64) {
            if (!cf_write_file(out_path, g_cf.jit_buf, g_cf.jit_len))
                cf_die(0, "cannot write '%s': %s", out_path, strerror(errno));
        } else if (g_cf.target_arch == ARCH_RV64) {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_rv64_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                 g_cf.cores[g_cf.main_core_id].jit_offset,
                                 init_off, g_cf.init_core_id >= 0,
                                 (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_XTENSA) {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_xtensa_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                   g_cf.cores[g_cf.main_core_id].jit_offset,
                                   init_off, g_cf.init_core_id >= 0,
                                   (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_Z80) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=z80 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_z80_write_com(out_path, g_cf.jit_buf, g_cf.jit_len,
                                g_cf.cores[g_cf.main_core_id].jit_offset,
                                init_off, g_cf.init_core_id >= 0,
                                (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_6502) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=6502 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_6502_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                             g_cf.cores[g_cf.main_core_id].jit_offset,
                             init_off, g_cf.init_core_id >= 0,
                             (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_M68K) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=68000 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_68k_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                            g_cf.cores[g_cf.main_core_id].jit_offset,
                            init_off, g_cf.init_core_id >= 0,
                            (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_I8086) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=8086 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            if (i8086_exe_path(out_path))
                cf_bm_i8086_write_exe(out_path, g_cf.jit_buf, g_cf.jit_len,
                                      g_cf.cores[g_cf.main_core_id].jit_offset,
                                      init_off, g_cf.init_core_id >= 0,
                                      (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
            else
                cf_bm_i8086_write_com(out_path, g_cf.jit_buf, g_cf.jit_len,
                                      g_cf.cores[g_cf.main_core_id].jit_offset,
                                      init_off, g_cf.init_core_id >= 0,
                                      (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_PDP11) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=pdp11 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_pdp11_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                              g_cf.cores[g_cf.main_core_id].jit_offset,
                              init_off, g_cf.init_core_id >= 0,
                              (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_X86) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=i686 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_x86_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                g_cf.cores[g_cf.main_core_id].jit_offset,
                                init_off, g_cf.init_core_id >= 0,
                                (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_x64_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                g_cf.cores[g_cf.main_core_id].jit_offset, init_off, g_cf.init_core_id >= 0,
                                (const uint8_t *)g_cf.str_pool, g_cf.str_used);
        }
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Bare-Metal %s] compile=%.1f us | code=%u B | cores=%u | out=%s\n",
                    arch_label(g_cf.target_arch),
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, g_cf.core_count, out_path);
        }
        return 0;
    }

    /* Mode 3: Direct JIT Execution (requires target_arch == HOST_ARCH) */
    if (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS) {
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Cross-%s] compile=%.1f us | code=%u B | live=%u mux=%u dsp=%u\n",
                    arch_label(g_cf.target_arch),
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len,
                    g_cf.stat_nodes_live, g_cf.stat_mux_gates, g_cf.stat_dsp_fusions);
        }
        return 0;
    }

    if (g_cf.cli_flags & CLI_EMIT_ONLY) {
        /* Native emission succeeded (every extern resolved); stop before the
         * entry point so tools can check "does this compile?" without running. */
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr,
                    "[CFabric %s] compile=%.1f us | code=%u B | nodes=%u live=%u\n",
                    arch_label(g_cf.target_arch),
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len,
                    g_cf.node_count, g_cf.stat_nodes_live);
        }
        return 0;
    }

    if (g_cf.main_core_id < 0) {
        cf_die(0, "no main() function found");
    }

    /* Build prog_argc / prog_argv for C main(int argc, char **argv) */
    char  *p_argv_buf[64];
    p_argv_buf[0] = (char *)input_arg;
    int pi = 1;
    for (int i = prog_arg_start; i < argc && pi < 63; i++) {
        p_argv_buf[pi++] = argv[i];
    }
    p_argv_buf[pi] = NULL;

    int64_t t0 = cf_now_ns();
    if (g_cf.init_core_id >= 0) {
        void (*init_fn)(void) = (void (*)(void))(void *)(g_cf.jit_buf + g_cf.cores[g_cf.init_core_id].jit_offset);
        init_fn();
    }
    int (*entry)(int, char **) = (int (*)(int, char **))(void *)(g_cf.jit_buf + g_cf.cores[g_cf.main_core_id].jit_offset);
    int rc = entry(pi, p_argv_buf);
    int64_t t1 = cf_now_ns();
    g_cf.exec_ns = t1 - t0;
    if (g_cf_pgo_gen_path[0]) cf_pgo_save(g_cf_pgo_gen_path);

    if (g_cf.cli_flags & CLI_DUMP_STATS) {
        fprintf(stderr,
                "[CFabric %s] compile=%.1f us (parse=%.1f ir=%.1f opt=%.1f codegen=%.1f) | exec=%.3f ms | code=%u B | "
                "nodes=%u live=%u dead=%u fold=%u dsp=%u mux=%u tail=%u\n",
                arch_label(g_cf.target_arch),
                (double)g_cf.compile_ns / 1000.0,
                (double)g_cf.parse_ns / 1000.0,
                (double)g_cf.ir_gen_ns / 1000.0,
                (double)g_cf.opt_ns / 1000.0,
                (double)g_cf.codegen_ns / 1000.0,
                (double)g_cf.exec_ns / 1000000.0,
                g_cf.jit_len, g_cf.node_count, g_cf.stat_nodes_live, g_cf.stat_dead_pruned,
                g_cf.stat_const_fold, g_cf.stat_dsp_fusions, g_cf.stat_mux_gates, g_cf.stat_tail_calls);
    }

    return rc;
}
