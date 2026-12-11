#include "cbridge.h"
#include "cf_vec.h"
#include "cfabric_ir.h"
#include "module.h"
#include "frontend.h"
#include "pkgconfig/pkgconfig.h"
#include "util.h"

#include <spawn.h>
#include <unistd.h>

extern char **environ;

typedef enum { V_QUOTED_HEADER, V_SYSTEM_HEADER, V_DEFINE, V_INSERT } VDirectiveKind;

typedef struct {
    char *text;
    uint16_t file;
    VDirectiveKind kind;
} VDirective;

typedef struct {
    char name[CF_IDENT_SIZE];
    char initializer[CF_IDENT_SIZE];
    char (*arguments)[CF_IDENT_SIZE];
    uint16_t external, file;
    bool constant, address, c_typedef;
} VBridge;

static CF_VEC(VDirective) directives;
static CF_VEC(VBridge) bridges;
static uint16_t units[V_MAX_FILES];
static size_t unit_count;
static bool linked_files[V_MAX_FILES];

void v_reset_header_bridges(void) {
    for (size_t i = 0; i < directives.count; i++) free(directives.data[i].text);
    for (size_t i = 0; i < bridges.count; i++) free(bridges.data[i].arguments);
    directives.count = bridges.count = unit_count = 0;
    memset(linked_files, 0, sizeof(linked_files));
}

static void add_directive(uint16_t file, VDirectiveKind kind, CfStr text, int line) {
    for (size_t i = 0; i < directives.count; i++) {
        const VDirective *directive = &directives.data[i];
        if (directive->file == file && directive->kind == kind &&
            cf_str_eq(cf_str_cstr(directive->text), text)) return;
    }
    VDirective *data = cf_vec_reserve(directives.data, &directives.capacity, directives.count + 1, sizeof(*data));
    if (!data) cf_die(line, "V: cannot allocate C directives");
    directives.data = data;
    char *copy = malloc(text.len + 1);
    if (!copy) cf_die(line, "V: cannot allocate C directive");
    cf_str_terminate(copy, text);
    data[directives.count++] = (VDirective){.text = copy, .file = file, .kind = kind};
}

void v_add_bridge_header(uint16_t file, const char *path, bool system, int line) {
    add_directive(file, system ? V_SYSTEM_HEADER : V_QUOTED_HEADER, cf_str_cstr(path), line);
}

void v_add_bridge_insert(uint16_t file, const char *path, int line) {
    add_directive(file, V_INSERT, cf_str_cstr(path), line);
}

void v_add_bridge_define(uint16_t file, CfStr definition, int line) {
    add_directive(file, V_DEFINE, definition, line);
}

static VBridge *add_bridge(uint16_t file, uint16_t external, CfStr name, int line) {
    VBridge *data = cf_vec_reserve(bridges.data, &bridges.capacity, bridges.count + 1, sizeof(*data));
    if (!data) cf_die(line, "V: cannot allocate C header bridges");
    bridges.data = data;
    VBridge *bridge = &data[bridges.count++];
    *bridge = (VBridge){.external = external, .file = file};
    cf_str_terminate(bridge->name, name);
    if (!linked_files[file]) {
        units[unit_count++] = file;
        linked_files[file] = true;
    }
    return bridge;
}

void v_use_header_bridge(uint16_t file, uint16_t external, CfStr name, bool constant, bool address, int line) {
    VBridge *bridge = add_bridge(file, external, name, line);
    bridge->constant = constant;
    bridge->address = address;
}

void v_use_bound_header_bridge(uint16_t file, uint16_t external, CfStr name, const CfStr *arguments, int line) {
    VBridge *bridge = add_bridge(file, external, name, line);
    uint8_t count = g_cf.externs[external].num_params;
    bridge->arguments = calloc(count, sizeof(*bridge->arguments));
    if (!bridge->arguments) cf_die(line, "V: cannot allocate bound C callback arguments");
    for (uint8_t i = 0; i < count; i++)
        if (arguments[i].len) cf_str_terminate(bridge->arguments[i], arguments[i]);
}

