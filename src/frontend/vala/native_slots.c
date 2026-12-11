#include "vala.h"
#include "cli.h"
#include "pkgconfig/pkgconfig.h"
#include "util.h"

#include <ctype.h>
#include <limits.h>
#include <spawn.h>
#include <stdlib.h>
#include <unistd.h>

extern char **environ;

typedef struct {
    const char *header;
    char name[CF_IDENT_SIZE];
    size_t first_value;
    uint16_t external;
    uint8_t value_count, result_argument;
} VHeaderBridge;

typedef struct {
    char name[CF_IDENT_SIZE];
    uint8_t argument;
} VHeaderValue;

static VHeaderBridge *header_bridges;
static size_t header_bridge_count, header_bridge_capacity;
static VHeaderValue *header_values;
static size_t header_value_count, header_value_capacity;

static bool identifier(CfStr name) {
    if (!name.len) return false;
    for (size_t i = 0; i < name.len; i++) {
        unsigned char c = name.ptr[i];
        if (c != '_' && !isalpha(c) && !(i && isdigit(c))) return false;
    }
    return true;
}

static bool c_record_name(CfStr type) {
    if (type.len > 7 && !memcmp(type.ptr, "struct ", 7))
        type = cf_str(type.ptr + 7, type.len - 7);
    return identifier(type);
}

static bool headers(FILE *file, CfStr list) {
    for (size_t first = 0; first < list.len;) {
        while (first < list.len && isspace((unsigned char)list.ptr[first])) first++;
        size_t end = first;
        while (end < list.len && list.ptr[end] != ',') end++;
        size_t limit = end;
        while (limit > first && isspace((unsigned char)list.ptr[limit - 1])) limit--;
        if (limit == first) return false;
        for (size_t i = first; i < limit; i++) {
            unsigned char c = list.ptr[i];
            if (!isalnum(c) && !strchr("_-+./", c)) return false;
        }
        if (fprintf(file, "#include <%.*s>\n", (int)(limit - first), list.ptr + first) < 0) return false;
        first = end + 1;
    }
    return true;
}

static CfStr class_name(const VRecord *record, char *buffer) {
    if (record->c_class.len) return record->c_class;
    CfStr prefix = record->c_namespace.len ? record->c_namespace : record->space;
    if (cf_str_eq(prefix, CF_STR_LIT("GLib"))) prefix = CF_STR_LIT("G");
    CfStr base = record->c_name.len ? record->c_name : record->name;
    if (record->c_name.len) prefix = (CfStr){0};
    int count = snprintf(buffer, CF_IDENT_SIZE, "%.*s%.*s%s", CF_STR_FMT(prefix), CF_STR_FMT(base),
                         record->interface ? "Iface" : "Class");
    return count < 0 || count >= CF_IDENT_SIZE ? (CfStr){0} : cf_str(buffer, (size_t)count);
}

static bool write_slots(FILE *file, void *data) {
    VParser *p = data;
    if (fputs("#include <stddef.h>\n", file) == EOF) return false;
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        const VFunction *method = &p->unit->functions[i];
        if (!method->native_slot_needed || method->native_offset) continue;
        const VRecord *record = &p->unit->records[method->record];
        CfStr header = method->native_header.len ? method->native_header : record->c_header;
        if (!header.len) return false;
        bool seen = false;
        for (uint16_t j = 0; j < i; j++) {
            const VFunction *prior = &p->unit->functions[j];
            if (!prior->native_slot_needed || prior->native_offset) continue;
            const VRecord *owner = &p->unit->records[prior->record];
            CfStr previous = prior->native_header.len ? prior->native_header : owner->c_header;
            if (cf_str_eq(previous, header)) { seen = true; break; }
        }
        if (!seen && !headers(file, header)) return false;
    }
    if (fputs("#define CF_SLOT(T,M) offsetof(T,M) & 255, (offsetof(T,M)>>8) & 255, "
              "(offsetof(T,M)>>16) & 255, (offsetof(T,M)>>24) & 255\n", file) == EOF ||
        !cf_c_probe_begin(file)) return false;
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        const VFunction *method = &p->unit->functions[i];
        if (!method->native_slot_needed || method->native_offset) continue;
        char buffer[CF_IDENT_SIZE];
        CfStr owner = class_name(&p->unit->records[method->record], buffer);
        if (!identifier(owner) || !identifier(method->native_member)) return false;
        if (fprintf(file, "\nCF_SLOT(%.*s,%.*s),", CF_STR_FMT(owner), CF_STR_FMT(method->native_member)) < 0)
            return false;
    }
    return fputs("\n};\n", file) != EOF;
}

