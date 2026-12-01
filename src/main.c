/* ============================================================================
 * CFabric — Dual-ISA (ARM64 & x86-64) CLI Driver, Netlist/Disasm Dumper & Stats
 * Usage:
 *   ./cfabric [options] <file.c> [prog_args...]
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
#include "cfabric.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#if defined(__linux__) && defined(__aarch64__)
#include <errno.h>
#include <limits.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char **environ;
#endif

static const char *arch_label(int arch) {
    if (arch == ARCH_ARM64) return "ARM64";
    if (arch == ARCH_RV64)  return "RV64";
    return "x86-64";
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
        "Usage: cfabric [options] <file.c> [prog_args...]\n"
        "       cfabric [options] -e \"<c_code>\"\n"
        "Options:\n"
        "  --arch=arm64|x64|rv64|wasm  Target ISA (default: %s)\n"
        "  --version              Print the CFabric version and host ISA\n"
        "  --zbb                  RV64: use Zbb (cpop/ctz) instead of SWAR sequences\n"
        "  --wasm-names           wasm: emit the \"name\" section (debug symbols)\n"
        "  --netlist              Print synthesized FPGA circuit netlist\n"
        "  --disasm               Dump emitted machine-code hex bitstream\n"
        "  --stats                Print compile/run telemetry\n"
        "  --emit-only            Compile and emit, then stop before running (native)\n"
        "  --link a.c b.c ...     Compile each file separately and link them (ARM64)\n"
        "  --parallel[=N]         Split eligible loops across N threads (default: all CPUs)\n"
        "  --par-unroll[=N]       Force spatial unroll (N lanes, no threads; testing)\n"
        "  --verilog              Emit Verilator-clean Verilog-2001 RTL\n"
        "  --bare-metal           Emit bootable bare-metal kernel (-o path)\n"
        "  --exe                  Emit a Linux ARM64 executable (default: a.out)\n"
        "  -c                     Emit a Linux ARM64 ELF object (default: <source>.o)\n"
        "  -fPIC                  Enable the PIC macros for hosted output\n"
        "  -o <path>              Output path (before source, or after it in an output mode)\n"
        "  -I <dir>               Add #include search directory\n"
        "  -D NAME[=VAL]          Define macro\n",
        HOST_ARCH == ARCH_ARM64 ? "arm64" : (HOST_ARCH == ARCH_RV64 ? "rv64" : "x64"));
}

static int load_source(const char *path) {
    const char *slash = strrchr(path, '/');
    if (slash) {
        size_t dl = (size_t)(slash - path);
        if (dl >= sizeof(g_cf.base_dir)) dl = sizeof(g_cf.base_dir) - 1;
        memcpy(g_cf.base_dir, path, dl);
        g_cf.base_dir[dl] = '\0';
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "cfabric: cannot open '%s'\n", path);
        return -1;
    }
    ssize_t n = read(fd, g_cf.src_buf, SRC_BUF_SIZE - 1);
    if (n < 0) n = 0;
    /* A file larger than the buffer used to be cut mid-token and then compiled
     * as if that were the whole translation unit. */
    int too_big = 0;
    if (n >= SRC_BUF_SIZE - 1) {
        char extra;
        too_big = (read(fd, &extra, 1) == 1);
    }
    close(fd);
    if (too_big) {
        fprintf(stderr, "cfabric: '%s' exceeds the %d-byte source limit\n",
                path, SRC_BUF_SIZE);
        return -1;
    }
    g_cf.src_buf[n] = '\0';
    return 0;
}

#if defined(__linux__) && defined(__aarch64__)
static int assemble_hosted(char *assembly, char *output, bool object) {
    char *args[] = {"cc", object ? "-c" : "-pie", "-x", "assembler", assembly,
                    "-o", output, object ? NULL : "-lm", object ? NULL : "-ldl", NULL};
    const char *action = object ? "assemble object" : "link executable";
    pid_t pid;
    int err = posix_spawnp(&pid, args[0], NULL, NULL, args, environ);
    if (err) {
        fprintf(stderr, "cfabric: cannot run cc to %s: %s\n", action, strerror(err));
        return 1;
    }

    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "cfabric: could not %s\n", action);
        return 1;
    }
    return 0;
}

