#include "cbridge.h"
#include "cf_vec.h"
#include "cfabric_ir.h"
#include "module.h"

typedef enum { V_QUOTED_HEADER, V_SYSTEM_HEADER, V_DEFINE, V_INSERT } VDirectiveKind;

typedef struct {
    char *text;
    uint16_t file;
    VDirectiveKind kind;
} VDirective;

typedef struct {
    char name[CF_IDENT_SIZE];
    char initializer[CF_IDENT_SIZE];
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

void v_use_c_global(uint16_t file, uint16_t external, CfStr type, CfStr initializer, bool c_typedef, int line) {
    VBridge *bridge = add_bridge(file, external, type, line);
    cf_str_terminate(bridge->initializer, initializer);
    bridge->c_typedef = c_typedef;
}

size_t v_header_bridge_units(void) { return unit_count; }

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

static const char *callback_component(CType type) {
    if (type.fn_sig) return NULL;
    if (type.ptr_depth == 1 && type.base == TY_I8) return "char *";
    return bridge_type(type, NULL);
}

static bool write_callback_type(FILE *out, uint16_t id) {
    const FnSig *signature = &g_cf.fn_sigs[id - 1];
    const char *result = callback_component(signature->ret_type);
    if (!result) return false;
    fprintf(out, "typedef %s (*__cf_v_callback_%u)(", result, id);
    if (!signature->num_params) fputs("void", out);
    for (uint8_t i = 0; i < signature->num_params; i++) {
        const char *type = callback_component(g_cf.param_types[signature->param_offset + i]);
        if (!type) return false;
        fprintf(out, "%s%s", i ? ", " : "", type);
    }
    return fputs(");\n", out) != EOF;
}

static bool write_bridge(FILE *out, const VBridge *bridge) {
    const ExternFn *external = &g_cf.externs[bridge->external];
    char result_name[V_BRIDGE_TYPE_NAME];
    const char *result = bridge_type(external->ret_type, result_name);
    if (!result) return false;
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
    if (bridge->address) return fprintf(out, "&(%s);\n}\n", bridge->name) >= 0;
    if (bridge->constant) return fprintf(out, "(%s);\n}\n", bridge->name) >= 0;
    fprintf(out, "%s(", bridge->name);
    for (uint8_t i = 0; i < external->num_params; i++) fprintf(out, "%sa%u", i ? ", " : "", i);
    return fputs(");\n}\n", out) != EOF;
}

static bool write_insert(FILE *out, const char *path) {
    char *source = cf_load_source_owned(path);
    if (!source) return false;
    bool ok = fputs(source, out) != EOF && fputc('\n', out) != EOF;
    free(source);
    return ok;
}

bool v_write_header_bridges(FILE *out, size_t unit) {
    uint16_t file = units[unit];
    /* V's hosted C preamble exposes these standard declarations. */
    fputs("#include <stdint.h>\n#include <signal.h>\n"
          "#ifndef _WIN32\n#include <termios.h>\n#include <unistd.h>\n#endif\n", out);
    for (size_t i = 0; i < bridges.count; i++) {
        if (bridges.data[i].file != file || !bridges.data[i].initializer[0]) continue;
        fputs("#ifdef _WIN32\n#include <windows.h>\n#else\n#include <pthread.h>\n#endif\n", out);
        break;
    }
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