static bool compile_native_c(const char *source, const char *object, bool bridge) {
    size_t count;
    char *const *flags = cf_pkg_config_cflags(g_cf.packages, &count);
    char **args = calloc(count + 2 * g_cf.inc_dir_count + g_cf.cli_def_count + 10, sizeof(*args));
    if (!args) return false;
    size_t n = 0;
    args[n++] = "cc";
    if (bridge) args[n++] = "-O2";
    if (bridge && (g_cf.cli_flags & CLI_PIC)) args[n++] = "-fPIC";
    args[n++] = "-x";
    args[n++] = "c";
    args[n++] = "-c";
    args[n++] = (char *)source;
    args[n++] = "-o";
    args[n++] = (char *)object;
    for (size_t i = 0; i < count; i++) args[n++] = flags[i];
    for (uint32_t i = 0; i < g_cf.inc_dir_count; i++) {
        args[n++] = "-I";
        args[n++] = g_cf.inc_dirs[i];
    }
    char defines[sizeof(g_cf.cli_defs_name) / sizeof(*g_cf.cli_defs_name)]
                [sizeof(*g_cf.cli_defs_name) + sizeof(*g_cf.cli_defs_val) + 4];
    for (uint32_t i = 0; i < g_cf.cli_def_count; i++) {
        snprintf(defines[i], sizeof(defines[i]), "-D%s=%s", g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
        args[n++] = defines[i];
    }
    pid_t pid;
    int status = posix_spawnp(&pid, args[0], NULL, NULL, args, environ);
    free(args);
    return status == 0 && cf_wait_child(pid);
}

void vala_reset_header_bridges(void) {
    header_bridge_count = 0;
    header_value_count = 0;
}

bool vala_has_header_bridges(void) {
    return header_bridge_count != 0;
}

static const char *bridge_type(CType type) {
    static const char *const scalar[] = {
        [TY_VOID] = "void", [TY_BOOL] = "uint8_t", [TY_I8] = "int8_t", [TY_U8] = "uint8_t",
        [TY_I16] = "int16_t", [TY_U16] = "uint16_t", [TY_I32] = "int32_t", [TY_U32] = "uint32_t",
        [TY_I64] = "int64_t", [TY_U64] = "uint64_t", [TY_F32] = "float", [TY_F64] = "double",
    };
    if (ty_is_ptr_or_arr(type)) return "void *";
    return type.base < sizeof(scalar) / sizeof(*scalar) ? scalar[type.base] : NULL;
}

int vala_header_extern(VParser *p, VFunction *fn, const char *name, CfStr header, CType result,
                       const CType *types, const uint16_t *value_records, uint8_t record_result) {
    const char *requested = NULL;
    for (unsigned i = 0; i < vala_cli.c_header_count; i++) {
        if (cf_str_eq(header, cf_str_cstr(vala_cli.c_headers[i]))) {
            requested = vala_cli.c_headers[i];
            break;
        }
    }
    uint8_t count = fn->abi_count;
    if (!requested) return vala_extern(p, name, result, types, count, fn->variadic);
    if (!(g_cf.cli_flags & CLI_HOSTED) || g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS)
        cf_die(vala_line(p), "Vala: C header bridges require native hosted output");
    if (!identifier(cf_str_cstr(name)) || fn->variadic || !bridge_type(result))
        cf_die(vala_line(p), "Vala: unsupported native header signature for '%s'", name);
    for (uint8_t i = 0; i < count; i++) {
        if (!bridge_type(types[i]))
            cf_die(vala_line(p), "Vala: unsupported native header argument for '%s'", name);
    }
    char symbol[CF_IDENT_SIZE];
    int length = snprintf(symbol, sizeof(symbol), "__cf_vala_h_%08x_%s", cf_str_hash(header), name);
    if (length < 0 || (size_t)length >= sizeof(symbol))
        cf_die(vala_line(p), "Vala: native header symbol is too long");
    int id = vala_extern(p, symbol, result, types, count, false);
    VHeaderBridge *bridge = NULL;
    for (size_t i = 0; i < header_bridge_count; i++) {
        if (header_bridges[i].external != id) continue;
        bridge = &header_bridges[i];
        break;
    }
    bool reuse = bridge != NULL;
    if (!reuse) {
        header_bridges = vala_grow(header_bridges, &header_bridge_capacity,
                                   sizeof(*header_bridges), header_bridge_count + 1);
        bridge = &header_bridges[header_bridge_count++];
        *bridge = (VHeaderBridge){.header = requested, .external = (uint16_t)id,
                                 .first_value = header_value_count, .result_argument = UINT8_MAX};
        strcpy(bridge->name, name);
    }
    uint8_t values = 0, output = UINT8_MAX;
    for (uint8_t i = 0; i < count; i++) {
        uint8_t argument = fn->abi_order[i];
        if (!value_records[argument]) continue;
        VRecord *record = &p->unit->records[value_records[argument] - 1];
        if (record->c_name.len >= CF_IDENT_SIZE || !c_record_name(record->c_name))
            cf_die(vala_line(p), "Vala: a native struct passed by value needs a C type name");
        if (!record->c_header.len) record->c_header = header;
        record->native_c_layout = true;
        if (argument == record_result) output = i;
        if (reuse) {
            if (values >= bridge->value_count)
                cf_die(vala_line(p), "Vala: conflicting native record ABI for '%s'", name);
            const VHeaderValue *value = &header_values[bridge->first_value + values];
            if (value->argument != i || !cf_str_eq(cf_str_cstr(value->name), record->c_name))
                cf_die(vala_line(p), "Vala: conflicting native record ABI for '%s'", name);
        } else {
            header_values = vala_grow(header_values, &header_value_capacity,
                                     sizeof(*header_values), header_value_count + 1);
            VHeaderValue *value = &header_values[header_value_count++];
            value->argument = i;
            cf_str_terminate(value->name, record->c_name);
        }
        values++;
    }
    if (reuse && (values != bridge->value_count || output != bridge->result_argument))
        cf_die(vala_line(p), "Vala: conflicting native record ABI for '%s'", name);
    bridge->value_count = values;
    bridge->result_argument = output;
    fn->native_record_bridge = values != 0;
    return id;
}

static void write_header_bridge(FILE *file, const VHeaderBridge *bridge) {
    const ExternFn *external = &g_cf.externs[bridge->external];
    const char *result = bridge_type(external->ret_type);
    fprintf(file, "\n__attribute__((weak, visibility(\"hidden\")))\n%s %s(",
            result, external->name);
    if (!external->num_params) fputs("void", file);
    for (uint8_t i = 0; i < external->num_params; i++)
        fprintf(file, "%s%s a%u", i ? ", " : "", bridge_type(g_cf.param_types[external->param_offset + i]), i);
    fputs(") {\n", file);

    const char *output_type = NULL;
    bool by_value[MAX_CALL_ARGS] = {0};
    for (uint8_t i = 0; i < bridge->value_count; i++) {
        const VHeaderValue *value = &header_values[bridge->first_value + i];
        uint8_t arg = value->argument;
        if (arg == bridge->result_argument) {
            output_type = value->name;
        } else {
            by_value[arg] = true;
            fprintf(file, "    %s v%u;\n    memcpy(&v%u, a%u, sizeof(v%u));\n",
                    value->name, arg, arg, arg, arg);
        }
    }
    fputs("    ", file);
    if (output_type) fprintf(file, "%s result = ", output_type);
    else if (external->ret_type.base != TY_VOID || external->ret_type.ptr_depth)
        fprintf(file, "return (%s)", result);
    fprintf(file, "%s(", bridge->name);
    bool first = true;
    for (uint8_t i = 0; i < external->num_params; i++) {
        if (i == bridge->result_argument) continue;
        fprintf(file, "%s%c%u", first ? "" : ", ", by_value[i] ? 'v' : 'a', i);
        first = false;
    }
    fputs(");\n", file);
    if (output_type)
        fprintf(file, "    memcpy(a%u, &result, sizeof(result));\n", bridge->result_argument);
    fputs("}\n", file);
}

bool vala_compile_header_bridges(const char *source, const char *object) {
    FILE *file = fopen(source, "w");
    if (!file) return false;
    bool ok = fputs("#include <stdint.h>\n#include <string.h>\n", file) != EOF;
    for (unsigned i = 0; ok && i < vala_cli.c_header_count; i++) {
        const char *header = vala_cli.c_headers[i];
        for (size_t j = 0; j < header_bridge_count; j++) {
            if (strcmp(header, header_bridges[j].header)) continue;
            ok = headers(file, cf_str_cstr(header));
            break;
        }
    }
    for (size_t i = 0; ok && i < header_bridge_count; i++) {
        write_header_bridge(file, &header_bridges[i]);
        ok = !ferror(file);
    }
    if (fclose(file) != 0) ok = false;
    return ok && compile_native_c(source, object, true);
}

static bool read_slots(FILE *file, void *data) {
    VParser *p = data;
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        VFunction *method = &p->unit->functions[i];
        if (!method->native_slot_needed || method->native_offset) continue;
        unsigned char bytes[4];
        if (fread(bytes, 1, sizeof(bytes), file) != sizeof(bytes)) return false;
        uint32_t offset = bytes[0] | (uint32_t)bytes[1] << 8 |
                          (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
        if (!offset || offset > INT32_MAX || offset % cf_ptr_size()) return false;
        method->native_offset = offset;
    }
    return true;
}

static bool compile_probe(const char *source, const char *object) {
    return compile_native_c(source, object, false);
}

static bool run_probe(void *data, bool (*write)(FILE *, void *), bool (*read)(FILE *, void *)) {
    if (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS) return false;
    return cf_c_probe(data, write, read, compile_probe);
}

void vala_prepare_native_slots(VParser *p) {
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        const VFunction *method = &p->unit->functions[i];
        if (!method->native_slot_needed || method->native_offset) continue;
        if (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS)
            cf_die(vala_line(p), "Vala: imported virtual overrides require the native hosted target");
        if (run_probe(p, write_slots, read_slots)) return;
        const VRecord *record = &p->unit->records[method->record];
        cf_die(vala_line(p), "Vala: cannot determine the native vtable layout for '%.*s.%.*s'",
               CF_STR_FMT(record->name), CF_STR_FMT(method->name));
    }
}