static int write_hosted(const char *input, const char *output, bool object) {
    if (!object && (g_cf.main_core_id < 0 || strcmp(g_cf.cores[g_cf.main_core_id].name, "main") != 0)) {
        g_cf.main_core_id = -1;
        for (uint32_t i = 0; i < g_cf.core_count; i++) {
            if (g_cf.cores[i].is_defined && strcmp(g_cf.cores[i].name, "main") == 0) {
                g_cf.main_core_id = (int32_t)i;
                break;
            }
        }
        if (g_cf.main_core_id < 0) cf_die(0, "--exe requires main()");
    }

    struct stat src_stat, out_stat;
    if (!(g_cf.cli_flags & CLI_INLINE_CODE) &&
        stat(input, &src_stat) == 0 && stat(output, &out_stat) == 0 &&
        src_stat.st_dev == out_stat.st_dev && src_stat.st_ino == out_stat.st_ino) {
        cf_die(0, "output '%s' is the input source file", output);
    }

    /* Publish only after linking succeeds. Keep the staging directory on
     * the output filesystem so the final rename is atomic. */
    const char *slash = strrchr(output, '/');
    size_t dir_len = slash ? (size_t)(slash - output) + 1 : 0;
    char temp_dir[PATH_MAX];
    if (!output[0] || (slash && !slash[1])) cf_die(0, "expected an output filename");
    if (dir_len >= sizeof(temp_dir) ||
        snprintf(temp_dir, sizeof(temp_dir), "%s%.*s.cfabric-XXXXXX",
                 output[0] == '/' ? "" : "./", (int)dir_len, output) >= (int)sizeof(temp_dir)) {
        cf_die(0, "output path is too long");
    }
    if (!mkdtemp(temp_dir)) cf_die(0, "cannot stage '%s': %s", output, strerror(errno));

    char assembly[PATH_MAX + sizeof("/program.s")];
    char binary[PATH_MAX + sizeof("/program")];
    snprintf(assembly, sizeof(assembly), "%s/program.s", temp_dir);
    snprintf(binary, sizeof(binary), "%s/program", temp_dir);

    int rc = 1;
    FILE *out = fopen(assembly, "w");
    if (out) {
        bool write_error = !cf_arm64_write_hosted_asm(out) || ferror(out);
        if (fclose(out) != 0) write_error = 1;
        if (!write_error) {
            rc = assemble_hosted(assembly, binary, object);
            if (rc == 0 && rename(binary, output) != 0) {
                fprintf(stderr, "cfabric: cannot write '%s': %s\n", output, strerror(errno));
                rc = 1;
            }
        } else {
            fprintf(stderr, "cfabric: cannot write temporary assembly\n");
        }
    } else {
        fprintf(stderr, "cfabric: cannot create temporary assembly: %s\n", strerror(errno));
    }
    unlink(assembly);
    unlink(binary);
    rmdir(temp_dir);
    return rc;
}
#endif

/* Separate compilation: every input is compiled on its own and appended to
 * the JIT slab / data arena, then the recorded cross-TU references are
 * resolved and patched.  This is what turns 80 Doom TUs into one program. */