void v_use_c_global(uint16_t file, uint16_t external, CfStr type, CfStr initializer, bool c_typedef, int line) {
    VBridge *bridge = add_bridge(file, external, type, line);
    cf_str_terminate(bridge->initializer, initializer);
    bridge->c_typedef = c_typedef;
}

size_t v_header_bridge_units(void) { return unit_count; }

bool v_spawn_native_c(const char *source, const char *object, pid_t *pid) {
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
    int error = posix_spawnp(pid, args[0], NULL, NULL, args, environ);
    free(args);
    return error == 0;
}

bool v_wait_native_c(pid_t pid) {
    return cf_wait_child(pid);
}

bool v_compile_native_c(const char *source, const char *object) {
    pid_t pid;
    return v_spawn_native_c(source, object, &pid) && v_wait_native_c(pid);
}

typedef struct {
    char *source, *object;
    pid_t pid;
    uint64_t flags;
    bool ok;
} VLinkSourceCompile;

static CF_VEC(VLinkSourceCompile) link_source_compiles;

static uint64_t hash_flags(char *const *flags, size_t count) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < count; i++)
        for (const char *c = flags[i]; *c; c++) hash = (hash ^ (unsigned char)*c) * 1099511628211ull;
    return hash;
}

static bool ends_with(const char *text, const char *end) {
    size_t length = strlen(text), tail = strlen(end);
    return length >= tail && !strcmp(text + length - tail, end);
}

void v_start_link_source_compiles(void) {
    size_t count;
    char *const *artifacts = v_link_artifacts(&count);
    size_t flags;
    char *const *cflags = v_source_cflags(&flags);
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    uint64_t flag_hash = hash_flags(cflags, flags);
    for (size_t i = 0; i < count; i++) {
        const char *source = artifacts[i];
        if (source[0] != '/' || !ends_with(source, ".c")) continue;
        bool seen = false;
        for (size_t j = 0; j < link_source_compiles.count; j++)
            if (!strcmp(link_source_compiles.data[j].source, source)) { seen = true; break; }
        if (seen) continue;
        char pattern[PATH_MAX], object[PATH_MAX];
        if (snprintf(pattern, sizeof(pattern), "%s/cfabric-vcs-XXXXXX", tmp) >= (int)sizeof(pattern)) continue;
        int fd = mkstemp(pattern);
        if (fd < 0) continue;
        close(fd);
        snprintf(object, sizeof(object), "%s", pattern);
        char **args = calloc(8 + flags, sizeof(*args));
        if (!args) cf_die(0, "cannot allocate V C link source arguments");
        size_t argc = 0;
        args[argc++] = "cc";
        args[argc++] = "-c";
        args[argc++] = (char *)source;
        args[argc++] = "-o";
        args[argc++] = object;
        for (size_t f = 0; f < flags; f++) args[argc++] = cflags[f];
#ifdef __APPLE__
        if (g_cf.target_arch == ARCH_X64) {
            args[argc++] = "-arch";
            args[argc++] = "x86_64";
        }
#endif
        pid_t pid;
        int error = posix_spawnp(&pid, args[0], NULL, NULL, args, environ);
        free(args);
        if (error) { unlink(object); continue; }
        VLinkSourceCompile *data = cf_vec_reserve(link_source_compiles.data, &link_source_compiles.capacity,
                                                  link_source_compiles.count + 1, sizeof(*data));
        if (!data) cf_die(0, "V: cannot track compiled C link sources");
        link_source_compiles.data = data;
        data[link_source_compiles.count++] = (VLinkSourceCompile){
            .source = strdup(source), .object = strdup(object), .pid = pid, .flags = flag_hash,
        };
    }
}

bool v_wait_link_source_compiles(void) {
    size_t flags;
    char *const *cflags = v_source_cflags(&flags);
    uint64_t flag_hash = hash_flags(cflags, flags);
    bool all = true;
    for (size_t i = 0; i < link_source_compiles.count; i++) {
        VLinkSourceCompile *compile = &link_source_compiles.data[i];
        if (compile->pid > 0) {
            compile->ok = cf_wait_child(compile->pid);
            compile->pid = 0;
        }
        if (compile->flags != flag_hash) compile->ok = false;
        if (!compile->ok) all = false;
    }
    return all;
}