typedef struct {
    VParser *parser;
    VRecord *record;
} RecordProbe;

const char *vala_native_struct_name(CfStr space, CfStr name) {
    if (cf_str_eq(space, CF_STR_LIT("Gdk"))) {
        if (cf_str_eq(name, CF_STR_LIT("RGBA"))) return "GdkRGBA";
        if (cf_str_eq(name, CF_STR_LIT("Rectangle"))) return "GdkRectangle";
    }
    if (cf_str_eq(space, CF_STR_LIT("Cairo")) && cf_str_eq(name, CF_STR_LIT("RectangleInt")))
        return "cairo_rectangle_int_t";
    if (cf_str_eq(space, CF_STR_LIT("Gtk")) && cf_str_eq(name, CF_STR_LIT("TextIter"))) return "GtkTextIter";
    if (cf_str_eq(space, CF_STR_LIT("Graphene"))) {
        if (cf_str_eq(name, CF_STR_LIT("Point"))) return "graphene_point_t";
        if (cf_str_eq(name, CF_STR_LIT("Size"))) return "graphene_size_t";
        if (cf_str_eq(name, CF_STR_LIT("Rect"))) return "graphene_rect_t";
    }
    return NULL;
}

static bool write_record_layout(FILE *file, void *data) {
    const RecordProbe *probe = data;
    const VRecord *record = probe->record;
    CfStr type = record->c_name;
    if (!c_record_name(type) ||
        fputs("#include <stddef.h>\n", file) == EOF || !headers(file, record->c_header) ||
        fputs("#define CF_U32(x) ((x)&255), (((x)>>8)&255), (((x)>>16)&255), (((x)>>24)&255)\n", file) == EOF ||
        !cf_c_probe_begin(file)) return false;
    if (fprintf(file, "CF_U32(sizeof(%.*s)),CF_U32(_Alignof(%.*s)),\n",
                CF_STR_FMT(type), CF_STR_FMT(type)) < 0) return false;
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &probe->parser->unit->fields[record->first_field + i];
        if (!identifier(field->name) ||
            fprintf(file, "CF_U32(offsetof(%.*s,%.*s)),CF_U32(sizeof(((%.*s*)0)->%.*s)),\n",
                    CF_STR_FMT(type), CF_STR_FMT(field->name), CF_STR_FMT(type), CF_STR_FMT(field->name)) < 0)
            return false;
    }
    return fputs("};\n", file) != EOF;
}