static int run_link(char **inputs, int n_inputs, int argc, char **argv, int prog_start) {
    int64_t t0 = cf_now_ns();

    if (g_cf.target_arch != HOST_ARCH || HOST_ARCH != ARCH_ARM64) {
        fprintf(stderr, "cfabric: --link is implemented for ARM64 hosts only\n");
        return 1;
    }
    if (g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG)) {
        fprintf(stderr, "cfabric: --link cannot be combined with --bare-metal/--verilog\n");
        return 1;
    }

    /* Hand the CLI's -I/-D state to the library entry point. */
    const char *incp[MAX_INC_DIRS];
    uint32_t n_inc = g_cf.inc_dir_count;
    for (uint32_t i = 0; i < n_inc; i++) incp[i] = g_cf.inc_dirs[i];

    char defbuf[64][192];
    const char *defp[64];
    uint32_t n_def = g_cf.cli_def_count;
    for (uint32_t i = 0; i < n_def; i++) {
        snprintf(defbuf[i], sizeof(defbuf[i]), "%s=%s",
                 g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
        defp[i] = defbuf[i];
    }

    int emit_only = (g_cf.cli_flags & CLI_EMIT_ONLY) != 0;
    if (cf_link_files((const char *const *)inputs, n_inputs,
                      incp, (int)n_inc, defp, (int)n_def, emit_only) != 0) {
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

    void *entry = cf_link_entry();
    if (!entry) {
        fprintf(stderr, "cfabric: linked program has no main()\n");
        return 1;
    }

    int p_argc = 1 + (argc - prog_start);
    char *p_argv[64];
    int pi = 0;
    p_argv[pi++] = (char *)inputs[0];
    for (int i = prog_start; i < argc && pi < 63; i++) p_argv[pi++] = argv[i];
    p_argv[pi] = NULL;

    int (*entry_fn)(int, char **) = (int (*)(int, char **))entry;
    return entry_fn(p_argc, p_argv);
}

int main(int argc, char **argv) {
    g_cf.lib_mode    = 0;
    g_cf.cli_flags   = 0;
    g_cf.target_arch = HOST_ARCH;
    g_cf.inc_dir_count = 0;
    g_cf.cli_def_count = 0;
    g_cf.base_dir[0]   = '\0';

    const char *input_arg = NULL;
    const char *out_path  = NULL;
    int prog_arg_start    = argc;
    char *link_inputs[256];
    int   link_count = 0;
    bool  link_mode = false;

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
        if (input_arg != NULL && !(g_cf.cli_flags & CLI_HOSTED_OBJ)) {
            prog_arg_start = i;
            break;
        }
        if (strcmp(a, "--link") == 0) { link_mode = true; continue; }
        if (strcmp(a, "--netlist") == 0)    { g_cf.cli_flags |= CLI_DUMP_NETLIST; continue; }
        if (strcmp(a, "--disasm") == 0)     { g_cf.cli_flags |= CLI_DUMP_DISASM;  continue; }
        if (strcmp(a, "--stats") == 0)      { g_cf.cli_flags |= CLI_DUMP_STATS;   continue; }
        if (strcmp(a, "--emit-only") == 0)  { g_cf.cli_flags |= CLI_EMIT_ONLY;    continue; }
        if (strcmp(a, "--verilog") == 0)    { g_cf.cli_flags |= CLI_VERILOG;      continue; }
        if (strcmp(a, "--bare-metal") == 0) { g_cf.cli_flags |= CLI_BARE_METAL;   continue; }
        if (strcmp(a, "--exe") == 0)        { g_cf.cli_flags |= CLI_HOSTED_EXE;  continue; }
        if (strcmp(a, "-c") == 0)           { g_cf.cli_flags |= CLI_HOSTED_OBJ;  continue; }
        if (strcmp(a, "-fPIC") == 0)        { g_cf.cli_flags |= CLI_PIC;         continue; }
        if (strcmp(a, "--arch=arm64") == 0 || strcmp(a, "--arch=aarch64") == 0) {
            g_cf.target_arch = ARCH_ARM64; continue;
        }
        if (strcmp(a, "--arch=x64") == 0 || strcmp(a, "--arch=x86_64") == 0 || strcmp(a, "--arch=x86-64") == 0) {
            g_cf.target_arch = ARCH_X64; continue;
        }
        if (strcmp(a, "--arch=rv64") == 0 || strcmp(a, "--arch=riscv64") == 0 || strcmp(a, "--arch=riscv") == 0) {
            g_cf.target_arch = ARCH_RV64; continue;
        }
        if (strcmp(a, "--arch=wasm") == 0 || strcmp(a, "--wasm") == 0) {
            g_cf.target_arch = ARCH_WASM; continue;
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
            if (dir && g_cf.inc_dir_count < MAX_INC_DIRS) {
                strncpy(g_cf.inc_dirs[g_cf.inc_dir_count++], dir, 255);
            }
            continue;
        }
        if (strncmp(a, "-D", 2) == 0) {
            const char *def = (a[2] != '\0') ? (a + 2) : ((i + 1 < argc) ? argv[++i] : NULL);
            if (def && g_cf.cli_def_count < 64) {
                const char *eq = strchr(def, '=');
                uint32_t idx = g_cf.cli_def_count++;
                if (eq) {
                    size_t nl = (size_t)(eq - def);
                    if (nl >= 64) nl = 63;
                    memcpy(g_cf.cli_defs_name[idx], def, nl);
                    g_cf.cli_defs_name[idx][nl] = '\0';
                    strncpy(g_cf.cli_defs_val[idx], eq + 1, 127);
                } else {
                    strncpy(g_cf.cli_defs_name[idx], def, 63);
                    strcpy(g_cf.cli_defs_val[idx], "1");
                }
            }
            continue;
        }
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_usage();
            return 0;
        }
        if ((g_cf.cli_flags & CLI_HOSTED_OBJ) && a[0] == '-') cf_die(0, "unsupported option '%s'", a);
        if (input_arg) cf_die(0, "-c expects a single input");
        input_arg = a;
    }

    bool special_output = g_cf.target_arch == ARCH_WASM ||
                          (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL));
    /* A trailing -o belongs to the program unless an output mode was selected. */
    if (input_arg && !out_path && (special_output || (g_cf.cli_flags & CLI_HOSTED_EXE)) &&
        prog_arg_start == argc - 2 && strcmp(argv[prog_arg_start], "-o") == 0) {
        out_path = argv[prog_arg_start + 1];
        prog_arg_start = argc;
    }
    if (link_mode && (out_path || (g_cf.cli_flags & CLI_HOSTED))) {
        cf_die(0, "--link does not write an output file");
    }
    if (out_path && !special_output && !(g_cf.cli_flags & CLI_HOSTED_OBJ)) g_cf.cli_flags |= CLI_HOSTED_EXE;
    if ((g_cf.cli_flags & CLI_PIC) && !(g_cf.cli_flags & CLI_HOSTED)) cf_die(0, "-fPIC requires -c or executable output");
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    const char *hosted_mode = object ? "-c" : "--exe";
#if defined(__linux__) && defined(__aarch64__)
    char default_object[PATH_MAX];