const char *v_link_source_object(const char *source) {
    for (size_t i = 0; i < link_source_compiles.count; i++)
        if (link_source_compiles.data[i].ok && !strcmp(link_source_compiles.data[i].source, source))
            return link_source_compiles.data[i].object;
    return NULL;
}

void v_cleanup_link_source_compiles(void) {
    for (size_t i = 0; i < link_source_compiles.count; i++) {
        unlink(link_source_compiles.data[i].object);
        free(link_source_compiles.data[i].source);
        free(link_source_compiles.data[i].object);
    }
    link_source_compiles.count = 0;
}

enum { V_BRIDGE_TYPE_NAME = 32 };

static const char *bridge_type(CType type, char name[V_BRIDGE_TYPE_NAME]) {
    if (type.fn_sig) {
        snprintf(name, V_BRIDGE_TYPE_NAME, "__cf_v_callback_%u", type.fn_sig);
        return name;
    }
    if (type.ptr_depth) return "void *";
    static const char *const types[] = {
        [TY_VOID] = "void", [TY_BOOL] = "_Bool", [TY_I32] = "int32_t",
        [TY_I8] = "int8_t", [TY_I16] = "int16_t", [TY_U8] = "uint8_t", [TY_U16] = "uint16_t",
        [TY_U32] = "uint32_t", [TY_I64] = "int64_t", [TY_U64] = "uint64_t",
        [TY_F32] = "float", [TY_F64] = "double",
    };
    return type.base < sizeof(types) / sizeof(*types) ? types[type.base] : NULL;
}

static bool write_callback_component(FILE *out, CType type) {
    if (type.fn_sig) return false;
    unsigned depth = type.ptr_depth;
    type.ptr_depth = 0;
    const char *base = depth && type.base == TY_I8 ? "char" : bridge_type(type, NULL);
    if (!base || fputs(base, out) == EOF) return false;
    while (depth--)
        if (fputc('*', out) == EOF) return false;
    return true;
}

static bool write_callback_type(FILE *out, uint16_t id) {
    const FnSig *signature = &g_cf.fn_sigs[id - 1];
    fputs("typedef ", out);
    if (!write_callback_component(out, signature->ret_type)) return false;
    fprintf(out, " (*__cf_v_callback_%u)(", id);
    if (!signature->num_params) fputs("void", out);
    for (uint8_t i = 0; i < signature->num_params; i++) {
        if (i) fputs(", ", out);
        if (!write_callback_component(out, g_cf.param_types[signature->param_offset + i])) return false;
    }
    return fputs(");\n", out) != EOF;
}

static bool write_bridge(FILE *out, const VBridge *bridge) {
    const ExternFn *external = &g_cf.externs[bridge->external];
    char result_name[V_BRIDGE_TYPE_NAME];
    const char *result = bridge_type(external->ret_type, result_name);
    if (!result) return false;
    bool environment = !cf_target_windows() && bridge->constant && !bridge->address && external->ret_type.ptr_depth &&
                       !strcmp(bridge->name, "environ");
    if (environment)
        fputs("\n#ifdef __APPLE__\n#include <crt_externs.h>\n#define CFABRIC_V_ENVIRON (*_NSGetEnviron())\n"
              "#else\nextern char **environ;\n#define CFABRIC_V_ENVIRON environ\n#endif\n", out);
    if (*bridge->initializer)
        fprintf(out, "\nstatic %s%s %s_storage = %s;\n", bridge->c_typedef ? "" : "struct ",
                bridge->name, external->name, bridge->initializer);
    fprintf(out, "\n__attribute__((visibility(\"hidden\")))\n%s %s(", result, external->name);
    if (!external->num_params) fputs("void", out);
    for (uint8_t i = 0; i < external->num_params; i++) {
        char name[V_BRIDGE_TYPE_NAME];
        const char *type = bridge_type(g_cf.param_types[external->param_offset + i], name);
        if (!type) return false;
        fprintf(out, "%s%s a%u", i ? ", " : "", type, i);
    }
    fputs(") {\n    ", out);
    if (external->ret_type.base != TY_VOID || external->ret_type.ptr_depth)
        fprintf(out, "return (%s)", result);
    if (*bridge->initializer) return fprintf(out, "&%s_storage;\n}\n", external->name) >= 0;
    if (environment) return fputs("CFABRIC_V_ENVIRON;\n}\n#undef CFABRIC_V_ENVIRON\n", out) != EOF;
    if (bridge->address) return fprintf(out, "&(%s);\n}\n", bridge->name) >= 0;
    if (bridge->constant) return fprintf(out, "(%s);\n}\n", bridge->name) >= 0;
    fprintf(out, "%s(", bridge->name);
    for (uint8_t i = 0; i < external->num_params; i++) {
        if (i) fputs(", ", out);
        if (bridge->arguments && bridge->arguments[i][0]) fputs(bridge->arguments[i], out);
        else fprintf(out, "a%u", i);
    }
    return fputs(");\n}\n", out) != EOF;
}