static bool read_record_layout(FILE *file, void *data) {
    RecordProbe *probe = data;
    VRecord *record = probe->record;
    if (!cf_c_probe_u32(file, &record->size) || !cf_c_probe_u32(file, &record->align) ||
        !record->size || record->size > INT32_MAX || !record->align ||
        (record->align & (record->align - 1))) return false;
    for (uint32_t i = 0; i < record->field_count; i++) {
        VField *field = &probe->parser->unit->fields[record->first_field + i];
        uint32_t size, offset;
        if (!cf_c_probe_u32(file, &offset) || !cf_c_probe_u32(file, &size) ||
            size != vala_size(probe->parser, field->type) ||
            size > record->size || offset > record->size - size) return false;
        if (record->parent != V_NO_RECORD && field->offset != offset) return false;
        field->offset = offset;
    }
    return true;
}

void vala_native_record_layout(VParser *p, VRecord *record) {
    RecordProbe probe = {p, record};
    if (!run_probe(&probe, write_record_layout, read_record_layout))
        cf_die(vala_line(p), "Vala: cannot resolve native layout for '%.*s'", CF_STR_FMT(record->name));
    record->defined = true;
}

typedef struct {
    CfStr header, name;
    int64_t value;
} ConstantProbe;

static bool write_constant(FILE *file, void *data) {
    const ConstantProbe *probe = data;
    if (!identifier(probe->name) ||
        fputs("#ifndef _GNU_SOURCE\n#define _GNU_SOURCE\n#endif\n", file) == EOF ||
        !headers(file, probe->header) || !cf_c_probe_begin(file)) return false;
    for (unsigned shift = 0; shift < 64; shift += 8)
        if (fprintf(file, "((unsigned long long)(%.*s) >> %u) & 255,\n",
                    CF_STR_FMT(probe->name), shift) < 0) return false;
    return fputs("};\n", file) != EOF;
}