#endif
    if (g_cf.cli_flags & CLI_HOSTED) {
        if ((g_cf.cli_flags & CLI_HOSTED) == CLI_HOSTED) cf_die(0, "-c and --exe are mutually exclusive");
        if (special_output) cf_die(0, "%s cannot be combined with --wasm, --verilog or --bare-metal", hosted_mode);
#if defined(__linux__) && defined(__aarch64__)
        if (g_cf.target_arch != HOST_ARCH) cf_die(0, "%s requires the native ARM64 target", hosted_mode);
        if (g_cf.par_threads > 0 && !g_cf.par_unroll) cf_die(0, "%s does not support --parallel", hosted_mode);
        if (prog_arg_start < argc) cf_die(0, "pass program arguments to the generated executable");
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
        cf_die(0, "%s is available on Linux ARM64 hosts", hosted_mode);
#endif
    }

    if (link_mode && link_count > 0) {
        if (cf_fabric_init() != 0) {
            fprintf(stderr, "cfabric: failed to initialize JIT fabric\n");
            return 1;
        }
        return run_link(link_inputs, link_count, argc, argv,
                        prog_arg_start < argc ? prog_arg_start : argc);
    }
    if (!input_arg) {
        if (object) cf_die(0, "-c requires a C input");
        print_usage();
        return 1;
    }

    if (cf_fabric_init() != 0) {
        fprintf(stderr, "cfabric: failed to initialize JIT fabric\n");
        return 1;
    }

    if (g_cf.cli_flags & CLI_INLINE_CODE) {
        strncpy(g_cf.src_buf, input_arg, SRC_BUF_SIZE - 1);
        g_cf.src_buf[SRC_BUF_SIZE - 1] = '\0';
    } else {
        if (load_source(input_arg) != 0) return 1;
    }

    cf_compile_pipeline(g_cf.src_buf);
    cf_set_par_threads(g_cf.par_threads);

    if (g_cf.cli_flags & CLI_DUMP_NETLIST) cf_netlist_dump(stderr, NULL);
    if ((g_cf.cli_flags & CLI_DUMP_DISASM) && !(g_cf.cli_flags & CLI_VERILOG) &&
        g_cf.target_arch != ARCH_WASM) dump_disasm();