static bool write_insert(FILE *out, const char *path) {
    char *source = cf_load_source_owned(path);
    if (!source) return false;
    bool ok = fputs(source, out) != EOF && fputc('\n', out) != EOF;
    free(source);
    return ok;
}

static void standard_headers(FILE *out) {
    /* V's hosted C preamble exposes these standard declarations. */
    fputs("#include <stdint.h>\n#include <signal.h>\n"
          "#ifndef _WIN32\n#include <termios.h>\n#include <unistd.h>\n#include <sys/stat.h>\n"
          "#include <sys/socket.h>\n#include <netdb.h>\n#include <arpa/inet.h>\n#endif\n", out);
}

static bool write_directives(FILE *out, uint16_t file) {
    for (size_t i = 0; i < directives.count; i++) {
        const VDirective *directive = &directives.data[i];
        if (directive->file != file) continue;
        switch (directive->kind) {
        case V_DEFINE: fprintf(out, "#define %s\n", directive->text); break;
        case V_SYSTEM_HEADER: fprintf(out, "#include <%s>\n", directive->text); break;
        case V_QUOTED_HEADER: fprintf(out, "#include \"%s\"\n", directive->text); break;
        case V_INSERT:
            if (!write_insert(out, directive->text)) return false;
            break;
        }
    }
    return !ferror(out);
}

bool v_write_header_bridges(FILE *out, size_t unit) {
    uint16_t file = units[unit];
    standard_headers(out);
    for (size_t i = 0; i < bridges.count; i++) {
        if (bridges.data[i].file != file || !bridges.data[i].initializer[0]) continue;
        fputs("#ifdef _WIN32\n#include <windows.h>\n#else\n#include <pthread.h>\n#endif\n", out);
        break;
    }
    if (!write_directives(out, file)) return false;
    if (g_cf.fn_sig_count) {
        bool *used = calloc(g_cf.fn_sig_count + 1, sizeof(*used));
        if (!used) return false;
        for (size_t i = 0; i < bridges.count; i++) {
            if (bridges.data[i].file != file) continue;
            const ExternFn *external = &g_cf.externs[bridges.data[i].external];
            used[external->ret_type.fn_sig] = true;
            for (uint8_t j = 0; j < external->num_params; j++)
                used[g_cf.param_types[external->param_offset + j].fn_sig] = true;
        }
        bool ok = true;
        for (uint32_t i = 1; ok && i <= g_cf.fn_sig_count; i++)
            if (used[i]) ok = write_callback_type(out, (uint16_t)i);
        free(used);
        if (!ok) return false;
    }
    for (size_t i = 0; i < bridges.count; i++)
        if (bridges.data[i].file == file && !write_bridge(out, &bridges.data[i])) return false;
    return !ferror(out);
}

typedef struct {
    const uint16_t *files;
    size_t file_count;
    CfStr name;
    bool c_typedef;
    VCLayoutField *fields;
    size_t count;
    uint32_t *size, *alignment;
} VCRecordProbe;