static bool read_constant(FILE *file, void *data) {
    ConstantProbe *probe = data;
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 8) {
        int byte = fgetc(file);
        if (byte == EOF) return false;
        value |= (uint64_t)byte << shift;
    }
    memcpy(&probe->value, &value, sizeof(value));
    return true;
}

int64_t vala_native_constant(VParser *p, CfStr header, CfStr name) {
    ConstantProbe probe = {.header = header, .name = name};
    if (!run_probe(&probe, write_constant, read_constant))
        cf_die(vala_line(p), "Vala: cannot resolve native constant '%.*s' from '%.*s'",
               CF_STR_FMT(name), CF_STR_FMT(header));
    return probe.value;
}

static bool write_string_constant(FILE *file, void *data) {
    const ConstantProbe *probe = data;
    if (!identifier(probe->name) || !headers(file, probe->header) ||
        fputs("const char cfabric_vala_probe[] = \"", file) == EOF) return false;
    if (!cf_c_probe_marker(file, true)) return false;
    return fprintf(file, "\" %.*s;\n", CF_STR_FMT(probe->name)) >= 0;
}

static bool read_string_constant(FILE *file, void *data) {
    ConstantProbe *probe = data;
    char *text = NULL;
    size_t capacity = 0;
    ssize_t length = getdelim(&text, &capacity, 0, file);
    bool complete = length > 0 && !text[length - 1];
    if (complete) probe->value = cf_store_literal(text, (size_t)length);
    free(text);
    return complete;
}

uint32_t vala_native_string_constant(VParser *p, CfStr header, CfStr name) {
    ConstantProbe probe = {.header = header, .name = name};
    if (!run_probe(&probe, write_string_constant, read_string_constant))
        cf_die(vala_line(p), "Vala: cannot resolve native string constant '%.*s' from '%.*s'",
               CF_STR_FMT(name), CF_STR_FMT(header));
    return (uint32_t)probe.value;
}

uint32_t vala_native_slot(VParser *p, const VFunction *function) {
    VFunction *method = &p->unit->functions[function - p->unit->functions];
    if (!method->native_offset) {
        method->native_slot_needed = true;
        vala_prepare_native_slots(p);
    }
    return method->native_offset;
}