#if defined(__linux__) && defined(__aarch64__)
    if (g_cf.cli_flags & CLI_HOSTED) {
        int rc = write_hosted(input_arg, out_path, object);
        if (rc == 0 && (g_cf.cli_flags & CLI_DUMP_STATS))
            fprintf(stderr, "[CFabric %s] compile=%.1f us | code=%u B | out=%s\n",
                    object ? "object" : "executable", (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, out_path);
        return rc;
    }
#endif

    /* Mode 1: Verilog-2001 HLS RTL emission */
    if (g_cf.cli_flags & CLI_VERILOG) {
        int out_fd = STDOUT_FILENO;
        if (out_path) {
            out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd < 0) cf_die(0, "cannot create Verilog file '%s'", out_path);
        }
        cf_verilog_emit(out_fd);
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
        FILE *fp = fopen(out_path, "wb");
        if (!fp) cf_die(0, "cannot create '%s'", out_path);
        if (g_cf.jit_len && fwrite(g_cf.jit_buf, 1, g_cf.jit_len, fp) != g_cf.jit_len)
            cf_die(0, "short write to '%s'", out_path);
        fclose(fp);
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
            FILE *fp = fopen(out_path, "wb");
            if (!fp) cf_die(0, "cannot create '%s'", out_path);
            fwrite(g_cf.jit_buf, 1, g_cf.jit_len, fp);
            fclose(fp);
        } else if (g_cf.target_arch == ARCH_RV64) {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_rv64_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                 g_cf.cores[g_cf.main_core_id].jit_offset,
                                 init_off, g_cf.init_core_id >= 0,
                                 (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            cf_bm_x64_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                g_cf.cores[g_cf.main_core_id].jit_offset,
                                (const uint8_t *)g_cf.str_pool, g_cf.str_used);
        }
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Bare-Metal %s] compile=%.1f us | code=%u B | out=%s\n",
                    arch_label(g_cf.target_arch),
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, out_path);
        }
        return 0;
    }

    /* Mode 3: Direct JIT Execution (requires target_arch == HOST_ARCH) */
    if (g_cf.target_arch != HOST_ARCH) {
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
    int    p_argc = 1 + (argc - prog_arg_start);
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
    int rc = entry(p_argc, p_argv_buf);
    int64_t t1 = cf_now_ns();
    g_cf.exec_ns = t1 - t0;

    if (g_cf.cli_flags & CLI_DUMP_STATS) {
        fprintf(stderr,
                "[CFabric %s] compile=%.1f us | exec=%.3f ms | code=%u B | "
                "nodes=%u live=%u dead=%u fold=%u dsp=%u mux=%u tail=%u\n",
                arch_label(g_cf.target_arch),
                (double)g_cf.compile_ns / 1000.0,
                (double)g_cf.exec_ns / 1000000.0,
                g_cf.jit_len, g_cf.node_count, g_cf.stat_nodes_live, g_cf.stat_dead_pruned,
                g_cf.stat_const_fold, g_cf.stat_dsp_fusions, g_cf.stat_mux_gates, g_cf.stat_tail_calls);
    }

    return rc;
}