static bool write_c_layout(FILE *out, void *data) {
    const VCRecordProbe *probe = data;
    standard_headers(out);
    for (size_t i = 0; i < probe->file_count; i++)
        if (!write_directives(out, probe->files[i])) return false;
    if (fputs("#include <stddef.h>\n"
              "#define CF_U32(x) ((x)&255), (((x)>>8)&255), (((x)>>16)&255), (((x)>>24)&255)\n", out) == EOF ||
        !cf_c_probe_begin(out)) return false;
    fprintf(out, "\nCF_U32(sizeof(%s%.*s)),CF_U32(_Alignof(%s%.*s)),\n",
            probe->c_typedef ? "" : "struct ", CF_STR_FMT(probe->name),
            probe->c_typedef ? "" : "struct ", CF_STR_FMT(probe->name));
    for (size_t i = 0; i < probe->count; i++) {
        CfStr field = probe->fields[i].name;
        const char *prefix = probe->c_typedef ? "" : "struct ";
        fprintf(out, "CF_U32(offsetof(%s%.*s,%.*s)),CF_U32(sizeof(((%s%.*s*)0)->%.*s)),\n",
                prefix, CF_STR_FMT(probe->name), CF_STR_FMT(field),
                prefix, CF_STR_FMT(probe->name), CF_STR_FMT(field));
    }
    return fputs("};\n", out) != EOF;
}

static bool read_c_layout(FILE *in, void *data) {
    VCRecordProbe *probe = data;
    if (!cf_c_probe_u32(in, probe->size) || !cf_c_probe_u32(in, probe->alignment) ||
        !*probe->size || *probe->size > INT32_MAX || !*probe->alignment ||
        (*probe->alignment & (*probe->alignment - 1))) return false;
    for (size_t i = 0; i < probe->count; i++) {
        VCLayoutField *field = &probe->fields[i];
        uint32_t size;
        if (!cf_c_probe_u32(in, &field->offset) || !cf_c_probe_u32(in, &size) ||
            size != field->size || size > *probe->size || field->offset > *probe->size - size) return false;
    }
    return true;
}

bool v_probe_c_record(const uint16_t *files, size_t file_count, CfStr name, bool c_typedef, VCLayoutField *fields, size_t count,
                      uint32_t *size, uint32_t *alignment) {
    VCRecordProbe probe = {files, file_count, name, c_typedef, fields, count, size, alignment};
    return cf_c_probe(&probe, write_c_layout, read_c_layout, v_compile_native_c);
}

typedef struct {
    const uint16_t *files;
    size_t count;
    CfStr name;
    uint64_t *bits;
    bool *is_unsigned;
} VCIntegerProbe;

static bool write_c_integer(FILE *out, void *data) {
    const VCIntegerProbe *probe = data;
    standard_headers(out);
    for (size_t i = 0; i < probe->count; i++)
        if (!write_directives(out, probe->files[i])) return false;
    fprintf(out, "#define CFABRIC_V_PROBE_VALUE ((%.*s) | 0)\n", CF_STR_FMT(probe->name));
    if (!cf_c_probe_begin(out)) return false;
    for (unsigned shift = 0; shift < 64; shift += 8)
        fprintf(out, "(((uint64_t)CFABRIC_V_PROBE_VALUE >> %u) & 255),\n", shift);
    return fputs("((__typeof__(CFABRIC_V_PROBE_VALUE))-1 > (__typeof__(CFABRIC_V_PROBE_VALUE))0),\n"
                 "0,0,0};\n", out) != EOF;
}

static bool read_c_integer(FILE *in, void *data) {
    VCIntegerProbe *probe = data;
    uint32_t low, high, sign;
    if (!cf_c_probe_u32(in, &low) || !cf_c_probe_u32(in, &high) || !cf_c_probe_u32(in, &sign)) return false;
    *probe->bits = (uint64_t)high << 32 | low;
    *probe->is_unsigned = sign != 0;
    return true;
}

bool v_probe_c_integer(const uint16_t *files, size_t count, CfStr name, uint64_t *bits, bool *is_unsigned) {
    for (size_t i = 0; i < directives.count; i++) {
        for (size_t j = 0; j < count; j++) {
            if (directives.data[i].file != files[j]) continue;
            VCIntegerProbe probe = {files, count, name, bits, is_unsigned};
            return cf_c_probe(&probe, write_c_integer, read_c_integer, v_compile_native_c);
        }
    }
    return false;
}
