#include "vala.h"
#include "cli.h"
#include "pkgconfig/pkgconfig.h"
#include <ctype.h>
#include <stdlib.h>

static VUnit unit;

enum {
    MOD_STATIC = 1, MOD_PUBLIC = 2, MOD_PRIVATE = 4, MOD_EXTERN = 8, MOD_PROTECTED = 16,
    MOD_VIRTUAL = 32, MOD_ABSTRACT = 64, MOD_OVERRIDE = 128,
    MOD_INTERNAL = 256, MOD_SEALED = 512, MOD_NEW = 1024, MOD_INLINE = 2048, MOD_ASYNC = 4096,
    MOD_CLASS = 8192, MOD_LOCAL_FUNCTION = 16384,
    MOD_ACCESS = MOD_PUBLIC | MOD_PRIVATE | MOD_PROTECTED | MOD_INTERNAL,
};

static void skip_lambda_expression(VParser *p);
static uint32_t closing_paren(const VUnit *unit, uint32_t open);
static void declare_local_function(VParser *p, CfStr name, VType result, bool is_static);
static void prepare_function_defaults(VParser *p, const VFunction *function);
static void skip_member(VParser *p);

static bool enclosed_by(CfStr child, CfStr parent) {
    return !parent.len || (child.len >= parent.len && !memcmp(child.ptr, parent.ptr, parent.len) &&
           (child.len == parent.len || child.ptr[parent.len] == '.'));
}

bool vala_import_visible(const VParser *p, const VImport *import) {
    return p->pos >= import->first && p->pos < import->end;
}

bool vala_is_imported(const VParser *p, CfStr name) {
    if (!vala_posix_profile() && cf_str_eq(name, CF_STR_LIT("GLib"))) return true;
    for (size_t i = 0; i < p->unit->import_count; i++) {
        const VImport *import = &p->unit->imports[i];
        if (cf_str_eq(name, import->name) && vala_import_visible(p, import)) return true;
    }
    return false;
}

static bool in_namespace(const VParser *p, CfStr space) {
    return enclosed_by(p->space, space) || vala_is_imported(p, space);
}

uint16_t vala_enclosing_record(const VParser *p, uint16_t record) {
    uint16_t enclosing = p->unit->records[record].enclosing;
    return enclosing ? enclosing - 1 : V_NO_RECORD;
}

static int vala_relative_space(CfStr lexical, CfStr space, CfStr qualified) {
    for (; lexical.len; lexical = vala_parent_namespace(lexical)) {
        if (qualified.len == lexical.len + 1 + space.len &&
            qualified.ptr[lexical.len] == '.' &&
            !memcmp(qualified.ptr, lexical.ptr, lexical.len) &&
            !memcmp(qualified.ptr + lexical.len + 1, space.ptr, space.len))
            return (int)lexical.len;
    }
    return 0;
}

CfStr vala_qualified_space(const VParser *p, CfStr space) {
    if (!space.len) return space;
    CfStr selected = space, imported = {0};
    int depth = 0;
    bool exact = false, ambiguous = false;
    for (uint16_t i = 0; i < p->unit->namespace_count; i++) {
        if (!p->unit->namespace_declared[i]) continue;
        CfStr candidate = cf_str_cstr(p->unit->namespaces[i]);
        int relative = vala_relative_space(p->space, space, candidate);
        if (relative > depth) {
            depth = relative;
            selected = candidate;
        }
        exact |= cf_str_eq(candidate, space);
        if (candidate.len <= space.len + 1) continue;
        size_t parent_length = candidate.len - space.len - 1;
        if (candidate.ptr[parent_length] != '.' ||
            memcmp(candidate.ptr + parent_length + 1, space.ptr, space.len))
            continue;
        if (vala_is_imported(p, cf_str(candidate.ptr, parent_length))) {
            ambiguous |= imported.len != 0;
            imported = candidate;
        }
    }
    if (depth || exact) return selected;
    if (ambiguous) cf_die(vala_line(p), "Vala: ambiguous namespace '%.*s'", CF_STR_FMT(space));
    return imported.len ? imported : space;
}

static int nested_record(const VParser *p, CfStr name) {
    for (uint16_t enclosing = p->record; enclosing != V_NO_RECORD; enclosing = vala_enclosing_record(p, enclosing)) {
        uint16_t limit = p->unit->record_count;
        for (uint16_t owner = enclosing; owner != V_NO_RECORD && limit--; owner = p->unit->records[owner].parent) {
            if (!p->unit->records[owner].member_space.len) continue;
            for (uint16_t id = 0; id < p->unit->record_count; id++) {
                const VRecord *record = &p->unit->records[id];
                if (record->enclosing == owner + 1 && cf_str_eq(name, record->name)) return id;
            }
        }
    }
    return -1;
}

int vala_find_record(const VParser *p, CfStr space, CfStr name) {
    if (!space.len && p->record != V_NO_RECORD) {
        int nested = nested_record(p, name);
        if (nested >= 0) return nested;
    }
    if (space.len) space = vala_qualified_space(p, space);
    int found = -1, lexical = -1, implicit = -1, relative = 0;
    bool ambiguous = false;
    for (uint16_t i = 0; i < p->unit->record_count; i++) {
        const VRecord *record = &p->unit->records[i];
        if (record->collection || record->thread_pool) continue;
        if (!cf_str_eq(name, record->name)) continue;
        if (space.len) {
            if (cf_str_eq(space, record->space)) return i;
            int depth = vala_relative_space(p->space, space, record->space);
            if (depth > relative) {
                relative = depth;
                lexical = i;
            }
        } else if (enclosed_by(p->space, record->space)) {
            if (lexical < 0 || p->unit->records[lexical].space.len < record->space.len) lexical = i;
        } else if (in_namespace(p, record->space)) {
            ambiguous |= found >= 0;
            found = i;
        } else if (i == p->unit->error_record ||
                   (cf_str_eq(name, CF_STR_LIT("Object")) && cf_str_eq(record->space, CF_STR_LIT("GLib")))) {
            implicit = i;
        }
    }
    if (lexical >= 0) return lexical;
    if (ambiguous) cf_die(vala_line(p), "Vala: ambiguous type '%.*s'", CF_STR_FMT(name));
    return found >= 0 ? found : implicit;
}

static VField *local_field(VParser *p, uint16_t record_id, CfStr name) {
    VRecord *record = &p->unit->records[record_id];
    for (uint32_t i = 0; i < record->field_count; i++) {
        VField *field = &p->unit->fields[record->first_field + i];
        if (cf_str_eq(name, field->name)) return field;
    }
    return NULL;
}

VField *vala_qualified_field(VParser *p, uint16_t record, CfStr name) {
    VField *field = local_field(p, record, name);
    return field && (field->static_member || (field->class_member && field->property)) ? field : NULL;
}

const VField *vala_global_field(VParser *p, CfStr space, CfStr name) {
    for (size_t i = 0; i < p->unit->global_field_count; i++) {
        const VGlobalField *global = &p->unit->global_fields[i];
        if (cf_str_eq(global->space, space) && cf_str_eq(global->field.name, name)) return &global->field;
    }
    return NULL;
}

VField *vala_class_field(VParser *p, uint16_t record, CfStr name) {
    while (record != V_NO_RECORD) {
        VField *field = local_field(p, record, name);
        if (field) return field;
        record = p->unit->records[record].parent;
    }
    return NULL;
}

VField *vala_field(VParser *p, uint16_t record, CfStr name) {
    VField *field = vala_class_field(p, record, name);
    if (field) return field;
    for (; record != V_NO_RECORD; record = p->unit->records[record].parent) {
        const VRecord *type = &p->unit->records[record];
        for (uint16_t i = 0; i < type->interface_count; i++) {
            uint16_t iface = p->unit->interfaces[type->first_interface + i].record;
            VField *candidate = vala_field(p, iface, name);
            if (field && candidate && field != candidate)
                cf_die(vala_line(p), "Vala: ambiguous interface property '%.*s'", CF_STR_FMT(name));
            if (candidate) field = candidate;
        }
    }
    return field;
}

static VFunction *local_function(VParser *p, uint16_t record, CfStr space, CfStr name, bool ctor) {
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        VFunction *fn = &p->unit->functions[i];
        if (!fn->specialization && !fn->interface_implementation && !fn->property_accessor && !fn->local_function &&
            fn->record == record && fn->ctor == ctor && cf_str_eq(name, fn->name) &&
            (record != V_NO_RECORD || cf_str_eq(space, fn->space)))
            return fn;
    }
    return NULL;
}

VFunction *vala_class_function(VParser *p, uint16_t record, CfStr name) {
    for (; record != V_NO_RECORD; record = p->unit->records[record].parent) {
        VFunction *fn = local_function(p, record, (CfStr){0}, name, false);
        if (fn) return fn;
    }
    return NULL;
}

VFunction *vala_function(VParser *p, uint16_t record, CfStr space, CfStr name, bool ctor) {
    if (record != V_NO_RECORD && p->unit->records[record].thread_pool)
        vala_declare_thread_pool_members(p, record);
    if (ctor || record == V_NO_RECORD) return local_function(p, record, space, name, ctor);
    VFunction *found = vala_class_function(p, record, name);
    if (found) return found;
    for (; record != V_NO_RECORD; record = p->unit->records[record].parent) {
        const VRecord *type = &p->unit->records[record];
        for (uint16_t i = 0; i < type->interface_count; i++) {
            uint16_t iface = p->unit->interfaces[type->first_interface + i].record;
            VFunction *candidate = vala_function(p, iface, (CfStr){0}, name, false);
            if (found && candidate && found != candidate)
                cf_die(vala_line(p), "Vala: ambiguous interface method '%.*s'", CF_STR_FMT(name));
            if (candidate) found = candidate;
        }
    }
    return found;
}

bool vala_can_access(VParser *p, uint16_t record, bool private, bool protected) {
    if (record == V_NO_RECORD || (!private && !protected) || p->record == record) return true;
    for (uint16_t current = p->record; current != V_NO_RECORD; current = vala_enclosing_record(p, current)) {
        if (current == record ||
            (protected && vala_is_subtype(p, VT(TY_STRUCT_BASE + current), VT(TY_STRUCT_BASE + record)))) return true;
    }
    return false;
}

bool vala_can_call(VParser *p, const VFunction *fn) {
    if (fn->dispatch_origin) fn = &p->unit->functions[fn->dispatch_origin - 1];
    return vala_can_access(p, fn->record, fn->private, fn->protected);
}

uint16_t vala_builtin_type(CfStr name, CfStr space) {
    if ((!space.len || cf_str_eq(space, CF_STR_LIT("GLib"))) &&
        cf_str_eq(name, CF_STR_LIT("Type")) && vala_has_glib()) return V_GTYPE;
    static const struct { const char *name; uint16_t base; } types[] = {
        {"void", TY_VOID}, {"bool", TY_BOOL}, {"char", TY_I8}, {"uchar", TY_U8},
        {"int8", TY_I8}, {"uint8", TY_U8}, {"int16", TY_I16}, {"uint16", TY_U16},
        {"short", TY_I16}, {"ushort", TY_U16}, {"int", TY_I32}, {"uint", TY_U32},
        {"int32", TY_I32}, {"uint32", TY_U32}, {"unichar", TY_U32},
        {"int64", TY_I64}, {"uint64", TY_U64}, {"float", TY_F32}, {"double", TY_F64},
        {"string", V_STRING}, {"pid_t", TY_I32}, {"uid_t", TY_U32},
        {"gid_t", TY_U32}, {"va_list", V_VA_LIST},
    };
    if ((!space.len || cf_str_eq(space, CF_STR_LIT("GLib"))) && vala_has_glib()) {
        if (cf_str_eq(name, CF_STR_LIT("Quark"))) return TY_U32;
        if (cf_str_eq(name, CF_STR_LIT("TimeSpan"))) return TY_I64;
    }
    if (space.len && !cf_str_eq(space, CF_STR_LIT("GLib")) && !cf_str_eq(space, CF_STR_LIT("Posix")))
        return UINT16_MAX;
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); i++)
        if (cf_str_eq(name, cf_str_cstr(types[i].name))) return types[i].base;
    if (cf_str_eq(name, CF_STR_LIT("long")))
        return cf_target_ilp32() || cf_target_llp64() ? TY_I32 : TY_I64;
    if (cf_str_eq(name, CF_STR_LIT("ulong")))
        return cf_target_ilp32() || cf_target_llp64() ? TY_U32 : TY_U64;
    if (cf_str_eq(name, CF_STR_LIT("size_t"))) return cf_ptr_size() == 4 ? TY_U32 : TY_U64;
    if (cf_str_eq(name, CF_STR_LIT("ssize_t"))) return cf_ptr_size() == 4 ? TY_I32 : TY_I64;
    if (cf_str_eq(name, CF_STR_LIT("mode_t"))) return g_cf.target_os == CF_OS_DARWIN ? TY_U16 : TY_U32;
    if (cf_str_eq(name, CF_STR_LIT("uid_t")) || cf_str_eq(name, CF_STR_LIT("gid_t"))) return TY_U32;
    if (cf_str_eq(name, CF_STR_LIT("off_t")) || cf_str_eq(name, CF_STR_LIT("time_t")))
        return cf_ptr_size() == 4 ? TY_I32 : TY_I64;
    return UINT16_MAX;
}

static int local_delegate(const VParser *p, CfStr space, CfStr name) {
    for (uint16_t i = 0; i < p->unit->delegate_count; i++) {
        const VDelegate *delegate = &p->unit->delegates[i];
        if (cf_str_eq(name, delegate->name) && cf_str_eq(space, delegate->space)) return i;
    }
    return -1;
}

static int find_delegate(VParser *p, CfStr space, CfStr name) {
    if (!space.len) {
        for (uint16_t enclosing = p->record; enclosing != V_NO_RECORD; enclosing = vala_enclosing_record(p, enclosing)) {
            uint16_t limit = p->unit->record_count;
            for (uint16_t owner = enclosing; owner != V_NO_RECORD && limit--; owner = p->unit->records[owner].parent) {
                CfStr scope = p->unit->records[owner].member_space;
                int id = scope.len ? local_delegate(p, scope, name) : -1;
                if (id >= 0) return id;
            }
        }
    }
    int found = -1, relative = 0;
    for (uint16_t i = 0; i < p->unit->delegate_count; i++) {
        VDelegate *delegate = &p->unit->delegates[i];
        if (!cf_str_eq(name, delegate->name)) continue;
        if (space.len) {
            if (cf_str_eq(space, delegate->space)) return i;
            int depth = vala_relative_space(p->space, space, delegate->space);
            if (depth > relative) {
                relative = depth;
                found = i;
            }
        } else if (in_namespace(p, delegate->space) &&
                   (found < 0 || delegate->space.len > p->unit->delegates[found].space.len)) {
            found = i;
        }
    }
    return found;
}

VType vala_nullable_type(VParser *p, VType type) {
    if (vala_is_numeric(type) || vala_is_enum(type) || vala_is_struct(p, type) ||
        vala_types_equal(type, VT(TY_BOOL)))
        type.boxed_value = true;
    if (!vala_is_pointer(type))
        cf_die(vala_line(p), "Vala: boxing this value type is unsupported");
    type.nullable = true;
    return type;
}

static int glib_func_type(VParser *p, CfStr space, CfStr name) {
    CfStr glib = CF_STR_LIT("GLib");
    if (!cf_str_eq(name, CF_STR_LIT("Func")) ||
        (space.len ? !cf_str_eq(space, glib) : !vala_is_imported(p, glib)) || !vala_has_glib())
        return -1;
    vala_expect_type_open(p, "'<' after GLib.Func");
    VType element = vala_type(p, true);
    vala_type_close(p, "'>' after GLib.Func element type");
    if (element.array || element.boxed_value ||
        !(element.stars || element.base == V_STRING || vala_is_class(p, element)))
        cf_die(vala_line(p), "Vala: GLib.Func requires a reference or pointer element type");

    CfStr specialized = CF_STR_LIT("<GLib.Func>");
    VUnit *u = p->unit;
    for (uint16_t i = 0; i < u->delegate_count; i++) {
        const VDelegate *delegate = &u->delegates[i];
        if (!cf_str_eq(delegate->name, specialized)) continue;
        VType previous = u->params[delegate->params].type;
        if (vala_types_equal(previous, element) && previous.unowned == element.unowned)
            return i;
    }
    if (u->delegate_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many delegate types");
    uint16_t id = u->delegate_count++;
    u->delegates[id] = (VDelegate){.name = specialized, .space = glib, .result = VT(TY_VOID),
                                  .count = 1, .target_index = 1, .params = (uint32_t)u->param_count,
                                  .access = V_ACCESS_PUBLIC, .enclosing = V_NO_RECORD};
    u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 1);
    u->params[u->param_count++] = (VParam){.type = element};
    return id;
}

static int type_record(const VParser *p, CfStr space, CfStr name, bool absolute) {
    if (!absolute) return vala_find_record(p, space, name);
    for (uint16_t i = 0; i < p->unit->record_count; i++) {
        const VRecord *record = &p->unit->records[i];
        if (!record->collection && !record->thread_pool &&
            cf_str_eq(space, record->space) && cf_str_eq(name, record->name)) return i;
    }
    return -1;
}

VType vala_type(VParser *p, bool required) {
    uint32_t start = p->pos;
    bool unowned = vala_take_word(p, CF_STR_LIT("unowned")) || vala_take_word(p, CF_STR_LIT("weak"));
    const VToken *token = p->unit->tokens + p->pos;
    bool absolute = vala_word(*token, CF_STR_LIT("global")) && token[1].kind == ':' && token[2].kind == ':';
    if (absolute) p->pos += 3;
    CfStr name = vala_peek(p).text;
    if (!vala_take(p, V_ID)) {
        if (required) cf_die(vala_line(p), "Vala: expected a type");
        p->pos = start;
        return VT(UINT16_MAX);
    }
    CfStr space = {0};
    uint16_t base = vala_builtin_type(name, space);
    VType substitution = VT(UINT16_MAX);
    if (!absolute && p->record != V_NO_RECORD) {
        const VRecord *record = &p->unit->records[p->record];
        for (unsigned i = 0; i < record->type_param_count; i++)
            if (cf_str_eq(name, record->type_params[i])) substitution = vala_type_parameter(p->record, i);
    }
    if (p->specialization && !absolute) {
        const VSpecialization *spec = &p->unit->specializations[p->specialization - 1];
        const VGeneric *generic = &p->unit->generics[spec->generic];
        for (uint8_t i = 0; i < generic->count; i++) {
            if (cf_str_eq(name, generic->params[i])) substitution = spec->arguments[i];
        }
    }
    if (substitution.base != UINT16_MAX) base = substitution.base;
    uint8_t enum_kind = 0;
    uint16_t instantiation = 0;
    char scope[CF_IDENT_SIZE];
    size_t length = 0;
    if (base == UINT16_MAX) {
        int record = type_record(p, space, name, absolute);
        while (record < 0 && base == UINT16_MAX && vala_kind(p) == '.' &&
               p->unit->tokens[p->pos + 1].kind == V_ID) {
            if (length + name.len + 2 > sizeof(scope))
                cf_die(vala_line(p), "Vala: qualified type name is too long");
            if (length) scope[length++] = '.';
            memcpy(scope + length, name.ptr, name.len);
            length += name.len;
            space = cf_str(scope, length);
            p->pos++;
            name = vala_name(p);
            base = vala_builtin_type(name, space);
            if (base == UINT16_MAX) record = type_record(p, space, name, absolute);
        }
        int delegate = -1;
        while (record >= 0 && vala_kind(p) == '.' && p->unit->tokens[p->pos + 1].kind == V_ID) {
            CfStr members = p->unit->records[record].member_space;
            if (!members.len) break;
            CfStr member = p->unit->tokens[p->pos + 1].text;
            int nested = type_record(p, members, member, absolute);
            if (nested < 0) delegate = absolute ? local_delegate(p, members, member) : find_delegate(p, members, member);
            if (nested < 0 && delegate < 0) break;
            p->pos += 2;
            record = nested;
        }
        if (record < 0 && vala_kind(p) == '<') {
            record = vala_collection_type(p, space, name);
            if (record < 0) record = vala_thread_pool_type(p, space, name);
            if (record < 0) delegate = glib_func_type(p, space, name);
        }
        if (record >= 0) {
            const VRecord *decl = &p->unit->records[record];
            if (decl->type_param_count && vala_take_type_open(p)) {
                VType arguments[V_MAX_GENERIC_PARAMS];
                for (unsigned i = 0; i < decl->type_param_count; i++) {
                    if (i) vala_expect(p, ',', "',' between type arguments");
                    arguments[i] = vala_type(p, true);
                }
                vala_type_close(p, "'>' after type arguments");
                instantiation = vala_instantiate(p, (uint16_t)record, arguments).generic;
            }
            if (decl->binding_source && cf_str_eq(decl->space, CF_STR_LIT("GLib")) &&
                cf_str_eq(decl->name, CF_STR_LIT("Thread"))) {
                vala_expect_type_open(p, "'<' after Thread");
                if (!vala_types_equal(vala_type(p, true), VP(TY_VOID)))
                    cf_die(vala_line(p), "Vala: Thread currently requires a void* result");
                vala_type_close(p, "'>' after Thread result");
            }
            base = (uint16_t)(TY_STRUCT_BASE + record);
            enum_kind = decl->enum_kind;
        }
        else if (base == UINT16_MAX) {
            if (delegate < 0) delegate = absolute ? local_delegate(p, space, name) : find_delegate(p, space, name);
            if (delegate >= 0) base = (uint16_t)(V_DELEGATE_BASE + delegate);
        }
    }
    if (base == UINT16_MAX) {
        if (required) cf_die(vala_line(p), "Vala: unknown type '%.*s'", CF_STR_FMT(name));
        p->pos = start;
        return VT(UINT16_MAX);
    }
    VType type = VT(base);
    type.generic = instantiation;
    type.byte_char = base == TY_I8 && cf_str_eq(name, CF_STR_LIT("char"));
    type.unicode_char = base == TY_U32 && cf_str_eq(name, CF_STR_LIT("unichar"));
    type.enum_kind = enum_kind;
    if (base == V_GTYPE) type = vala_gtype();
    if (substitution.base != UINT16_MAX) type = substitution;
    while (vala_take(p, '*')) {
        if (type.stars == UINT8_MAX - 2) cf_die(vala_line(p), "Vala: too many pointer indirections");
        type.stars++;
    }
    bool element_nullable = vala_kind(p) == '?';
    unsigned rank = vala_array_rank(p->unit->tokens + p->pos + element_nullable);
    if (rank && element_nullable) {
        p->pos++;
        type = vala_nullable_type(p, type);
    }
    if (rank) {
        if (type.array) cf_die(vala_line(p), "Vala: nested array types are unsupported");
        if (rank > V_MAX_ARRAY_RANK)
            cf_die(vala_line(p), "Vala: array rank exceeds %d", V_MAX_ARRAY_RANK);
        type.array = rank;
        p->pos += rank + 1;
        type.element_nullable = type.nullable;
        type.element_boxed = type.boxed_value;
        type.nullable = type.boxed_value = false;
        VType element = vala_array_element(type);
        if (vala_types_equal(element, VT(TY_VOID)))
            cf_die(vala_line(p), "Vala: unsupported array element type");
    }
    if (vala_kind(p) == '?' && (required || p->unit->tokens[p->pos + 1].kind == V_ID ||
                                           p->unit->tokens[p->pos + 1].kind == ')')) {
        type = vala_nullable_type(p, type);
        p->pos++;
    }
    if (required && type.base == V_TYPE_PARAMETER && (type.array || type.stars))
        cf_die(vala_line(p), "Vala: arrays and pointers of type parameters are unsupported");
    if (required && !p->binding_source && type.base == V_VA_LIST &&
        (type.array || type.stars || type.nullable))
        cf_die(vala_line(p), "Vala: va_list requires a non-null cursor value");
    /* Ownership qualifiers have no effect on scalars and raw pointers. */
    type.unowned = unowned && (type.array || type.boxed_value || vala_types_equal(type, VT(V_STRING)) ||
        type.base == V_TYPE_PARAMETER || vala_is_class(p, type) || vala_is_delegate(type) || vala_is_struct(p, type));
    return type;
}

static VType parse_parameter_type(VParser *p) {
    if (vala_word(vala_peek(p), CF_STR_LIT("weak")))
        cf_die(vala_line(p), "Vala: use 'unowned' for a borrowed parameter");
    return vala_type(p, true);
}

static uint16_t modifiers(VParser *p) {
    uint16_t bits = 0;
    for (;;) {
        uint16_t next;
        if (vala_take_word(p, CF_STR_LIT("static"))) next = MOD_STATIC;
        else if (vala_take_word(p, CF_STR_LIT("public"))) next = MOD_PUBLIC;
        else if (vala_take_word(p, CF_STR_LIT("internal"))) next = MOD_INTERNAL;
        else if (vala_take_word(p, CF_STR_LIT("private"))) next = MOD_PRIVATE;
        else if (vala_take_word(p, CF_STR_LIT("protected"))) next = MOD_PROTECTED;
        else if (vala_take_word(p, CF_STR_LIT("extern"))) next = MOD_EXTERN;
        else if (vala_take_word(p, CF_STR_LIT("virtual"))) next = MOD_VIRTUAL;
        else if (vala_take_word(p, CF_STR_LIT("abstract"))) next = MOD_ABSTRACT;
        else if (vala_take_word(p, CF_STR_LIT("override"))) next = MOD_OVERRIDE;
        else if (vala_take_word(p, CF_STR_LIT("sealed"))) next = MOD_SEALED;
        else if (vala_take_word(p, CF_STR_LIT("new"))) next = MOD_NEW;
        else if (vala_take_word(p, CF_STR_LIT("inline"))) next = MOD_INLINE;
        else if (vala_take_word(p, CF_STR_LIT("async"))) next = MOD_ASYNC;
        else return bits;
        if (bits & next || ((next & MOD_ACCESS) && (bits & MOD_ACCESS)))
            cf_die(vala_line(p), "Vala: conflicting declaration modifiers");
        bits |= next;
    }
}

static enum VAccess declared_access(uint16_t mods, enum VAccess fallback) {
    if (mods & MOD_PUBLIC) return V_ACCESS_PUBLIC;
    if (mods & MOD_PROTECTED) return V_ACCESS_PROTECTED;
    if (mods & MOD_INTERNAL) return V_ACCESS_INTERNAL;
    if (mods & MOD_PRIVATE) return V_ACCESS_PRIVATE;
    return fallback;
}

static enum VAccess effective_access(VParser *p, enum VAccess access, uint16_t owner) {
    for (; owner != V_NO_RECORD; owner = vala_enclosing_record(p, owner)) {
        enum VAccess enclosing = p->unit->records[owner].access;
        if (enclosing > access) access = enclosing;
    }
    return access;
}

static void check_type_access(VParser *p, VType type, uint16_t mods, enum VAccess fallback,
                              uint16_t owner, const char *description) {
    if (p->binding_source || p->specialization) return;
    enum VAccess access = V_ACCESS_PUBLIC;
    CfStr name = {0};
    uint16_t enclosing = V_NO_RECORD;
    if (type.base >= TY_STRUCT_BASE && type.base < TY_STRUCT_BASE + p->unit->record_count) {
        const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
        name = record->name;
        access = record->access;
        enclosing = vala_enclosing_record(p, type.base - TY_STRUCT_BASE);
    } else if (vala_is_delegate(type)) {
        const VDelegate *delegate = &p->unit->delegates[type.base - V_DELEGATE_BASE];
        name = delegate->name;
        access = delegate->access;
        enclosing = delegate->enclosing;
    }
    if (effective_access(p, access, enclosing) > effective_access(p, declared_access(mods, fallback), owner))
        cf_die(vala_line(p), "Vala: %s type '%.*s' is less accessible than its declaration",
               description, CF_STR_FMT(name));
}

static void declare_throws(VParser *p, uint16_t mods, enum VAccess fallback,
                           uint32_t *first, uint32_t *count) {
    if (!vala_take_word(p, CF_STR_LIT("throws"))) return;
    if (vala_posix_profile() && !p->binding_source)
        cf_die(vala_line(p), "Vala: throws is not supported in the POSIX profile");
    *first = (uint32_t)p->unit->error_count;
    do {
        VErrorSpec spec = vala_error_spec(p);
        check_type_access(p, VT(TY_STRUCT_BASE + spec.domain), mods, fallback, p->record, "error");
        vala_add_error_spec(p, spec);
        ++*count;
    } while (vala_take(p, ','));
}

static void skip_block(VParser *p) {
    vala_expect(p, '{', "'{'");
    unsigned nesting = 1;
    while (nesting) {
        if (vala_kind(p) == V_EOF) cf_die(vala_line(p), "Vala: unterminated block");
        int kind = vala_kind(p);
        p->pos++;
        if (kind == '{') nesting++;
        if (kind == '}') nesting--;
    }
}

static uint32_t skip_contracts(VParser *p, CfStr keyword) {
    uint32_t first = p->pos;
    while (vala_take_word(p, keyword)) {
        uint32_t open = p->pos;
        vala_expect(p, '(', "'(' after contract keyword");
        uint32_t close = closing_paren(p->unit, open);
        if (!close) cf_die(vala_line(p), "Vala: unterminated method contract");
        p->pos = close + 1;
    }
    return p->pos == first ? 0 : first;
}

static void skip_initializer(VParser *p, int separator) {
    unsigned depth = 0;
    while (vala_kind(p) != V_EOF) {
        int kind = vala_kind(p);
        if (!depth && (kind == separator || kind == '}')) return;
        if (kind == '(' || kind == '[' || kind == '{') depth++;
        if (kind == ')' || kind == ']' || kind == '}') {
            if (!depth) cf_die(vala_line(p), "Vala: unbalanced initializer");
            depth--;
        }
        p->pos++;
    }
}

static void set_core_name(VParser *p, IPCore *core, VFunction *fn) {
    CfStr owner = fn->record == V_NO_RECORD ? (CfStr){0} : p->unit->records[fn->record].name;
    int length;
    if (fn->local_function) {
        snprintf(core->name, sizeof(core->name), "__cf_vala_local_%u", fn->core);
        return;
    }
    if (fn->entry) {
        strcpy(core->name, "main");
        return;
    }
    if (!fn->space.len && !owner.len) {
        if (fn->name.len >= sizeof(core->name)) cf_die(vala_line(p), "Vala: function name too long");
        cf_str_terminate(core->name, fn->name);
        return;
    }
    /* Include lengths to keep namespace, type, and member names unambiguous. */
    if (fn->interface_implementation) {
        snprintf(core->name, sizeof(core->name), "__cf_vala_implementation_%u", fn->core);
        return;
    }
    length = snprintf(core->name, sizeof(core->name), "__cf_vala_%zu_%.*s_%zu_%.*s_%s%.*s",
                      fn->space.len, CF_STR_FMT(fn->space), owner.len, CF_STR_FMT(owner),
                      fn->ctor ? "new_" : "call_", CF_STR_FMT(fn->name));
    if (length < 0 || (size_t)length >= sizeof(core->name))
        cf_die(vala_line(p), "Vala: mangled function name too long");
}

void vala_native_parameter_order(VFunction *fn, CType *types, const double *positions, uint8_t count) {
    CType original[MAX_CALL_ARGS];
    memcpy(original, types, count * sizeof(*types));
    fn->abi_count = count;
    for (uint8_t i = 0; i < count; i++) {
        uint8_t j = i;
        double position = positions[i] < 0 ? positions[i] + 32768 : positions[i];
        while (j) {
            double previous = positions[fn->abi_order[j - 1]];
            if (previous < 0) previous += 32768;
            if (previous <= position) break;
            fn->abi_order[j] = fn->abi_order[j - 1];
            j--;
        }
        fn->abi_order[j] = i;
    }
    for (uint8_t i = 0; i < count; i++) types[i] = original[fn->abi_order[i]];
}

uint8_t vala_native_array_length_base(CfStr name) {
    if (!name.len) return TY_I32;
    static const struct { const char *name; uint8_t type; } types[] = {
        {"int", TY_I32}, {"gint", TY_I32}, {"int32_t", TY_I32}, {"gint32", TY_I32},
        {"unsigned int", TY_U32}, {"uint", TY_U32}, {"guint", TY_U32}, {"uint32_t", TY_U32}, {"guint32", TY_U32},
        {"int64_t", TY_I64}, {"gint64", TY_I64}, {"uint64_t", TY_U64}, {"guint64", TY_U64},
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); i++)
        if (cf_str_eq(name, cf_str_cstr(types[i].name))) return types[i].type;
    if (cf_str_eq(name, CF_STR_LIT("size_t")) || cf_str_eq(name, CF_STR_LIT("gsize")))
        return cf_ptr_size() == 4 ? TY_U32 : TY_U64;
    if (cf_str_eq(name, CF_STR_LIT("ssize_t")) || cf_str_eq(name, CF_STR_LIT("gssize")))
        return cf_ptr_size() == 4 ? TY_I32 : TY_I64;
    if (cf_str_eq(name, CF_STR_LIT("long")) || cf_str_eq(name, CF_STR_LIT("glong")))
        return cf_long_size() == 4 ? TY_I32 : TY_I64;
    if (cf_str_eq(name, CF_STR_LIT("unsigned long")) || cf_str_eq(name, CF_STR_LIT("gulong")))
        return cf_long_size() == 4 ? TY_U32 : TY_U64;
    return TY_VOID;
}

static uint8_t native_array_length_type(VParser *p, CfStr name) {
    uint8_t base = vala_native_array_length_base(name);
    if (base == TY_VOID) cf_die(vala_line(p), "Vala: unsupported native array length type '%.*s'", CF_STR_FMT(name));
    return base;
}

static CfStr native_function_prefix(VParser *p, const VRecord *record, char prefix[CF_IDENT_SIZE]) {
    if (record && record->cprefix.len) return record->cprefix;
    CfStr space = p->native_prefix_space;
    if (record || !space.len || space.len >= p->space.len || !p->native_prefix.len)
        return p->native_prefix;
    size_t used = p->native_prefix.len;
    if (used >= CF_IDENT_SIZE) cf_die(vala_line(p), "Vala: native namespace prefix too long");
    memcpy(prefix, p->native_prefix.ptr, used);
    for (size_t i = space.len + 1; i < p->space.len; i++) {
        unsigned char c = p->space.ptr[i];
        if (used + 2 >= CF_IDENT_SIZE) cf_die(vala_line(p), "Vala: native namespace prefix too long");
        if (isupper(c) && islower((unsigned char)p->space.ptr[i - 1])) prefix[used++] = '_';
        prefix[used++] = c == '.' ? '_' : (char)tolower(c);
    }
    prefix[used++] = '_';
    return cf_str(prefix, used);
}

static void define_function(VParser *p, CfStr name, VType result, uint16_t mods, bool ctor,
                            VAttributes attr, uint16_t implemented_interface) {
    VRecord *record = p->record == V_NO_RECORD ? NULL : &p->unit->records[p->record];
    bool is_local = (mods & MOD_LOCAL_FUNCTION) != 0;
    bool external = !is_local && ((mods & MOD_EXTERN) || p->binding_source ||
                                  (record && record->foreign && !record->error_type));
    bool generic_instance = record && record->type_param_count && !(mods & (MOD_STATIC | MOD_CLASS | MOD_ASYNC));
    if (result.base == V_TYPE_PARAMETER && !generic_instance)
        cf_die(vala_line(p), "Vala: this method cannot return a type parameter");
    if (result.base == V_VA_LIST)
        cf_die(vala_line(p), "Vala: methods cannot return va_list");
    bool native_virtual = p->binding_source && record && record->gobject && !ctor &&
        !(mods & (MOD_STATIC | MOD_ASYNC)) && ((mods & (MOD_VIRTUAL | MOD_ABSTRACT)) || attr.vfunc_name.len);
    bool native_required = native_virtual && (mods & MOD_ABSTRACT);
    bool binding_override = p->binding_source && (mods & MOD_OVERRIDE) && !attr.cname.len;
    if (attr.no_wrapper && !native_virtual)
        cf_die(vala_line(p), "Vala: NoWrapper requires a native virtual method");
    if (p->binding_source) mods &= ~(MOD_VIRTUAL | MOD_ABSTRACT | MOD_OVERRIDE);
    if ((mods & MOD_PROTECTED) && (!record || !record->is_class))
        cf_die(vala_line(p), "Vala: protected methods require a class or interface");
    enum VAccess fallback = !record || external ? V_ACCESS_INTERNAL :
        (ctor && !record->is_class ? V_ACCESS_PUBLIC : V_ACCESS_PRIVATE);
    enum VAccess access = declared_access(mods, fallback);
    if (access == V_ACCESS_PRIVATE) mods |= MOD_PRIVATE;
    check_type_access(p, result, mods, fallback, p->record, "return");
    if ((mods & MOD_SEALED) || ((mods & MOD_NEW) && (!record || ctor || (mods & MOD_OVERRIDE))))
        cf_die(vala_line(p), "Vala: invalid modifier for this method");
    uint8_t dispatch = mods & (MOD_VIRTUAL | MOD_ABSTRACT | MOD_OVERRIDE);
    if (dispatch && ((dispatch & (dispatch - 1)) || !record || !record->is_class ||
                     record->compact || external || ctor || (mods & (MOD_STATIC | MOD_PRIVATE))))
        cf_die(vala_line(p), "Vala: invalid modifier for a virtual method");
    if ((mods & MOD_ABSTRACT) && !record->abstract && !record->interface)
        cf_die(vala_line(p), "Vala: an abstract method requires an abstract class");
    bool record_result = vala_is_struct(p, result);
    if (external && ((record_result && (native_virtual || (mods & MOD_ASYNC))) ||
                     (ctor && (!record || !record->foreign))))
        cf_die(vala_line(p), "Vala: unsupported external result type");
    bool delegate_result = vala_delegate_has_target(p, result);
    if (external && delegate_result && (mods & MOD_ASYNC))
        cf_die(vala_line(p), "Vala: a native delegate result with a target requires a synchronous method");
    if (attr.instance_pos_set && attr.instance_pos != 0 && attr.instance_pos != -1)
        cf_die(vala_line(p), "Vala: method instance_pos must be 0 or -1");
    if (ctor && record->is_class) result = VT(TY_STRUCT_BASE + p->record);
    if (!is_local && !implemented_interface && local_function(p, p->record, p->space, name, ctor))
        cf_die(vala_line(p), "Vala: duplicate function '%.*s'", CF_STR_FMT(name));
    if (p->unit->function_count == V_MAX_FUNCTIONS)
        cf_die(vala_line(p), "Vala: too many functions");
    uint8_t native_array_length = 0;
    bool native_array_terminated = false;
    const char *native_array_size = NULL;
    if (external && result.array) {
        VType element = vala_array_element(result);
        /* GInetAddress returns a borrowed buffer whose size depends on its family. */
        if (p->binding_source && attr.no_length && record &&
            cf_str_eq(record->space, CF_STR_LIT("GLib")) &&
            cf_str_eq(record->name, CF_STR_LIT("InetAddress")) && cf_str_eq(name, CF_STR_LIT("to_bytes")))
            native_array_size = "g_inet_address_get_native_size";
        if (mods & MOD_ASYNC)
            cf_die(vala_line(p), "Vala: native array returns require a synchronous function");
        if (attr.no_length && !attr.null_terminated && !native_array_size)
            cf_die(vala_line(p), "Vala: native array returns require a length output or a terminator");
        if (attr.no_length && result.array > 1)
            cf_die(vala_line(p), "Vala: native multidimensional array returns require dimension lengths");
        if (vala_is_struct(p, vala_box_contents(element)) || vala_is_delegate(element) ||
            (vala_is_compact(p, element) && !result.unowned && !vala_can_retain_class(p, element)) ||
            (!vala_posix_profile() && vala_types_equal(element, VT(TY_BOOL))))
            cf_die(vala_line(p), "Vala: unsupported native array result element type");
        native_array_terminated = attr.no_length && attr.null_terminated;
        if (!attr.no_length)
            native_array_length = native_array_length_type(p, attr.array_length_type);
    }
    if (ctor && (mods & MOD_STATIC)) cf_die(vala_line(p), "Vala: a constructor cannot be static");
    if (ctor && record->abstract && (mods & MOD_PUBLIC))
        cf_die(vala_line(p), "Vala: a constructor of an abstract class cannot be public");
    if (attr.modifies_receiver &&
        (!external || !record || !record->compact || record->ref_function.len ||
         ctor || (mods & MOD_STATIC) || !vala_types_equal(result, VT(TY_VOID))))
        cf_die(vala_line(p), "Vala: ReturnsModifiedPointer requires a void native compact instance method");
    if (attr.destroys_receiver && (!external || !record || !record->is_class ||
                                  ctor || (mods & MOD_STATIC) || attr.modifies_receiver))
        cf_die(vala_line(p), "Vala: DestroysInstance requires a native class instance method");
    VFunction *fn = &p->unit->functions[p->unit->function_count++];
    *fn = (VFunction){.name = name, .space = p->space, .record = p->record, .result = result,
                      .params = (uint32_t)p->unit->param_count, .external = external,
                      .receiver = !is_local && record && !(mods & MOD_STATIC) && !(external && ctor), .ctor = ctor,
                      .local_function = is_local, .specialization = is_local ? p->specialization : 0,
                      .class_constructor = ctor && !external && record->is_class,
                      .class_method = (mods & MOD_CLASS) != 0,
                      .receiver_last = external && attr.receiver_last,
                      .modifies_receiver = attr.modifies_receiver,
                      .destroys_receiver = attr.destroys_receiver, .floating_result = attr.floating_result,
                      .private = (mods & MOD_PRIVATE) != 0, .protected = (mods & MOD_PROTECTED) != 0,
                      .virtual_decl = (mods & (MOD_VIRTUAL | MOD_ABSTRACT)) != 0,
                      .abstract = (mods & MOD_ABSTRACT) != 0, .override = (mods & MOD_OVERRIDE) != 0,
                      .interface_implementation = implemented_interface,
                      .native_virtual = native_virtual, .native_required = native_required,
                      .binding_override = binding_override,
                      .native_array_length = native_array_length, .native_array_size = native_array_size,
                      .native_array_terminated = native_array_terminated,
                      .async = (mods & MOD_ASYNC) != 0,
                      .native_owned_string = p->binding_source && vala_owns_string(result),
                      .public_api = access == V_ACCESS_PUBLIC && !external,
                      .export_name = attr.cname, .dbus_name = attr.dbus_name,
                      .native_member = attr.vfunc_name.len ? attr.vfunc_name : name,
                      .native_header = attr.c_header};
    CType types[MAX_CALL_ARGS];
    VParam params[MAX_CALL_ARGS];
    double positions[MAX_CALL_ARGS] = {0};
    uint16_t value_records[MAX_CALL_ARGS] = {0};
    uint8_t value_result = UINT8_MAX;
    uint8_t abi_count = 0;
    if (!external && (record_result || delegate_result))
        types[abi_count++] = vala_abi_type(VP(TY_VOID));
    VType receiver_type = record && record->enum_kind ? vala_record_type(p, p->record) : VP(TY_VOID);
    if (fn->receiver && !fn->receiver_last) types[abi_count++] = vala_abi_type(receiver_type);
    if (ctor) for (unsigned i = 0; i < record->type_param_count; i++) {
        types[abi_count++] = vala_abi_type(vala_gtype());
        types[abi_count++] = vala_abi_type(VP(TY_VOID));
        types[abi_count++] = vala_abi_type(VP(TY_VOID));
    }
    vala_expect(p, '(', "'('");
    if (!vala_take(p, ')')) {
        do {
            if (vala_take(p, V_DOTS)) {
                if (!fn->count && !fn->receiver)
                    cf_die(vala_line(p), "Vala: variadic methods require a fixed parameter");
                if (!external && (ctor || is_local || implemented_interface || (record && record->interface) ||
                    (mods & (MOD_VIRTUAL | MOD_ABSTRACT | MOD_OVERRIDE | MOD_ASYNC))))
                    cf_die(vala_line(p), "Vala: unsupported variadic method declaration");
                if (!external && ((g_cf.target_os != CF_OS_DARWIN && g_cf.target_os != CF_OS_LINUX) ||
                    (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_ARM64) ||
                    (g_cf.target_arch == ARCH_ARM64 && (g_cf.target_os == CF_OS_DARWIN) != CF_ABI_DARWIN)))
                    cf_die(vala_line(p), "Vala: variadic method definitions are unsupported for this target ABI");
                fn->variadic = true;
                fn->variadic_sentinel = attr.format ? V_SENTINEL_NONE : attr.sentinel_set ? attr.sentinel :
                    p->binding_source || !external ? V_SENTINEL_NULL : V_SENTINEL_NONE;
                fn->format = attr.format;
                fn->sentinel_value = attr.sentinel_value;
                break;
            }
            VAttributes param_attr = vala_attributes(p);
            enum VParamMode mode = vala_arg_mode(p);
            bool owned = vala_take_word(p, CF_STR_LIT("owned"));
            VType type = parse_parameter_type(p);
            if (type.base == V_VA_LIST && (fn->async || mode != V_IN || owned) && !p->binding_source)
                cf_die(vala_line(p), "Vala: va_list requires a borrowed synchronous parameter");
            if (type.base == V_TYPE_PARAMETER && (!generic_instance || mode != V_IN))
                cf_die(vala_line(p), "Vala: this parameter requires a concrete type");
            check_type_access(p, type, mods, fallback, p->record, "parameter");
            CfStr param_name = vala_name(p);
            uint32_t initializer = 0;
            bool default_null = false;
            if (vala_take(p, '=')) {
                bool nullable_out = mode == V_OUT && !type.array;
                default_null = external && (type.array || nullable_out || (fn->async && vala_is_delegate(type))) &&
                               vala_take_word(p, CF_STR_LIT("null"));
                if (!default_null && (mode != V_IN || type.array || vala_is_struct(p, type) || p->specialization ||
                                      type.base == V_TYPE_PARAMETER))
                    cf_die(vala_line(p), "Vala: unsupported parameter default");
                if (!default_null) {
                    initializer = p->pos;
                    skip_lambda_expression(p);
                }
            }
            bool native_delegate_ref = external && mode != V_IN && vala_delegate_has_target(p, type);
            if (mode != V_IN) {
                if ((native_delegate_ref && fn->async) ||
                    vala_types_equal(type, VT(TY_VOID)))
                    cf_die(vala_line(p), "Vala: unsupported ref or out parameter type");
                type.stars++;
            }
            if (native_virtual && vala_is_struct(p, type)) {
                const VRecord *aggregate = &p->unit->records[type.base - TY_STRUCT_BASE];
                if (!aggregate->native_gvalue && !aggregate->native_c_layout)
                    cf_die(vala_line(p), "Vala: use pointer types for aggregate extern parameters");
            }
            if (external && type.array) {
                VType element = vala_array_element(type);
                element.stars -= mode != V_IN;
                if (vala_is_struct(p, vala_box_contents(element)))
                    cf_die(vala_line(p), "Vala: native record arrays require a binding ABI");
                if (mode != V_IN && !vala_posix_profile() && vala_types_equal(element, VT(TY_BOOL)))
                    cf_die(vala_line(p), "Vala: native ref and out bool arrays require ABI conversion");
            }
            if (vala_types_equal(type, VT(TY_VOID))) cf_die(vala_line(p), "Vala: parameter cannot have type void");
            bool no_length = external && type.array && ((!result.array && attr.no_length) || param_attr.no_length);
            if (no_length && mode != V_IN)
                cf_die(vala_line(p), "Vala: ref and out arrays require a native length parameter");
            bool native_terminated_array = param_attr.null_terminated && type.array;
            if (native_terminated_array &&
                (!external || mode != V_IN || !vala_is_strv(type)))
                cf_die(vala_line(p), "Vala: zero-terminated native array parameters require a string[] input");
            bool delegate_target = vala_delegate_has_target(p, type);
            if (param_attr.native_closure) {
                if (!external || !delegate_target || !owned || mode != V_IN || fn->async)
                    cf_die(vala_line(p), "Vala: GClosure requires an owned native callback parameter");
                delegate_target = false;
            }
            enum VCallbackScope scope = V_CALLBACK_CALL;
            if (external && delegate_target) {
                const VDelegate *delegate = &p->unit->delegates[type.base - V_DELEGATE_BASE];
                scope = param_attr.scope_set ? param_attr.scope : delegate->scope;
                if (scope == V_CALLBACK_CALL && owned && !param_attr.scope_set) scope = V_CALLBACK_NOTIFIED;
            }
            if (native_delegate_ref && !type.unowned) scope = V_CALLBACK_NOTIFIED;
            if (owned && type.array && (type.unowned || (external && fn->async)))
                cf_die(vala_line(p), "Vala: invalid ownership for an array parameter");
            bool owned_value = (!external || !fn->async) && mode == V_IN && owned &&
                               (vala_is_class(p, type) || vala_owns_string(type) ||
                                vala_owns_parameter(type) || (!external && delegate_target)) && !type.unowned;
            if (owned && !type.array && !vala_is_delegate(type) && !native_delegate_ref && !owned_value)
                cf_die(vala_line(p), "Vala: unsupported explicit owned parameter");
            if (fn->async && !external && mode == V_IN && !owned_value &&
                vala_is_compact(p, type) && !vala_can_retain_class(p, type))
                type.unowned = true;
            if (external && !delegate_target && !native_delegate_ref &&
                (param_attr.delegate_target_pos_set || param_attr.destroy_notify_pos_set))
                cf_die(vala_line(p), "Vala: callback target positions require a stateful delegate");
            if (param_attr.destroy_notify_pos_set && scope != V_CALLBACK_NOTIFIED)
                cf_die(vala_line(p), "Vala: destroy_notify_pos requires a notified callback");
            unsigned lengths = no_length ? 0 : type.array;
            uint8_t length_base = native_array_length_type(p, param_attr.array_length_type);
            if (length_base != TY_I32 && (!external || mode != V_IN))
                cf_die(vala_line(p), "Vala: native length types on parameters require a borrowed or owned input array");
            if (param_attr.length_pos_set && (!external || !lengths))
                cf_die(vala_line(p), "Vala: array_length_pos requires a native array length");
            double position = param_attr.position_set ? param_attr.position : fn->count + 1.0;
            bool length_first = external && lengths && param_attr.length_pos_set && param_attr.length_pos < position;
            if (abi_count + 1 + lengths + delegate_target + native_delegate_ref + (scope == V_CALLBACK_NOTIFIED) +
                (fn->receiver && fn->receiver_last) > MAX_CALL_ARGS)
                cf_die(vala_line(p), "Vala: too many function parameters");
            params[fn->count] = (VParam){
                .name = param_name, .type = type, .mode = mode,
                .length_first = length_first, .no_length = no_length,
                .initializer = initializer, .default_null = default_null,
                .native_length_base = length_base,
                .callback_scope = scope, .native_delegate_ref = native_delegate_ref,
                .owned_array = owned && type.array, .owned_value = owned_value,
                .native_terminated_array = native_terminated_array, .native_closure = param_attr.native_closure,
            };
            fn->count++;
            double length = param_attr.length_pos_set ? param_attr.length_pos : position + 0.1;
            VType length_type = mode == V_IN ? VT(length_base) : VP(length_base);
            if (length_first)
                for (unsigned i = 0; i < lengths; i++) {
                    positions[abi_count] = length + i * 0.001;
                    types[abi_count++] = vala_abi_type(length_type);
                }
            positions[abi_count] = position;
            const VParam *parameter = &params[fn->count - 1];
            if (external && !native_virtual && mode == V_IN && vala_is_struct(p, type) &&
                p->unit->records[type.base - TY_STRUCT_BASE].simple_type)
                value_records[abi_count] = type.base - TY_STRUCT_BASE + 1;
            types[abi_count++] = vala_abi_type(external && vala_native_bool_reference(parameter) ? VP(TY_I32) : type);
            if (!length_first)
                for (unsigned i = 0; i < lengths; i++) {
                    positions[abi_count] = length + i * 0.001;
                    types[abi_count++] = vala_abi_type(length_type);
                }
            if (delegate_target || native_delegate_ref) {
                CType target_type = vala_abi_type(VP(TY_VOID));
                target_type.ptr_depth += native_delegate_ref;
                double target_pos = param_attr.delegate_target_pos_set
                    ? param_attr.delegate_target_pos : position + 0.1;
                positions[abi_count] = target_pos;
                types[abi_count++] = target_type;
                if (scope == V_CALLBACK_NOTIFIED) {
                    positions[abi_count] = param_attr.destroy_notify_pos_set
                        ? param_attr.destroy_notify_pos : target_pos + 0.01;
                    types[abi_count++] = target_type;
                }
            }
        } while (vala_take(p, ','));
        vala_expect(p, ')', "')'");
    }
    /* Specializing a delegate can add its own parameters during type parsing. */
    fn->params = (uint32_t)p->unit->param_count;
    if (fn->count) {
        VUnit *u = p->unit;
        u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + fn->count);
        memcpy(u->params + u->param_count, params, fn->count * sizeof(*params));
        u->param_count += fn->count;
    }
    if (is_local && vala_kind(p) != '{')
        cf_die(vala_line(p), "Vala: expected '{' after local function parameters");
    declare_throws(p, mods, fallback, &fn->errors, &fn->error_count);
    if (fn->error_count && cf_str_eq(name, CF_STR_LIT("~")))
        cf_die(vala_line(p), "Vala: destructors cannot declare thrown errors");
    fn->requires = skip_contracts(p, CF_STR_LIT("requires"));
    fn->ensures = skip_contracts(p, CF_STR_LIT("ensures"));
    if (fn->requires || fn->ensures) {
        int line = p->unit->tokens[fn->requires ? fn->requires : fn->ensures].line;
        if (fn->ensures && !ctor && !vala_types_equal(result, VT(TY_VOID))) {
            for (uint8_t i = 0; i < fn->count; i++)
                if (cf_str_eq(p->unit->params[fn->params + i].name, CF_STR_LIT("result")))
                    cf_die(line, "Vala: parameter 'result' conflicts with the postcondition result");
        }
    }
    if (fn->async && (ctor || (!external && (fn->requires || fn->ensures)) || p->specialization ||
                      (fn->receiver && record->enum_kind)))
        cf_die(vala_line(p), "Vala: unsupported async declaration modifier or contract");
    if (fn->receiver && fn->receiver_last) {
        positions[abi_count] = -1;
        types[abi_count++] = vala_abi_type(receiver_type);
    }
    if (!native_array_terminated && !native_array_size) {
        if (abi_count + result.array > MAX_CALL_ARGS)
            cf_die(vala_line(p), "Vala: too many function parameters");
        double length = attr.length_pos_set ? attr.length_pos : -0.1;
        for (unsigned i = 0; i < result.array; i++) {
            positions[abi_count] = length + i * 0.001;
            types[abi_count++] = vala_abi_type(VP(native_array_length ? native_array_length : TY_I32));
        }
    }
    if (external && record_result) {
        if (abi_count == MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many function parameters");
        positions[abi_count] = -3;
        if (p->unit->records[result.base - TY_STRUCT_BASE].simple_type) {
            value_result = abi_count;
            value_records[abi_count] = result.base - TY_STRUCT_BASE + 1;
        }
        types[abi_count++] = vala_abi_type(VP(TY_VOID));
    } else if (external && delegate_result) {
        if (abi_count + 1 + !result.unowned > MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many function parameters");
        CType output = {.base = TY_VOID, .ptr_depth = 2};
        double target_pos = attr.delegate_target_pos_set ? attr.delegate_target_pos : -3;
        positions[abi_count] = target_pos;
        types[abi_count++] = output;
        if (!result.unowned) {
            positions[abi_count] = attr.destroy_notify_pos_set ? attr.destroy_notify_pos : target_pos + 0.01;
            types[abi_count++] = output;
        }
    }
    if (fn->error_count) {
        if (abi_count == MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many function parameters");
        positions[abi_count] = attr.error_pos_set ? attr.error_pos : -0.01;
        types[abi_count++] = (CType){.base = TY_VOID, .ptr_depth = 2};
    }
    if (external) {
        char cname[CF_IDENT_SIZE], inferred_prefix[CF_IDENT_SIZE];
        CfStr prefix = attr.cname.len ? (CfStr){0} : native_function_prefix(p, record, inferred_prefix);
        if (!attr.cname.len && prefix.len) {
            const char *part = ctor ? name.len ? "new_" : "new" : "";
            int n = snprintf(cname, sizeof(cname), "%.*s%s%.*s",
                             CF_STR_FMT(prefix), part, CF_STR_FMT(name));
            if (n < 0 || (size_t)n >= sizeof(cname)) cf_die(vala_line(p), "Vala: external name too long");
            attr.cname = cf_str(cname, (size_t)n);
        } else if (!attr.cname.len && !prefix.ptr && !record && p->binding_source && p->space.len) {
            vala_api_symbol(p, fn, NULL, name, cname);
            attr.cname = cf_str_cstr(cname);
        } else if (!attr.cname.len) {
            attr.cname = name;
        }
        char symbol[CF_IDENT_SIZE];
        vala_symbol(p, symbol, attr.cname);
        VType abi_result = record_result ? VT(TY_VOID) : fn->modifies_receiver ? VP(TY_VOID) : result;
        if (fn->async) vala_define_async(p, fn, types, positions, abi_count, symbol, attr.finish_name);
        else {
            vala_native_parameter_order(fn, types, positions, abi_count);
            if (vala_native_virtual_result_bridge(p, fn)) {
                fn->native_result_params = cf_reserve_param_types(abi_count);
                memcpy(g_cf.param_types + fn->native_result_params, types, abi_count * sizeof(*types));
            }
            CfStr header = attr.c_header.len ? attr.c_header : p->native_header;
            bool record_bridge = value_result != UINT8_MAX;
            for (uint8_t i = 0; i < abi_count; i++) record_bridge |= value_records[i] != 0;
            if (attr.no_wrapper) fn->core = V_NONE;
            else if (vala_cli.c_header_count && (!p->binding_source || record_bridge))
                fn->core = vala_header_extern(p, fn, symbol, header, vala_abi_type(abi_result), types,
                                              value_records, value_result);
            else fn->core = vala_extern(p, symbol, vala_abi_type(abi_result), types, abi_count, fn->variadic);
        }
        fn->body = fn->body_end = p->pos;
        vala_expect(p, ';', "';' after extern declaration");
        return;
    }
    if (g_cf.core_count == MAX_CORES) cf_die(vala_line(p), "Vala: too many functions");
    fn->core = (uint16_t)g_cf.core_count++;
    fn->entry = !is_local && !ctor && !fn->receiver && cf_str_eq(name, CF_STR_LIT("main"));
    if (fn->entry) {
        if (fn->variadic) cf_die(vala_line(p), "Vala: main cannot be variadic");
        if (fn->error_count) cf_die(vala_line(p), "Vala: main cannot throw errors");
        if (mods & MOD_INLINE) cf_die(vala_line(p), "Vala: main cannot be inline");
        if (g_cf.main_core_id >= 0) cf_die(vala_line(p), "Vala: multiple entry points");
        if (!vala_types_equal(result, VT(TY_VOID)) && !vala_types_equal(result, VT(TY_I32)))
            cf_die(vala_line(p), "Vala: main must return void or int");
        if (fn->count) {
            VType args = {.base = V_STRING, .array = true};
            const VParam *param = &p->unit->params[fn->params];
            if (fn->count != 1 || !vala_types_equal(param->type, args) || param->owned_array)
                cf_die(vala_line(p), "Vala: main takes no parameters or string[] args");
            /* Native entry points use argc, argv. Other Vala arrays use pointer, length. */
            CType swap = types[0];
            types[0] = types[1];
            types[1] = swap;
        }
        g_cf.main_core_id = fn->core;
    }
    IPCore *core = &g_cf.cores[fn->core];
    cf_reset_core(core);
    set_core_name(p, core, fn);
    if (attr.cname.len && !fn->entry) vala_symbol(p, core->name, attr.cname);
    core->is_defined = !fn->abstract;
    core->is_variadic = fn->variadic;
    core->is_static = !fn->entry && ((record && !attr.cname.len) || fn->private);
    core->inline_hint = (mods & MOD_INLINE) != 0;
    core->ret_type = vala_abi_type(fn->entry ? VT(TY_I32) : vala_is_struct(p, result) ? VT(TY_VOID) : result);
    core->num_params = abi_count;
    core->param_offset = cf_reserve_param_types(abi_count);
    if (abi_count) memcpy(g_cf.param_types + core->param_offset, types, abi_count * sizeof(*types));
    if (fn->async) {
        if (fn->entry) {
            fn->core = vala_native_core(p, "async_main", 0);
            if (fn->count) {
                /* The native entry uses argc, argv. The async method uses argv, length. */
                CType swap = types[0];
                types[0] = types[1];
                types[1] = swap;
            }
        }
        vala_define_async(p, fn, types, NULL, abi_count, g_cf.cores[fn->core].name, attr.finish_name);
    }
    if (fn->abstract) {
        vala_expect(p, ';', "';' after abstract method");
        return;
    }
    fn->body = p->pos;
    skip_block(p);
    fn->body_end = p->pos;
}

static void declare_constant(VParser *p, uint16_t mods, VAttributes attr) {
    VType type = vala_type(p, true);
    bool text = vala_types_equal(type, VT(V_STRING));
    bool native_integer = attr.c_header.len && attr.cname.len && !type.stars && !type.array &&
                          (type.base == TY_BOOL || (vala_is_numeric(type) && !vala_flags(type)));
    bool native = p->binding_source &&
                  (text || native_integer || cf_str_eq(p->space, CF_STR_LIT("Posix")));
    if (!native && ((mods & MOD_EXTERN) || attr.cname.len))
        cf_die(vala_line(p), "Vala: external constants are unsupported");
    CfStr header = attr.c_header.len ? attr.c_header : p->native_header;
    CfStr name = vala_name(p);
    if (vala_find_constant(p, p->space, p->record, name))
        cf_die(vala_line(p), "Vala: duplicate constant '%.*s'", CF_STR_FMT(name));
    uint32_t initializer = 0;
    if (vala_take(p, '=')) {
        initializer = p->pos;
        skip_initializer(p, ';');
    } else if (!native || !header.len) {
        cf_die(vala_line(p), "Vala: expected '=' in constant declaration");
    } else if (!text && !vala_types_equal(type, VT(TY_BOOL)) && (!vala_is_numeric(type) || vala_flags(type))) {
        cf_die(vala_line(p), "Vala: native constants require a string or integer type");
    }
    vala_expect(p, ';', "';' after constant declaration");
    VUnit *u = p->unit;
    u->constants = vala_grow(u->constants, &u->constant_capacity, sizeof(*u->constants),
                             u->constant_count + 1);
    u->constants[u->constant_count++] = (VConstantDecl){
        .name = name, .space = p->space, .record = p->record, .initializer = initializer,
        .c_name = attr.cname.len ? attr.cname : name,
        .native_header = initializer ? (CfStr){0} : header,
        .value.type = type, .private = p->record != V_NO_RECORD && !(mods & (MOD_PUBLIC | MOD_INTERNAL | MOD_PROTECTED)),
        .protected = (mods & MOD_PROTECTED) != 0,
    };
}

static uint16_t define_accessor(VParser *p, VField *field, uint16_t mods, uint16_t access,
                               bool setter, bool automatic, bool owned) {
    VUnit *u = p->unit;
    if (u->function_count == V_MAX_FUNCTIONS) cf_die(vala_line(p), "Vala: too many functions");
    bool receiver = !field->static_member;
    VType type = field->type;
    uint16_t core = vala_native_core(p, setter ? "property_set" : "property_get", receiver + setter + type.array);
    uint16_t id = u->function_count++;
    bool abstract = (mods & MOD_ABSTRACT) != 0;
    VType result = setter ? VT(TY_VOID) : type;
    if (owned && !setter)
        result.unowned = false;
    else if (!owned && (result.array || vala_is_class(p, result) || vala_owns_string(result)))
        result.unowned = true;
    u->functions[id] = (VFunction){
        .name = field->name,
        .record = p->record, .receiver = receiver, .space = p->space, .core = core,
        .result = result, .body = p->pos,
        .params = (uint32_t)u->param_count, .count = setter,
        .property_accessor = true, .setter = setter, .automatic_accessor = automatic && !abstract,
        .class_method = field->class_member,
        .public_api = (mods & MOD_PUBLIC) && (!access || (access & MOD_PUBLIC)),
        .accessor_field = (uint32_t)u->field_count, .abstract = abstract,
        .virtual_decl = (mods & (MOD_VIRTUAL | MOD_ABSTRACT)) != 0, .override = (mods & MOD_OVERRIDE) != 0,
        .private = access ? (access & MOD_PRIVATE) != 0 : field->private,
        .protected = access ? (access & MOD_PROTECTED) != 0 : field->protected,
    };
    if (setter) {
        u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 1);
        u->params[u->param_count++] = (VParam){
            .name = CF_STR_LIT("value"), .type = type, .owned_array = owned && type.array,
        };
        g_cf.param_types[g_cf.cores[core].param_offset + receiver] = vala_abi_type(type);
    }
    for (unsigned i = 0; i < type.array; i++)
        g_cf.param_types[g_cf.cores[core].param_offset + receiver + setter + i] =
            vala_abi_type(setter ? VT(TY_I32) : VP(TY_I32));
    g_cf.cores[core].ret_type = vala_abi_type(u->functions[id].result);
    g_cf.cores[core].is_defined = !abstract;
    if (!automatic) {
        skip_block(p);
        u->functions[id].body_end = p->pos;
    }
    return id + 1;
}

static uint16_t native_property_accessor(VParser *p, const VRecord *record, const VField *field,
                                         VAttributes attr, bool setter, bool owned, bool generic) {
    VUnit *u = p->unit;
    if (u->function_count == V_MAX_FUNCTIONS) cf_die(vala_line(p), "Vala: too many functions");
    VType result = setter ? VT(TY_VOID) : field->type;
    char symbol[CF_IDENT_SIZE];
    if (attr.cname.len) {
        vala_symbol(p, symbol, attr.cname);
    } else {
        int n = snprintf(symbol, sizeof(symbol), "%.*s%s_%.*s",
                         CF_STR_FMT(record->cprefix), setter ? "set" : "get", CF_STR_FMT(field->name));
        if (n < 0 || (size_t)n >= sizeof(symbol))
            cf_die(vala_line(p), "Vala: external property accessor name too long");
    }
    CType arguments[] = {vala_abi_type(VP(TY_VOID)), vala_abi_type(field->type)};
    uint8_t count = 1 + setter;
    /* The conventional method may have an extra ABI argument, such as a text length. */
    generic |= attr.no_accessor_method || (record->gobject && !attr.cname.len &&
        !vala_native_signature_matches(symbol, vala_abi_type(result), arguments, count));
    if (!setter && owned)
        result.unowned = false;
    else if (!setter && !generic &&
        (vala_is_class(p, result) || vala_owns_string(result) || result.boxed_value))
        result.unowned = true;
    uint16_t id = u->function_count++;
    u->functions[id] = (VFunction){
        .name = field->name, .record = p->record, .space = p->space, .receiver = true,
        .core = generic ? V_NONE : (uint16_t)vala_extern(p, symbol, vala_abi_type(result), arguments, count, false),
        .params = (uint32_t)u->param_count, .count = setter, .result = result,
        .property_accessor = true, .setter = setter, .external = true, .native_generic_property = generic,
        .abi_count = count, .abi_order = {0, 1}, .native_owned_string = owned && vala_owns_string(result),
        .private = field->private, .protected = field->protected,
    };
    if (setter) {
        u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 1);
        u->params[u->param_count++] = (VParam){.type = field->type, .owned_value = owned};
    }
    return id + 1;
}

static void define_native_property(VParser *p, const VRecord *record, VField *field, bool generic) {
    if (field->static_member || field->type.array || vala_is_struct(p, field->type) ||
        vala_is_delegate(field->type))
        cf_die(vala_line(p), "Vala: unsupported external property type or storage");
    field->property = true;
    field->storage = false;
    while (!vala_take(p, '}')) {
        VAttributes attr = vala_attributes(p);
        modifiers(p);
        bool owned = vala_take_word(p, CF_STR_LIT("owned"));
        bool setter = vala_take_word(p, CF_STR_LIT("set"));
        bool construct = vala_take_word(p, CF_STR_LIT("construct"));
        if (!setter && !construct && !vala_take_word(p, CF_STR_LIT("get")))
            cf_die(vala_line(p), "Vala: expected an external property accessor");
        vala_expect(p, ';', "';' after external property accessor");
        if (construct && !setter) continue;
        uint16_t *accessor = setter ? &field->setter : &field->getter;
        if (*accessor) cf_die(vala_line(p), "Vala: duplicate external property accessor");
        *accessor = native_property_accessor(p, record, field, attr, setter, owned, generic);
    }
    field->readable = field->getter != 0;
    field->writable = field->setter != 0;
}

static void define_property(VParser *p, VRecord *record, VField *field, uint16_t mods) {
    if (vala_is_struct(p, field->type) || vala_is_delegate(field->type))
        cf_die(vala_line(p), "Vala: property requires a scalar or class type");
    field->property = true;
    bool automatic = false, custom = false, abstract = (mods & MOD_ABSTRACT) != 0;
    uint8_t dispatch = mods & (MOD_VIRTUAL | MOD_ABSTRACT | MOD_OVERRIDE);
    if (dispatch && ((dispatch & (dispatch - 1)) || record->compact || field->private || field->static_member))
        cf_die(vala_line(p), "Vala: invalid modifier for a virtual property");
    if (abstract && !record->interface && !record->abstract)
        cf_die(vala_line(p), "Vala: an abstract property requires an abstract class");
    while (!vala_take(p, '}')) {
        if (vala_take_word(p, CF_STR_LIT("default"))) {
            if (field->initializer) cf_die(vala_line(p), "Vala: duplicate property default");
            vala_expect(p, '=', "'=' in property default");
            field->initializer = p->pos;
            skip_initializer(p, ';');
            field->initializer_end = p->pos;
            vala_expect(p, ';', "';' after property default");
            continue;
        }
        uint16_t access = modifiers(p);
        if (access & ~MOD_ACCESS) cf_die(vala_line(p), "Vala: invalid modifier for a property accessor");
        if (dispatch && (access & MOD_PRIVATE))
            cf_die(vala_line(p), "Vala: a virtual property cannot have a private accessor");
        bool owned = vala_take_word(p, CF_STR_LIT("owned"));
        bool setter = vala_take_word(p, CF_STR_LIT("set"));
        bool construction = vala_take_word(p, CF_STR_LIT("construct"));
        if (construction) {
            if (field->static_member || field->class_member || record->interface ||
                abstract || field->construct || field->construct_only)
                cf_die(vala_line(p), "Vala: invalid construct property");
            field->construct = setter;
            field->construct_only = !setter;
            setter = true;
        }
        if (!setter && !vala_take_word(p, CF_STR_LIT("get")))
            cf_die(vala_line(p), "Vala: expected a property accessor");
        VType owning_type = field->type;
        owning_type.unowned = false;
        if (owned && ((setter && (!field->type.array || field->type.unowned)) ||
                      (!field->type.array && !vala_owns_storage(p, owning_type))))
            cf_die(vala_line(p), "Vala: invalid ownership for this property accessor");
        bool *seen = setter ? &field->writable : &field->readable;
        if (*seen) cf_die(vala_line(p), "Vala: duplicate property accessor");
        *seen = true;
        bool declaration = vala_take(p, ';');
        if (abstract && !declaration) cf_die(vala_line(p), "Vala: an abstract accessor cannot have a body");
        if (record->interface && declaration && !abstract)
            cf_die(vala_line(p), "Vala: an interface property cannot have automatic storage");
        automatic |= declaration;
        custom |= !declaration;
        uint16_t id = define_accessor(p, field, mods, access, setter, declaration, owned);
        if (setter) field->setter = id;
        else field->getter = id;
    }
    if (!field->readable && !field->writable)
        cf_die(vala_line(p), "Vala: property requires an accessor");
    if ((automatic && custom) || (field->initializer && (!automatic || abstract)))
        cf_die(vala_line(p), "Vala: cannot combine automatic and custom property accessors");
    field->storage = automatic && !abstract;
}

static void declare_member(VParser *p, VRecord *record, VAttributes attr, uint16_t mods) {
    bool class_member = (mods & MOD_CLASS) != 0;
    if (class_member && (!record->is_class || record->interface || record->compact || record->foreign ||
                         (mods & ~(MOD_ACCESS | MOD_CLASS | MOD_NEW)) || vala_posix_profile()))
        cf_die(vala_line(p), "Vala: invalid class member declaration");
    if (vala_take_word(p, CF_STR_LIT("signal"))) {
        if (!record->is_class || record->compact || (mods & ~(MOD_ACCESS | MOD_VIRTUAL)))
            cf_die(vala_line(p), "Vala: invalid modifier or owner for signal");
        VType result = vala_type(p, true);
        if (result.array || result.boxed_value || result.unowned || result.base == V_VA_LIST ||
            vala_is_struct(p, result) || vala_is_delegate(result))
            cf_die(vala_line(p), "Vala: unsupported signal result");
        VNativeSignal signal = {
            .name = vala_name(p), .record = p->record, .result = result,
            .params = (uint32_t)p->unit->param_count, .external = p->binding_source,
            .private = !p->binding_source && !(mods & (MOD_PUBLIC | MOD_PROTECTED | MOD_INTERNAL)),
            .protected = (mods & MOD_PROTECTED) != 0,
            .flags = (attr.signal_run ? attr.signal_run : V_SIGNAL_LAST) |
                     (attr.signal_detailed ? V_SIGNAL_DETAILED : 0) |
                     (attr.signal_action ? V_SIGNAL_ACTION : 0) |
                     (attr.signal_no_recurse ? V_SIGNAL_NO_RECURSE : 0) |
                     (attr.signal_no_hooks ? V_SIGNAL_NO_HOOKS : 0),
        };
        /* The stock GObject VAPI leaves GLib.Object.notify's detail flag implicit. */
        if (signal.external && cf_str_eq(record->space, CF_STR_LIT("GLib")) &&
            cf_str_eq(record->name, CF_STR_LIT("Object")) && cf_str_eq(signal.name, CF_STR_LIT("notify")))
            signal.flags |= V_SIGNAL_DETAILED;
        bool returns = !vala_types_equal(result, VT(TY_VOID));
        uint8_t abi_count = 0;
        vala_expect(p, '(', "'(' after signal");
        if (!vala_take(p, ')')) {
            do {
                VAttributes parameter = vala_attributes(p);
                VType type = parse_parameter_type(p);
                CfStr name = vala_name(p);
                abi_count += 1 + type.array;
                if (parameter.length_pos_set &&
                    (parameter.length_pos <= signal.count + 1.0 || parameter.length_pos >= signal.count + 2.0))
                    cf_die(vala_line(p), "Vala: a signal array length must immediately follow the array");
                if (abi_count > MAX_CALL_ARGS - 2 - returns || type.array > 1 ||
                    type.boxed_value || type.base == V_VA_LIST || vala_is_struct(p, type) ||
                    vala_is_delegate(type) || vala_types_equal(type, VT(TY_VOID)))
                    cf_die(vala_line(p), "Vala: unsupported signal parameter");
                VUnit *u = p->unit;
                u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 1);
                u->params[u->param_count++] = (VParam){.name = name, .type = type};
                signal.count++;
            } while (vala_take(p, ','));
            vala_expect(p, ')', "')' after signal parameters");
        }
        VUnit *u = p->unit;
        if (!vala_take(p, ';')) {
            if (signal.external || (signal.private && (mods & MOD_VIRTUAL)))
                cf_die(vala_line(p), "Vala: invalid signal default handler");
            if (u->function_count == V_MAX_FUNCTIONS || local_function(p, p->record, p->space, signal.name, false))
                cf_die(vala_line(p), "Vala: cannot declare signal default handler '%.*s'", CF_STR_FMT(signal.name));
            uint16_t handler = vala_native_core(p, "signal_handler", abi_count + 1);
            vala_signal_signature(u, signal, &g_cf.cores[handler]);
            signal.handler = u->function_count + 1;
            VFunction *fn = &u->functions[u->function_count++];
            *fn = (VFunction){.name = signal.name, .space = p->space, .record = p->record,
                              .result = result, .params = signal.params, .count = signal.count,
                              .core = handler, .receiver = true, .private = signal.private,
                              .protected = signal.protected, .virtual_decl = (mods & MOD_VIRTUAL) != 0,
                              .body = p->pos};
            skip_block(p);
            fn->body_end = p->pos;
        }
        if (signal.external && (mods & MOD_VIRTUAL) &&
            !local_function(p, p->record, p->space, signal.name, false)) {
            if (u->function_count == V_MAX_FUNCTIONS) cf_die(vala_line(p), "Vala: too many functions");
            /* An imported signal can expose a class closure slot without a C wrapper. */
            u->functions[u->function_count++] = (VFunction){
                .name = signal.name, .space = p->space, .record = p->record,
                .result = result, .params = signal.params, .count = signal.count,
                .core = V_NONE, .receiver = true, .external = true, .native_virtual = true,
                .native_member = signal.name, .native_header = attr.c_header,
            };
        }
        for (size_t i = 0; i < u->native_signal_count; i++)
            if (u->native_signals[i].record == signal.record && cf_str_eq(u->native_signals[i].name, signal.name))
                cf_die(vala_line(p), "Vala: duplicate signal '%.*s'", CF_STR_FMT(signal.name));
        u->native_signals = vala_grow(u->native_signals, &u->native_signal_capacity,
                                     sizeof(*u->native_signals), u->native_signal_count + 1);
        u->native_signals[u->native_signal_count++] = signal;
        return;
    }
    if (vala_at_word(p, CF_STR_LIT("construct")) && p->unit->tokens[p->pos + 1].kind == '{') {
        p->pos++;
        bool is_static = mods == MOD_STATIC;
        uint16_t *block = class_member ? &record->class_construct_block :
                          is_static ? &record->static_construct_block : &record->construct_block;
        if (!record->is_class || record->interface || record->foreign ||
            (mods && mods != MOD_CLASS && !is_static) || *block ||
            (is_static && record->compact))
            cf_die(vala_line(p), "Vala: invalid construction block");
        if (p->unit->function_count == V_MAX_FUNCTIONS) cf_die(vala_line(p), "Vala: too many functions");
        uint16_t core = vala_native_core(p, "construct_block", !is_static);
        *block = p->unit->function_count + 1;
        p->unit->functions[p->unit->function_count++] = (VFunction){
            .name = class_member ? CF_STR_LIT("<class construct>") : CF_STR_LIT("<construct>"),
            .space = p->space, .record = p->record, .core = core, .receiver = !is_static,
            .class_block = class_member, .result = VT(TY_VOID), .body = p->pos,
        };
        skip_block(p);
        p->unit->functions[*block - 1].body_end = p->pos;
        return;
    }
    if (vala_take(p, '~')) {
        CfStr name = vala_name(p);
        if (!record->is_class || record->interface || record->foreign || !cf_str_eq(name, record->name) ||
            mods || record->destructor)
            cf_die(vala_line(p), "Vala: invalid destructor");
        if (vala_kind(p) != '(' || p->unit->tokens[p->pos + 1].kind != ')')
            cf_die(vala_line(p), "Vala: a destructor takes no parameters");
        record->destructor = p->unit->function_count + 1;
        define_function(p, CF_STR_LIT("~"), VT(TY_VOID), MOD_PRIVATE, false, attr, 0);
        return;
    }
    if (vala_take_word(p, CF_STR_LIT("const"))) {
        if (class_member) cf_die(vala_line(p), "Vala: class members must be fields");
        declare_constant(p, mods, (VAttributes){0});
        return;
    }
    if (vala_word(vala_peek(p), record->name)) {
        uint32_t save = p->pos++;
        if (vala_kind(p) == '(' || vala_kind(p) == '.') {
            if (class_member) cf_die(vala_line(p), "Vala: class members must be fields");
            if (record->interface) cf_die(vala_line(p), "Vala: an interface cannot have constructors");
            CfStr name = vala_take(p, '.') ? vala_name(p) : (CfStr){0};
            define_function(p, name, VT(TY_VOID), mods, true, attr, 0);
            return;
        }
        p->pos = save;
    }
    VType type = vala_type(p, true);
    CfStr name = vala_name(p);
    uint16_t implemented_interface = 0;
    if (vala_take(p, '.')) {
        char qualified[CF_IDENT_SIZE];
        size_t length = 0;
        CfStr scope = {0};
        while (p->unit->tokens[p->pos + 1].kind == '.') {
            if (length + name.len + 1 >= sizeof(qualified))
                cf_die(vala_line(p), "Vala: qualified interface name is too long");
            if (length) qualified[length++] = '.';
            memcpy(qualified + length, name.ptr, name.len);
            length += name.len;
            name = vala_name(p);
            vala_expect(p, '.', "'.' in qualified interface implementation");
        }
        if (length) scope = cf_str(qualified, length);
        int iface = vala_find_record(p, scope, name);
        if (!record->is_class || record->interface || (mods & (MOD_STATIC | MOD_CLASS | MOD_PRIVATE | MOD_PROTECTED)) ||
            iface < 0 || !p->unit->records[iface].interface)
            cf_die(vala_line(p), "Vala: expected an interface qualifying an instance method");
        implemented_interface = (uint16_t)iface + 1;
        name = vala_name(p);
    }
    if (vala_kind(p) == '(') {
        define_function(p, name, type, mods, false, attr, implemented_interface);
        return;
    }
    if (implemented_interface || (mods & (MOD_INLINE | MOD_ASYNC))) cf_die(vala_line(p), "Vala: expected a method");
    if (type.base == V_VA_LIST)
        cf_die(vala_line(p), "Vala: va_list cannot be stored in a field or property");
    bool is_static = (mods & MOD_STATIC) != 0;
    if (type.base == V_TYPE_PARAMETER && (is_static || class_member))
        cf_die(vala_line(p), "Vala: a type-parameter field requires instance storage");
    bool native_property = p->binding_source && record->foreign && vala_kind(p) == '{';
    if ((record->foreign && !native_property) || (mods & MOD_EXTERN) || vala_types_equal(type, VT(TY_VOID)) ||
        (is_static && !record->is_class))
        cf_die(vala_line(p), "Vala: unsupported field type or storage");
    if (record->compact && !record->opaque && !is_static && !(mods & (MOD_PUBLIC | MOD_INTERNAL)))
        cf_die(vala_line(p), "Vala: private compact fields require [Compact (opaque = true)]");
    check_type_access(p, type, mods, V_ACCESS_PRIVATE, p->record, "member");
    if (local_field(p, p->record, name)) cf_die(vala_line(p), "Vala: duplicate field '%.*s'", CF_STR_FMT(name));
    VField field = {.name = name, .type = type, .record = p->record,
                    .private = (mods & MOD_PRIVATE) ||
                        (record->is_class && !(mods & (MOD_PUBLIC | MOD_PROTECTED | MOD_INTERNAL))),
                    .protected = (mods & MOD_PROTECTED) != 0,
                    .storage = true, .static_member = is_static, .class_member = class_member};
    if (vala_take(p, '{')) {
        if (!record->is_class) cf_die(vala_line(p), "Vala: a property requires a class");
        if (native_property) define_native_property(p, record, &field, attr.no_accessor_method);
        else define_property(p, record, &field, mods);
        field.no_notify = attr.no_notify;
    } else {
        if ((record->interface && !is_static) || (mods & (MOD_ABSTRACT | MOD_OVERRIDE | MOD_VIRTUAL)))
            cf_die(vala_line(p), "Vala: expected a property declaration");
        if (vala_take(p, '=')) {
            field.initializer = p->pos;
            skip_initializer(p, ';');
            field.initializer_end = p->pos;
        }
        vala_expect(p, ';', "';' after field declaration");
    }
    p->unit->fields = vala_grow(p->unit->fields, &p->unit->field_capacity,
                               sizeof(*p->unit->fields), p->unit->field_count + 1);
    p->unit->fields[p->unit->field_count++] = field;
    record->field_count++;
}

static void declare_delegate(VParser *p, bool predeclare, VAttributes attr, uint16_t mods) {
    if (predeclare) {
        while (vala_kind(p) != '(' && vala_kind(p) != ';' && vala_kind(p) != V_EOF && vala_kind(p) != '}')
            p->pos++;
        if (vala_kind(p) != '(' || p->unit->tokens[p->pos - 1].kind != V_ID)
            cf_die(vala_line(p), "Vala: expected a delegate declaration");
        CfStr name = p->unit->tokens[p->pos - 1].text;
        if (local_delegate(p, p->space, name) >= 0)
            cf_die(vala_line(p), "Vala: duplicate delegate '%.*s'", CF_STR_FMT(name));
        if (p->unit->delegate_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many delegate types");
        p->unit->delegates[p->unit->delegate_count++] =
            (VDelegate){.name = name, .space = p->space, .no_target = attr.no_target, .enclosing = p->record,
                        .scope = attr.scope, .c_name = attr.cname, .binding_source = p->binding_source,
                        .access = declared_access(mods, p->binding_source ? V_ACCESS_PUBLIC : V_ACCESS_INTERNAL)};
        skip_initializer(p, ';');
    } else {
        VType result = vala_type(p, true);
        CfStr name = vala_name(p);
        int id = local_delegate(p, p->space, name);
        VDelegate *delegate = &p->unit->delegates[id];
        if (result.array || result.base == V_VA_LIST || vala_is_struct(p, result) || vala_delegate_has_target(p, result))
            cf_die(vala_line(p), "Vala: delegate return type must be scalar or a reference");
        check_type_access(p, result, mods, delegate->access, p->record, "delegate return");
        delegate->result = result;
        delegate->params = (uint32_t)p->unit->param_count;
        vala_expect(p, '(', "'('");
        if (!vala_take(p, ')')) {
            do {
                enum VParamMode mode = vala_arg_mode(p);
                VType type = parse_parameter_type(p);
                check_type_access(p, type, mods, delegate->access, p->record, "delegate parameter");
                CfStr param = vala_name(p);
                bool native_value = p->binding_source && vala_is_struct(p, type) &&
                    p->unit->records[type.base - TY_STRUCT_BASE].native_gvalue;
                if (delegate->count == MAX_CALL_ARGS - !delegate->no_target ||
                    type.array || type.base == V_VA_LIST || (mode == V_IN && vala_is_struct(p, type) && !native_value) ||
                    vala_delegate_has_target(p, type) ||
                    vala_types_equal(type, VT(TY_VOID)))
                    cf_die(vala_line(p), "Vala: unsupported delegate parameter");
                if (mode != V_IN) type.stars++;
                p->unit->params = vala_grow(p->unit->params, &p->unit->param_capacity,
                                           sizeof(*p->unit->params), p->unit->param_count + 1);
                p->unit->params[p->unit->param_count++] = (VParam){.name = param, .type = type, .mode = mode};
                delegate->count++;
            } while (vala_take(p, ','));
            vala_expect(p, ')', "')'");
        }
        declare_throws(p, mods, delegate->access, &delegate->errors, &delegate->error_count);
        delegate->target_index = delegate->count;
        if (attr.instance_pos_set && attr.instance_pos >= 0 && attr.instance_pos < delegate->count)
            delegate->target_index = (uint8_t)attr.instance_pos;
        if (delegate->error_count && delegate->count + !delegate->no_target == MAX_CALL_ARGS)
            cf_die(vala_line(p), "Vala: too many delegate parameters");
    }
    vala_expect(p, ';', "';' after delegate");
}

static void declare_enum_members(VParser *p, const VRecord *record) {
    vala_expect(p, '{', "'{' after enum");
    VType type = record->error_type ? VT(TY_I32) :
        (VType){.base = TY_STRUCT_BASE + p->record, .enum_kind = record->enum_kind};
    int64_t next = 0;
    unsigned flag = 0;
    while (vala_kind(p) != '}' && vala_kind(p) != ';') {
        VAttributes attr = vala_attributes(p);
        CfStr name = vala_name(p);
        if (vala_find_constant(p, p->space, p->record, name))
            cf_die(vala_line(p), "Vala: duplicate enum member '%.*s'", CF_STR_FMT(name));
        int64_t bits = 0;
        CfStr native_enum = {0};
        if (vala_take(p, '=')) {
            bits = vala_constant_expression(p, vala_enum_integer(type)).bits;
        } else if (p->binding_source && (!record->error_type || record->type_function)) {
            native_enum = attr.cname.len ? attr.cname : name;
        } else if (type.enum_kind == 2) {
            if (flag == 32) cf_die(vala_line(p), "Vala: too many implicit flag values");
            bits = UINT32_C(1) << flag++;
        } else {
            if (next > INT32_MAX) cf_die(vala_line(p), "Vala: enum value exceeds int range");
            bits = next;
        }
        next = bits + 1;
        VUnit *u = p->unit;
        u->constants = vala_grow(u->constants, &u->constant_capacity, sizeof(*u->constants),
                                 u->constant_count + 1);
        u->constants[u->constant_count++] = (VConstantDecl){
            .name = name, .space = p->space, .record = p->record, .native_enum = native_enum,
            .c_name = attr.cname,
            .value = {.type = type, .bits = bits},
        };
        if (!vala_take(p, ',')) break;
    }
    if (vala_take(p, ';')) {
        while (vala_kind(p) != '}') {
            if (p->binding_source) {
                skip_member(p);
                continue;
            }
            VAttributes attr = vala_attributes(p);
            uint16_t mods = modifiers(p);
            if (record->error_type && !(mods & MOD_STATIC))
                cf_die(vala_line(p), "Vala: error domains only support static methods");
            VType result = vala_type(p, true);
            CfStr name = vala_name(p);
            define_function(p, name, result, mods, false, attr, 0);
        }
    }
    vala_expect(p, '}', "'}' after enumerators");
}

static CfStr intern_namespace(VParser *p, CfStr path) {
    VUnit *u = p->unit;
    for (uint16_t i = 0; i < u->namespace_count; i++) {
        CfStr known = cf_str_cstr(u->namespaces[i]);
        if (cf_str_eq(path, known)) return known;
    }
    if (u->namespace_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many namespaces");
    return cf_str_terminate(u->namespaces[u->namespace_count++], path);
}

static CfStr namespace_path(VParser *p, CfStr prefix) {
    char text[CF_IDENT_SIZE];
    size_t length = prefix.len;
    if (length) memcpy(text, prefix.ptr, length);
    do {
        CfStr part = vala_name(p);
        if (length + part.len + 2 > sizeof(text))
            cf_die(vala_line(p), "Vala: namespace name is too long");
        if (length) text[length++] = '.';
        memcpy(text + length, part.ptr, part.len);
        length += part.len;
    } while (vala_take(p, '.'));
    return intern_namespace(p, cf_str(text, length));
}

static uint8_t type_parameter_names(VParser *p, CfStr *params) {
    uint8_t count = 0;
    do {
        if (count == V_MAX_GENERIC_PARAMS)
            cf_die(vala_line(p), "Vala: too many generic parameters");
        CfStr param = vala_name(p);
        for (unsigned i = 0; i < count; i++)
            if (cf_str_eq(param, params[i])) cf_die(vala_line(p), "Vala: duplicate generic parameter");
        params[count++] = param;
    } while (vala_take(p, ','));
    vala_expect(p, '>', "'>' after generic parameters");
    return count;
}

static bool generic_declaration(VParser *p, uint16_t mods) {
    uint32_t start = p->pos;
    const VToken *tokens = p->unit->tokens;
    for (uint32_t i = start + 1; tokens[i - 1].kind != V_EOF; i++) {
        int kind = tokens[i].kind;
        if (kind == '(' || kind == '{' || kind == ';' || kind == '}' || kind == V_EOF) return false;
        if (kind != '<' || tokens[i - 1].kind != V_ID) continue;
        uint32_t end = i + 1;
        while (tokens[end].kind == V_ID || tokens[end].kind == ',') end++;
        if (tokens[end].kind != '>' || tokens[end + 1].kind != '(') continue;
        VUnit *u = p->unit;
        if ((mods & MOD_EXTERN) || p->binding_source)
            cf_die(vala_line(p), "Vala: generic functions require a Vala definition");
        if (u->generic_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many generic functions");
        CfStr name = tokens[i - 1].text;
        for (uint16_t j = 0; j < u->generic_count; j++) {
            if (cf_str_eq(name, u->generics[j].name) && cf_str_eq(p->space, u->generics[j].space))
                cf_die(vala_line(p), "Vala: duplicate generic function '%.*s'", CF_STR_FMT(name));
        }
        VGeneric *generic = &u->generics[u->generic_count++];
        *generic = (VGeneric){.name = name, .space = p->space, .declaration = start, .modifiers = mods};
        p->pos = i + 1;
        generic->count = type_parameter_names(p, generic->params);
        while (vala_kind(p) != '{' && vala_kind(p) != V_EOF && vala_kind(p) != ';' && vala_kind(p) != '}')
            p->pos++;
        skip_block(p);
        return true;
    }
    return false;
}

VFunction *vala_specialize(VParser *p, CfStr space, CfStr name) {
    if (vala_kind(p) != '<') return NULL;
    VUnit *u = p->unit;
    int id = -1;
    size_t nearest = 0;
    for (uint16_t i = 0; i < u->generic_count; i++) {
        const VGeneric *candidate = &u->generics[i];
        if (!cf_str_eq(name, candidate->name) ||
            !(space.len ? cf_str_eq(space, candidate->space) : in_namespace(p, candidate->space)))
            continue;
        if (id < 0 || candidate->space.len >= nearest) {
            id = i;
            nearest = candidate->space.len;
        }
    }
    if (id < 0) return NULL;
    const VGeneric *generic = &u->generics[id];
    VSpecialization spec = {.generic = (uint16_t)id};
    vala_expect_type_open(p, "'<' before type arguments");
    for (uint8_t i = 0; i < generic->count; i++) {
        if (i) vala_expect(p, ',', "',' between type arguments");
        spec.arguments[i] = vala_type(p, true);
    }
    vala_type_close(p, "'>' after type arguments");
    for (size_t i = 0; i < u->specialization_count; i++) {
        const VSpecialization *existing = &u->specializations[i];
        if (existing->generic != id) continue;
        bool matches = true;
        for (uint8_t j = 0; j < generic->count; j++)
            matches &= vala_types_equal(spec.arguments[j], existing->arguments[j]) &&
                       spec.arguments[j].unowned == existing->arguments[j].unowned;
        if (matches) return &u->functions[existing->function];
    }
    spec.function = u->function_count;
    u->specializations = vala_grow(u->specializations, &u->specialization_capacity,
                                   sizeof(*u->specializations), u->specialization_count + 1);
    u->specializations[u->specialization_count++] = spec;
    uint32_t caller_pos = p->pos, caller_spec = p->specialization;
    uint16_t caller_record = p->record;
    CfStr caller_space = p->space;
    p->pos = generic->declaration;
    p->record = V_NO_RECORD;
    p->space = generic->space;
    p->specialization = (uint32_t)u->specialization_count;
    VType result = vala_type(p, true);
    vala_name(p);
    vala_expect(p, '<', "'<' after generic name");
    p->pos += generic->count * 2 - 1;
    vala_expect(p, '>', "'>' after generic parameters");
    char symbol[CF_IDENT_SIZE];
    snprintf(symbol, sizeof(symbol), "__cf_specialization_%u", spec.function);
    define_function(p, cf_str_cstr(symbol), result, generic->modifiers | MOD_PRIVATE, false, (VAttributes){0}, 0);
    VFunction *function = &u->functions[spec.function];
    function->specialization = p->specialization;
    function->name = generic->name;
    p->pos = caller_pos;
    p->record = caller_record;
    p->space = caller_space;
    p->specialization = caller_spec;
    return function;
}

static bool record_declaration(VParser *p, bool predeclare, VAttributes attr, uint16_t mods);

static bool record_keyword(VParser *p) {
    return vala_at_word(p, CF_STR_LIT("class")) || vala_at_word(p, CF_STR_LIT("struct")) ||
           vala_at_word(p, CF_STR_LIT("interface")) || vala_at_word(p, CF_STR_LIT("enum")) ||
           vala_at_word(p, CF_STR_LIT("errordomain"));
}

static CfStr member_namespace(VParser *p, VRecord *record) {
    if (!record->member_space.len) {
        char path[CF_IDENT_SIZE];
        size_t length = record->space.len + (record->space.len != 0) + record->name.len;
        if (length >= sizeof(path)) cf_die(vala_line(p), "Vala: nested type path is too long");
        size_t prefix = 0;
        if (record->space.len) {
            memcpy(path, record->space.ptr, record->space.len);
            prefix = record->space.len;
            path[prefix++] = '.';
        }
        memcpy(path + prefix, record->name.ptr, record->name.len);
        record->member_space = intern_namespace(p, cf_str(path, length));
    }
    return record->member_space;
}

static void skip_member(VParser *p) {
    unsigned parens = 0;
    for (;;) {
        int kind = vala_kind(p);
        if (kind == V_EOF || kind == '}') cf_die(vala_line(p), "Vala: expected a member declaration");
        if (kind == '(') parens++;
        if (kind == ')' && parens) parens--;
        if (kind == '{') {
            skip_block(p);
            if (!parens) return;
        } else if (kind == '=' && !parens) {
            p->pos++;
            skip_initializer(p, ';');
            vala_expect(p, ';', "';' after field declaration");
            return;
        } else if (kind == ';' && !parens) {
            p->pos++;
            return;
        } else {
            p->pos++;
        }
    }
}

static void record_members(VParser *p, VRecord *record, bool predeclare) {
    vala_expect(p, '{', "'{' after type declaration");
    vala_enter(p);
    while (vala_kind(p) != '}' && vala_kind(p) != V_EOF) {
        if (p->binding_source && p->unit->binding_skip[p->pos]) {
            p->pos = p->unit->binding_skip[p->pos];
            continue;
        }
        if (vala_take(p, ';')) continue;
        VAttributes attr = vala_attributes(p);
        uint16_t mods = modifiers(p);
        if (vala_at_word(p, CF_STR_LIT("class"))) {
            const VToken *next = &p->unit->tokens[p->pos + 1];
            if (next->kind == V_ID &&
                (vala_word(*next, CF_STR_LIT("construct")) ||
                 (next[1].kind != '{' && next[1].kind != ':' && next[1].kind != ';' && next[1].kind != '<'))) {
                p->pos++;
                uint16_t after = modifiers(p);
                if ((mods & after) || ((mods & MOD_ACCESS) && (after & MOD_ACCESS)))
                    cf_die(vala_line(p), "Vala: conflicting declaration modifiers");
                mods |= MOD_CLASS | after;
            }
        }
        if (record_keyword(p) || vala_at_word(p, CF_STR_LIT("delegate"))) {
            if (!record->is_class) cf_die(vala_line(p), "Vala: nested types require a class or interface");
            CfStr outer = p->space;
            p->space = member_namespace(p, record);
            if (vala_take_word(p, CF_STR_LIT("delegate"))) declare_delegate(p, predeclare, attr, mods);
            else record_declaration(p, predeclare, attr, mods);
            p->space = outer;
        } else if (predeclare) {
            skip_member(p);
        } else {
            declare_member(p, record, attr, mods);
        }
    }
    p->depth--;
    vala_expect(p, '}', "'}' after members");
}

static void skip_record_header(VParser *p) {
    if (vala_take(p, ':')) {
        while (vala_kind(p) != '{' && vala_kind(p) != V_EOF && vala_kind(p) != '}' && vala_kind(p) != ';')
            p->pos++;
    }
}

static void define_record_base(VParser *p, uint16_t id) {
    VRecord *record = &p->unit->records[id];
    uint16_t enclosing = p->record;
    p->record = id;
    record->first_interface = (uint32_t)p->unit->interface_count;
    if (vala_take(p, ':')) do {
        VType base = vala_type(p, true);
        if (record->native_c_layout && p->binding_source) {
            if (record->parent != V_NO_RECORD || !vala_is_struct(p, base) ||
                !p->unit->records[base.base - TY_STRUCT_BASE].native_c_layout)
                cf_die(vala_line(p), "Vala: a native struct alias requires one native struct base");
            record->parent = base.base - TY_STRUCT_BASE;
            continue;
        }
        if (!record->is_class || (record->foreign && !p->binding_source))
            cf_die(vala_line(p), "Vala: only source classes can inherit");
        if (!vala_is_class(p, base)) cf_die(vala_line(p), "Vala: a base class must be a class");
        uint16_t parent_id = base.base - TY_STRUCT_BASE;
        const VRecord *parent = &p->unit->records[parent_id];
        if (parent->type_param_count && !base.generic)
            cf_die(vala_line(p), "Vala: a generic base class requires type arguments");
        if (parent->type_param_count && parent->foreign && !p->binding_source)
            cf_die(vala_line(p), "Vala: inheriting an imported generic class is unsupported");
        check_type_access(p, base, 0, record->access, vala_enclosing_record(p, id), "base");
        if (parent->sealed && !p->binding_source) cf_die(vala_line(p), "Vala: cannot inherit a sealed class");
        if (parent->foreign && !parent->gobject && !p->binding_source)
            cf_die(vala_line(p), "Vala: this imported class cannot be inherited");
        if (p->binding_source && parent->compact && !record->compact && !record->gobject) {
            /* Some installed VAPIs mark only the root class compact. */
            record->compact = true;
            if (!record->ref_function.len) record->ref_function = parent->ref_function;
            if (!record->unref_function.len) record->unref_function = parent->unref_function;
            if (!record->dup_function.len) record->dup_function = parent->dup_function;
            if (!record->free_function.len) record->free_function = parent->free_function;
            if (!record->cprefix.len) vala_binding_record(p, record, (VAttributes){0});
        }
        if (parent->compact != record->compact)
            cf_die(vala_line(p), "Vala: compact classes can only inherit from compact classes");
        if (parent->interface) {
            if (parent->dbus_name.len)
                cf_die(vala_line(p), "Vala: implementing D-Bus interfaces is unsupported");
            for (uint16_t i = 0; i < record->interface_count; i++)
                if (p->unit->interfaces[record->first_interface + i].record == parent_id)
                    cf_die(vala_line(p), "Vala: duplicate interface '%.*s'", CF_STR_FMT(parent->name));
            p->unit->interfaces = vala_grow(p->unit->interfaces, &p->unit->interface_capacity,
                sizeof(*p->unit->interfaces), p->unit->interface_count + 1);
            p->unit->interfaces[p->unit->interface_count++] =
                (VInterface){.record = parent_id, .generic = base.generic};
            record->interface_count++;
        } else {
            if (record->parent != V_NO_RECORD)
                cf_die(vala_line(p), "Vala: a type can only have one base class");
            record->parent = parent_id;
            record->parent_type = base;
        }
    } while (vala_take(p, ','));
    record->members = p->pos;
    p->record = enclosing;
}

static void define_record(VParser *p, uint16_t id) {
    VRecord *record = &p->unit->records[id];
    uint16_t enclosing = p->record;
    p->record = id;
    p->pos = record->members;
    record->first_field = (uint32_t)p->unit->field_count;
    if (record->enum_kind || record->error_type) declare_enum_members(p, record);
    else record_members(p, record, false);
    p->record = enclosing;
}

static bool record_declaration(VParser *p, bool predeclare, VAttributes attr, uint16_t mods) {
    bool class_type = vala_take_word(p, CF_STR_LIT("class"));
    bool interface = !class_type && vala_take_word(p, CF_STR_LIT("interface"));
    bool enum_type = !class_type && !interface && vala_take_word(p, CF_STR_LIT("enum"));
    bool error_type = !class_type && !interface && !enum_type && vala_take_word(p, CF_STR_LIT("errordomain"));
    if (attr.flags && !enum_type) cf_die(vala_line(p), "Vala: Flags attribute requires an enum");
    if (!class_type && !interface && !enum_type && !error_type && !vala_take_word(p, CF_STR_LIT("struct"))) return false;
    CfStr name = vala_name(p);
    if (p->binding_source && !class_type && !interface && !enum_type && !error_type &&
        vala_builtin_type(name, p->space) == V_VA_LIST) {
        skip_record_header(p);
        skip_block(p);
        return true;
    }
    CfStr type_params[V_MAX_GENERIC_PARAMS];
    uint8_t type_param_count = 0;
    if (vala_take(p, '<')) {
        if ((!class_type && !interface) || attr.compact || (mods & MOD_EXTERN))
            cf_die(vala_line(p), "Vala: generic declarations require a GObject class or interface");
        type_param_count = type_parameter_names(p, type_params);
    }
    if (attr.generic_accessors && (!interface || !type_param_count))
        cf_die(vala_line(p), "Vala: GenericAccessors requires a generic interface");
    uint16_t enclosing = p->record;
    if (!predeclare) {
        if (enclosing != V_NO_RECORD) {
            /* Define nested types after the outer type's contiguous field list. */
            skip_record_header(p);
            skip_block(p);
        } else {
            int id = vala_find_record(p, p->space, name);
            if (id < 0) cf_die(vala_line(p), "Vala: missing type declaration");
            define_record(p, (uint16_t)id);
        }
        return true;
    }
    if (attr.dbus_name.len && !interface)
        cf_die(vala_line(p), "Vala: D-Bus proxy names require an interface");
    bool foreign = (mods & MOD_EXTERN) || (p->binding_source && (class_type || interface));
    if (foreign && !attr.compact && !p->binding_source)
        cf_die(vala_line(p), "Vala: external classes require [Compact]");
    if (attr.compact && !class_type) cf_die(vala_line(p), "Vala: Compact attribute requires a class");
    if ((mods & MOD_ABSTRACT) && !p->binding_source && (!class_type || attr.compact || foreign))
        cf_die(vala_line(p), "Vala: only non-compact source classes can be abstract");
    if ((mods & MOD_SEALED) && (!class_type || (mods & MOD_ABSTRACT)))
        cf_die(vala_line(p), "Vala: only concrete classes can be sealed");
    if (mods & MOD_STATIC) cf_die(vala_line(p), "Vala: mark class members static instead of the type");
    if (mods & (MOD_OVERRIDE | MOD_VIRTUAL | MOD_INLINE)) cf_die(vala_line(p), "Vala: invalid type modifier");
    for (uint16_t i = 0; i < p->unit->record_count; i++) {
        const VRecord *record = &p->unit->records[i];
        if (cf_str_eq(record->name, name) && cf_str_eq(record->space, p->space))
            cf_die(vala_line(p), "Vala: duplicate type '%.*s'", CF_STR_FMT(name));
    }
    if (p->unit->record_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many types");
    uint16_t id = p->unit->record_count++;
    VRecord *record = &p->unit->records[id];
    *record = (VRecord){.name = name, .space = p->space, .native_prefix = p->native_prefix,
        .binding_source = p->binding_source, .declaration = p->pos, .enclosing = (uint16_t)(enclosing + 1),
        .c_header = attr.c_header.len ? attr.c_header : p->native_header,
        .c_class = attr.c_class, .c_name = attr.cname, .c_namespace = p->native_namespace,
        .dbus_name = attr.dbus_name,
        .access = declared_access(mods, p->binding_source ? V_ACCESS_PUBLIC : V_ACCESS_INTERNAL),
        .is_class = class_type || interface, .compact = attr.compact, .opaque = attr.opaque,
        .interface = interface, .abstract = (mods & MOD_ABSTRACT) != 0, .sealed = (mods & MOD_SEALED) != 0,
        .foreign = foreign, .defined = foreign || enum_type || interface, .cprefix = attr.cprefix,
        .enum_kind = enum_type ? attr.flags ? 2 : 1 : 0,
        .enum_cprefix = attr.cprefix, .no_type_id = attr.no_type_id,
        .ref_function = attr.ref_function, .unref_function = attr.unref_function,
        .dup_function = attr.dup_function, .free_function = attr.free_function,
        .ref_function_void = attr.ref_function_void, .release_core = -1, .parent = V_NO_RECORD,
        .ref_sink_function = attr.ref_sink_function,
        .type_param_count = type_param_count, .generic_accessors = attr.generic_accessors, .simple_type = attr.simple_type,
    };
    memcpy(record->type_params, type_params, type_param_count * sizeof(*type_params));
    if (attr.lower_case_cprefix.len && !enum_type) record->cprefix = attr.lower_case_cprefix;
    if (error_type) vala_error_domain(p, record, attr);
    if (p->binding_source) {
        if (!record->is_class && !record->enum_kind && !record->error_type) {
            const char *native_name = vala_native_struct_name(p->space, name);
            record->native_c_layout = native_name ||
                (cf_str_eq(p->space, CF_STR_LIT("Posix")) && cf_str_eq(name, CF_STR_LIT("Stat")));
            if (native_name && !record->c_name.len) record->c_name = cf_str_cstr(native_name);
        }
        vala_binding_record(p, record, attr);
        if (!record->is_class && !record->enum_kind && !record->error_type &&
            cf_str_eq(p->space, CF_STR_LIT("GLib"))) {
            if (cf_str_eq(name, CF_STR_LIT("Value"))) vala_define_gvalue(p, record);
            if (cf_str_eq(name, CF_STR_LIT("WeakRef"))) {
                record->native_weakref = record->managed_fields = record->defined = true;
                record->size = record->align = cf_ptr_size();
                record->cprefix = CF_STR_LIT("g_weak_ref_");
            }
        }
    }
    skip_record_header(p);
    if (enum_type || error_type) {
        skip_block(p);
    } else {
        p->record = id;
        record_members(p, record, true);
        p->record = enclosing;
    }
    return true;
}

static void define_record_bases(VParser *p) {
    VUnit *u = p->unit;
    for (uint16_t id = 0; id < u->record_count; id++) {
        const VRecord *record = &u->records[id];
        if (!record->declaration) continue;
        p->space = record->space;
        p->native_prefix = record->native_prefix;
        p->binding_source = record->binding_source;
        p->pos = record->declaration;
        define_record_base(p, id);
    }
    /* A generated VAPI can omit native names and list derived classes before their bases. */
    for (uint16_t id = 0; id < u->record_count; id++) {
        VRecord *record = &u->records[id];
        if (!record->binding_source || record->interface || record->compact ||
            record->gobject || record->no_type_id) continue;
        uint16_t parent = record->parent;
        for (uint16_t depth = 0; parent != V_NO_RECORD && depth < u->record_count; depth++) {
            const VRecord *base = &u->records[parent];
            if (base->gobject) {
                p->pos = record->declaration;
                record->gobject = true;
                vala_binding_record(p, record, (VAttributes){0});
                break;
            }
            parent = base->parent;
        }
    }
    p->space = p->native_prefix = (CfStr){0};
    p->binding_source = false;
}

static void define_nested_records(VParser *p) {
    uint32_t pos = p->pos;
    for (uint16_t id = 0; id < p->unit->record_count; id++) {
        const VRecord *record = &p->unit->records[id];
        if (!record->enclosing) continue;
        p->space = record->space;
        p->native_prefix = record->native_prefix;
        p->binding_source = record->binding_source;
        p->pos = record->declaration;
        define_record(p, id);
    }
    p->pos = pos;
    p->space = p->native_prefix = (CfStr){0};
    p->binding_source = false;
}

static void declare_global_field(VParser *p, VType type, CfStr name, uint16_t mods, VAttributes attr) {
    if (type.base == V_VA_LIST)
        cf_die(vala_line(p), "Vala: va_list cannot be stored in a namespace field");
    if (p->binding_source || (mods & ~(MOD_ACCESS | MOD_STATIC)) || (mods & MOD_PROTECTED) ||
        vala_types_equal(type, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: unsupported namespace field type or modifier");
    check_type_access(p, type, mods, V_ACCESS_INTERNAL, V_NO_RECORD, "field");
    VField field = {.name = name, .type = type, .record = V_NO_RECORD, .storage = true,
                    .static_member = true, .managed_string = vala_owns_string(type),
                    .private = (mods & (MOD_PRIVATE | MOD_STATIC)) != 0};
    if (vala_take(p, '=')) {
        field.initializer = p->pos;
        skip_initializer(p, ';');
        field.initializer_end = p->pos;
    }
    vala_expect(p, ';', "';' after namespace field");
    if (vala_global_field(p, p->space, name))
        cf_die(vala_line(p), "Vala: duplicate namespace field '%.*s'", CF_STR_FMT(name));
    VUnit *u = p->unit;
    u->global_fields = vala_grow(u->global_fields, &u->global_field_capacity,
                                 sizeof(*u->global_fields), u->global_field_count + 1);
    u->global_fields[u->global_field_count++] =
        (VGlobalField){.field = field, .space = p->space, .c_name = attr.cname};
}

static bool top_level_declaration(const VParser *p) {
    const VToken *token = &p->unit->tokens[p->pos];
    if (token->kind == '[') return true;
    if (token->kind != V_ID) return false;
    static const char *const declarations[] = {
        "using", "namespace", "const", "class", "struct", "interface", "enum", "errordomain", "delegate",
        "public", "private", "protected", "internal", "static", "extern", "virtual", "abstract",
        "override", "sealed", "inline", "async",
    };
    for (size_t i = 0; i < sizeof(declarations) / sizeof(*declarations); i++)
        if (vala_word(*token, cf_str_cstr(declarations[i]))) return true;
    if (vala_word(*token, CF_STR_LIT("var")) || vala_word(*token, CF_STR_LIT("new")) ||
        vala_word(*token, CF_STR_LIT("return")) || vala_word(*token, CF_STR_LIT("throw")) ||
        vala_word(*token, CF_STR_LIT("yield"))) return false;
    if (vala_word(*token, CF_STR_LIT("unowned"))) token++;
    if (token++->kind != V_ID) return false;
    while (token->kind == '.' && token[1].kind == V_ID) token += 2;
    if (token->kind == '<') {
        int depth = 1;
        token++;
        while (depth > 0) {
            if (token->kind == '<') depth++;
            else if (token->kind == '>') depth--;
            else if (token->kind == V_SHR) depth -= 2;
            else if (token->kind != V_ID && token->kind != '.' && token->kind != ',' &&
                     token->kind != '*' && token->kind != '?' && token->kind != '[' && token->kind != ']')
                return false;
            token++;
        }
    }
    while (token->kind == '*') token++;
    if (token->kind == '?' && vala_array_rank(token + 1)) token++;
    for (unsigned rank; (rank = vala_array_rank(token));) token += rank + 1;
    if (token->kind == '?') token++;
    return token->kind == V_ID;
}

static void declare_main_block(VParser *p, uint32_t end) {
    if (g_cf.main_core_id >= 0) cf_die(vala_line(p), "Vala: multiple entry points");
    if (p->unit->function_count == V_MAX_FUNCTIONS) cf_die(vala_line(p), "Vala: too many functions");
    bool async = false;
    for (uint32_t i = p->pos; i < end; i++)
        async |= vala_word(p->unit->tokens[i], CF_STR_LIT("yield"));
    uint16_t entry = vala_native_core(p, "main", 0);
    IPCore *core = &g_cf.cores[entry];
    strcpy(core->name, "main");
    core->is_static = false;
    core->ret_type = vala_abi_type(VT(TY_I32));
    g_cf.main_core_id = entry;
    VFunction *fn = &p->unit->functions[p->unit->function_count++];
    *fn = (VFunction){.name = CF_STR_LIT("main"), .result = VT(TY_VOID), .record = V_NO_RECORD,
                      .core = entry, .body = p->pos, .body_end = end, .entry = true,
                      .async = async, .main_block = true};
    if (async) {
        fn->core = vala_native_core(p, "async_main", 0);
        vala_define_async(p, fn, NULL, NULL, 0, g_cf.cores[fn->core].name, (CfStr){0});
    }
}

static void declarations(VParser *p, bool predeclare) {
    uint32_t first = p->pos;
    size_t first_import = p->unit->import_count;
    while (vala_kind(p) != V_EOF && vala_kind(p) != '}') {
        if (p->binding_source && p->unit->binding_skip[p->pos]) {
            p->pos = p->unit->binding_skip[p->pos];
            continue;
        }
        if (vala_take(p, ';')) continue;
        if (p->record == V_NO_RECORD && !p->space.len && !p->binding_source && !top_level_declaration(p)) {
            uint32_t end = p->pos;
            while (p->unit->tokens[end].kind != V_EOF) end++;
            if (!predeclare) declare_main_block(p, end);
            p->pos = end;
            break;
        }
        if (vala_take_word(p, CF_STR_LIT("using"))) {
            uint32_t position = p->pos;
            CfStr name = namespace_path(p, (CfStr){0});
            vala_expect(p, ';', "';' after namespace import");
            if (predeclare) {
                VUnit *u = p->unit;
                u->imports = vala_grow(u->imports, &u->import_capacity, sizeof(*u->imports), u->import_count + 1);
                u->imports[u->import_count++] = (VImport){.name = name, .scope = p->space, .first = first, .position = position};
            }
            continue;
        }
        VAttributes attr = vala_attributes(p);
        uint16_t mods = modifiers(p);
        if (attr.compact && !vala_at_word(p, CF_STR_LIT("class")))
            cf_die(vala_line(p), "Vala: Compact attribute requires a class");
        if (vala_take_word(p, CF_STR_LIT("delegate"))) {
            declare_delegate(p, predeclare, attr, mods);
            continue;
        }
        if (vala_take_word(p, CF_STR_LIT("namespace"))) {
            CfStr outer = p->space;
            p->space = namespace_path(p, outer);
            if (predeclare) {
                for (uint16_t i = 0; i < p->unit->namespace_count; i++)
                    if (p->space.ptr == p->unit->namespaces[i]) p->unit->namespace_declared[i] = true;
            }
            CfStr previous_prefix = p->native_prefix, previous_header = p->native_header;
            CfStr previous_namespace = p->native_namespace, previous_prefix_space = p->native_prefix_space;
            if (attr.lower_case_cprefix.ptr || (p->binding_source && attr.cprefix.len)) {
                p->native_prefix = attr.lower_case_cprefix.ptr ? attr.lower_case_cprefix : attr.cprefix;
                p->native_prefix_space = p->space;
            }
            if (attr.c_header.len) p->native_header = attr.c_header;
            if (attr.cprefix.len) p->native_namespace = attr.cprefix;
            vala_expect(p, '{', "'{' after namespace");
            vala_enter(p);
            declarations(p, predeclare);
            p->depth--;
            vala_expect(p, '}', "'}' after namespace");
            p->space = outer;
            p->native_prefix = previous_prefix;
            p->native_header = previous_header;
            p->native_namespace = previous_namespace;
            p->native_prefix_space = previous_prefix_space;
            continue;
        }
        if (record_declaration(p, predeclare, attr, mods)) continue;
        if (predeclare) {
            while (vala_kind(p) != '{' && vala_kind(p) != ';' &&
                   vala_kind(p) != '}' && vala_kind(p) != V_EOF)
                p->pos++;
            if (vala_kind(p) == '{') skip_block(p);
            else if (!vala_take(p, ';')) cf_die(vala_line(p), "Vala: expected a declaration");
        } else if (vala_take_word(p, CF_STR_LIT("const"))) {
            declare_constant(p, mods, attr);
        } else if (!generic_declaration(p, mods)) {
            VType result = vala_type(p, true);
            CfStr name = vala_name(p);
            if (vala_kind(p) == '(') define_function(p, name, result, mods, false, attr, 0);
            else declare_global_field(p, result, name, mods, attr);
        }
    }
    if (predeclare) {
        for (size_t i = first_import; i < p->unit->import_count; i++)
            if (!p->unit->imports[i].end) p->unit->imports[i].end = p->pos;
    }
}

static uint32_t closing_paren(const VUnit *unit, uint32_t open) {
    unsigned depth = 1;
    for (uint32_t i = open + 1; i < unit->token_count; i++) {
        int kind = unit->tokens[i].kind;
        if (kind == V_EOF) break;
        if (kind == '(') depth++;
        if (kind == ')' && !--depth) return i;
    }
    return 0;
}

static void trim_lock_parens(const VUnit *unit, uint32_t *first, uint32_t *last) {
    while (*first < *last && unit->tokens[*first].kind == '(' &&
           closing_paren(unit, *first) == *last - 1) {
        (*first)++;
        (*last)--;
    }
}

static bool lock_member_token(const VUnit *unit, uint32_t first, uint32_t last) {
    return first < last && unit->tokens[last - 1].kind == V_ID &&
           (last - first == 1 || (last - first >= 3 && unit->tokens[last - 2].kind == '.'));
}

static void mark_locks(VParser *p, uint16_t record, uint32_t first, uint32_t last) {
    for (uint32_t i = first; i + 1 < last; i++) {
        VToken token = p->unit->tokens[i];
        if (!vala_word(token, CF_STR_LIT("lock")) && !vala_word(token, CF_STR_LIT("unlock"))) continue;
        if (p->unit->tokens[i + 1].kind != '(') continue;
        uint32_t lhs = i + 2, rhs = closing_paren(p->unit, i + 1);
        trim_lock_parens(p->unit, &lhs, &rhs);
        if (!lock_member_token(p->unit, lhs, rhs)) continue;
        VField *field = local_field(p, record, p->unit->tokens[rhs - 1].text);
        if (field) field->locked = true;
    }
}

static void mark_lock_fields(VParser *p) {
    if (vala_posix_profile()) return;
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        const VFunction *fn = &p->unit->functions[i];
        if (fn->record != V_NO_RECORD && fn->body_end)
            mark_locks(p, fn->record, fn->body, fn->body_end);
    }
    for (size_t i = 0; i < p->unit->field_count; i++) {
        const VField *field = &p->unit->fields[i];
        if (!field->initializer) continue;
        mark_locks(p, field->record, field->initializer, field->initializer_end);
    }
}

static void prepare_native_value_fields(VParser *p, VRecord *record) {
    for (uint32_t i = 0; i < record->field_count; i++) {
        VType type = p->unit->fields[record->first_field + i].type;
        type.unowned = false;
        if (vala_is_struct(p, type)) {
            VRecord *field = &p->unit->records[type.base - TY_STRUCT_BASE];
            if (field->native_c_layout) continue;
            if (field->defined || !field->c_name.len)
                cf_die(vala_line(p), "Vala: a nested native value struct needs a C type and layout");
            field->native_c_layout = true;
            if (!field->c_header.len) field->c_header = record->c_header;
            prepare_native_value_fields(p, field);
        } else if (vala_owns_field(p, type)) {
            cf_die(vala_line(p), "Vala: native structs passed by value require plain-data fields");
        }
    }
}

static void layout(VParser *p, VRecord *record) {
    if (record->defined) return;
    if (record->laying_out) cf_die(vala_line(p), "Vala: recursive value type '%.*s'", CF_STR_FMT(record->name));
    record->laying_out = true;
    if (record->native_c_layout) {
        VRecord *alias = record->parent == V_NO_RECORD ? NULL : &p->unit->records[record->parent];
        if (alias) {
            if (record->field_count) cf_die(vala_line(p), "Vala: native struct aliases cannot add fields");
            layout(p, alias);
            record->first_field = alias->first_field;
            record->field_count = alias->field_count;
        }
        for (uint32_t i = 0; i < record->field_count; i++) {
            VType field = p->unit->fields[record->first_field + i].type;
            if (vala_is_struct(p, field)) layout(p, &p->unit->records[field.base - TY_STRUCT_BASE]);
        }
        vala_native_record_layout(p, record);
        if (alias && (record->size != alias->size || record->align != alias->align))
            cf_die(vala_line(p), "Vala: native struct alias does not match the layout of its base");
        record->laying_out = false;
        return;
    }
    uint64_t size = 0, private_size = 0, class_private_size = 0;
    uint32_t alignment = 1;
    uint16_t id = (uint16_t)(record - p->unit->records);
    uint32_t word_size = cf_ptr_size();
    if (record->parent != V_NO_RECORD) {
        VRecord *parent = &p->unit->records[record->parent];
        layout(p, parent);
        if (parent->gobject) {
            record->gobject = true;
            record->native_root = parent->foreign ? id : parent->native_root;
            size = alignment = word_size;
        } else {
            size = parent->size;
            alignment = parent->align;
            if (parent->fundamental) {
                record->fundamental = true;
                record->native_root = parent->native_root;
                size = (size + word_size - 1) & ~((uint64_t)word_size - 1);
                record->private_member = (uint32_t)size;
                size += word_size;
            }
        }
    } else if (record->is_class && !record->compact) {
        if (vala_posix_profile()) {
            size = vala_class_header();
            alignment = 8;
        } else {
            record->fundamental = true;
            record->native_root = id;
            record->private_member = 2 * word_size;
            size = 3 * word_size;
            alignment = word_size;
        }
    }
    for (uint32_t i = 0; i < record->field_count; i++) {
        VField *field = &p->unit->fields[record->first_field + i];
        if (!field->storage) continue;
        field->managed_string = vala_owns_string(field->type);
        if (field->static_member) continue;
        if (record->compact && record->parent != V_NO_RECORD)
            cf_die(vala_line(p), "Vala: derived compact classes cannot add instance fields");
        field->private_storage = !field->class_member && (record->gobject || record->fundamental) &&
                                 (field->private || field->property);
        if (vala_is_struct(p, field->type))
            layout(p, &p->unit->records[field->type.base - TY_STRUCT_BASE]);
        if (!record->is_class) record->managed_fields |= vala_owns_field(p, field->type);
        uint32_t align = vala_align(p, field->type);
        uint64_t *field_size = field->class_member ? &class_private_size :
                               field->private_storage ? &private_size : &size;
        if (field_size == &size && align > alignment) alignment = align;
        *field_size = (*field_size + align - 1) & ~((uint64_t)align - 1);
        field->offset = (uint32_t)*field_size;
        *field_size += vala_field_size(p, field->type);
        if (*field_size > INT32_MAX - 16u) cf_die(vala_line(p), "Vala: record too large");
    }
    if (record->gobject || record->fundamental) {
        for (uint32_t i = 0; i < record->field_count; i++) {
            VField *field = &p->unit->fields[record->first_field + i];
            if (!field->locked || field->static_member || field->class_member) continue;
            private_size = (private_size + word_size - 1) & ~((uint64_t)word_size - 1);
            field->lock_offset = (uint32_t)private_size;
            private_size += word_size + 8;
        }
        if (private_size > INT32_MAX - 16u) cf_die(vala_line(p), "Vala: record too large");
    }
    if (record->type_param_count) {
        if (!record->gobject)
            cf_die(vala_line(p), "Vala: generic classes must derive from GLib.Object");
        private_size = (private_size + word_size - 1) & ~((uint64_t)word_size - 1);
        record->type_param_offset = (uint32_t)private_size;
        private_size += record->type_param_count * V_GENERIC_WORDS * word_size;
    }
    record->align = alignment;
    record->size = (uint32_t)((size + alignment - 1) & ~((uint64_t)alignment - 1));
    record->private_size = (uint32_t)private_size;
    record->class_private_size = (uint32_t)class_private_size;
    if (!record->size && !record->gobject) record->size = 1;
    record->defined = true;
    record->laying_out = false;
}

void vala_initialize_fields(VParser *p, uint16_t record_id, uint16_t address) {
    VRecord *record = &p->unit->records[record_id];
    if (!record->gobject && !record->fundamental && record->parent != V_NO_RECORD)
        vala_initialize_fields(p, record->parent, address);
    for (uint32_t i = 0; i < record->field_count; i++) {
        VField *field = &p->unit->fields[record->first_field + i];
        if (field->static_member || field->class_member) continue;
        if (field->locked && (record->gobject || record->fundamental))
            vala_mutex_call(p, vala_field_mutex(p, field, address), "g_rec_mutex_init");
        if (!field->initializer) continue;
        uint32_t pos = p->pos;
        CfStr space = p->space;
        uint16_t local_count = p->local_count;
        uint16_t current = p->record, self = p->self;
        bool class_context = p->class_context;
        p->pos = field->initializer;
        p->local_count = 0;
        p->record = record_id;
        p->space = record->space;
        p->self = address;
        p->class_context = false;
        VExpr value = vala_expected_expr(p, field->type);
        vala_expect(p, ';', "';' after field initializer");
        vala_assign(p, vala_field_storage(p, field, address), value, true);
        p->record = current;
        p->space = space;
        p->self = self;
        p->class_context = class_context;
        p->local_count = local_count;
        p->pos = pos;
    }
}

static VLocal *local(VParser *p, CfStr name, VExpr value, bool owns) {
    for (uint16_t i = 0; i < p->local_count; i++)
        if (name.len && cf_str_eq(name, p->locals[i].name))
            cf_die(vala_line(p), "Vala: duplicate local '%.*s'", CF_STR_FMT(name));
    if (p->local_count == MAX_LOCALS) cf_die(vala_line(p), "Vala: too many locals");
    VLocal *binding = &p->locals[p->local_count++];
    *binding = (VLocal){.name = name, .value = value, .owns = owns};
    return binding;
}

static void release_locals(VParser *p, uint16_t first) {
    for (uint16_t i = p->local_count; i > first; i--) {
        VLocal *binding = &p->locals[i - 1];
        if (binding->unlock) vala_mutex_call(p, binding->value.wire, "g_rec_mutex_unlock");
        if (binding->owns_box) {
            vala_box_release(p, vala_resolve_box(p, binding->value).wire);
            continue;
        }
        if (!binding->owns) continue;
        VExpr value = binding->value;
        value.owned_reference = true;
        value.assignment_local = 0;
        vala_discard(p, value);
    }
}

/* Read shape before emitting elements so the storage can be allocated once. */
static void array_initializer_level(VParser *p, unsigned rank, uint32_t *extents,
                                    const VExpr *array, uint32_t *offset) {
    vala_expect(p, '{', "'{' in array initializer");
    uint32_t count = 0;
    while (vala_kind(p) != '}') {
        if (rank > 1) {
            array_initializer_level(p, rank - 1, extents ? extents + 1 : NULL, array, offset);
        } else if (extents) {
            skip_initializer(p, ',');
        } else {
            VType element = vala_array_element(array->type);
            VExpr item = {.type = element, .place = V_MEMORY, .wire = array->wire, .length = V_NONE,
                          .offset = (int32_t)*offset, .managed_string = vala_owns_string(element)};
            vala_assign(p, item, vala_expected_expr(p, element), true);
            *offset += vala_size(p, element);
        }
        count++;
        if (!vala_take(p, ',')) break;
    }
    vala_expect(p, '}', "'}' after array initializer");
    if (extents) {
        if (*extents != UINT32_MAX && *extents != count)
            cf_die(vala_line(p), "Vala: multidimensional array initializer must be rectangular");
        *extents = count;
    }
}

void vala_array_initializer_extents(VParser *p, VType type, uint32_t *extents) {
    for (unsigned i = 0; i < type.array; i++) extents[i] = UINT32_MAX;
    uint32_t start = p->pos;
    array_initializer_level(p, type.array, extents, NULL, NULL);
    p->pos = start;
}

VExpr vala_array_initializer(VParser *p, VType type, const uint16_t *sizes) {
    uint32_t extents[V_MAX_ARRAY_RANK];
    vala_array_initializer_extents(p, type, extents);
    VType element = vala_array_element(type);
    uint64_t bytes = vala_size(p, element);
    VExpr array = vala_value(type, V_NONE);
    for (unsigned i = 0; i < type.array; i++) {
        if (extents[i] == UINT32_MAX)
            cf_die(vala_line(p), "Vala: initializer is missing a dimension");
        bytes *= extents[i];
        if (bytes > INT32_MAX) cf_die(vala_line(p), "Vala: array initializer too large");
        array.lengths[i] = vala_int(p, extents[i]);
        if (sizes)
            vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                          sizes[i], array.lengths[i], V_NONE, 0));
    }
    bool managed = vala_owns_storage(p, element) || (type.array > 1 && bytes > V_STACK_ARRAY_LIMIT);
    if (managed) {
        array = vala_new_array(p, array);
    } else {
        uint32_t align = vala_align(p, element);
        array.wire = vala_stack(p, bytes ? (uint32_t)bytes : align, align);
        array.stack_array = true;
    }
    VTemporary temporary = {p->temporaries, &array};
    if (managed) p->temporaries = &temporary;
    uint32_t offset = 0;
    array_initializer_level(p, type.array, NULL, &array, &offset);
    p->temporaries = temporary.parent;
    return array;
}

/* Keep ordinary locals in the IR's scalar slots. A lightweight address-taken
 * scan selects stack storage before any branch or loop can see a local. Hash
 * collisions only make storage selection more conservative. */
static bool backs_memory(const VParser *p, CfStr name) {
    uint32_t hash = cf_str_hash(name) & 1023u;
    return (p->address_taken[hash / 64] >> (hash % 64)) & 1u;
}

static bool captured_local(VParser *p, CfStr name) {
    uint32_t hash = cf_str_hash(name) & 1023u;
    return (p->captured_names[hash / 64] >> (hash % 64)) & 1u;
}

static void mark_captured_names(VParser *p, uint32_t first, uint32_t end) {
    const VToken *tokens = p->unit->tokens;
    for (uint32_t i = first; i < end; i++) {
        if (tokens[i].kind != V_ID || tokens[i - 1].kind == '.') continue;
        uint32_t hash = cf_str_hash(tokens[i].text) & 1023u;
        p->captured_names[hash / 64] |= UINT64_C(1) << (hash % 64);
    }
}

static void find_captured_names(VParser *p, const VToken *lambda) {
    const VToken *tokens = p->unit->tokens;
    uint32_t saved = p->pos;
    p->pos = (uint32_t)(lambda + 1 - tokens);
    uint32_t first = p->pos;
    if (vala_kind(p) == '{') skip_block(p);
    else skip_lambda_expression(p);
    mark_captured_names(p, first, p->pos);
    p->pos = saved;
}

static void find_local_function_captures(VParser *p, const VToken *name) {
    const VToken *tokens = p->unit->tokens;
    if (name == tokens || name[1].kind != '(') return;
    const VToken *before = name - 1;
    if (before->kind != V_ID && before->kind != '>' && before->kind != V_SHR &&
        before->kind != ']' && before->kind != '?' && before->kind != '*') return;
    if (vala_word(*before, CF_STR_LIT("return")) || vala_word(*before, CF_STR_LIT("yield")) ||
        vala_word(*before, CF_STR_LIT("throw"))) return;
    uint32_t close = closing_paren(p->unit, (uint32_t)(name + 1 - tokens));
    if (!close) return;
    if (tokens[close + 1].kind != '{') return;
    uint32_t saved = p->pos;
    p->pos = close + 1;
    skip_block(p);
    mark_captured_names(p, close + 2, p->pos);
    p->pos = saved;
}

static void find_address_taken(VParser *p) {
    memset(p->address_taken, 0, sizeof(p->address_taken));
    memset(p->captured_names, 0, sizeof(p->captured_names));
    memset(p->array_assignments, 0, sizeof(p->array_assignments));
    unsigned depth = 1;
    bool bounded = p->function->main_block || p->function->expression_body || p->function->external;
    const VToken *body = p->unit->tokens + p->pos + !bounded;
    const VToken *end = p->unit->tokens + p->function->body_end;
    uint32_t contract = p->function->requires ? p->function->requires : p->function->ensures;
    const VToken *token = contract ? &p->unit->tokens[contract] : body;
    for (; bounded ? token < end : token < body || depth; token++) {
        if (token >= body) {
            if (token->kind == '{') depth++;
            if (token->kind == '}') depth--;
        }
        if (token->kind == V_LAMBDA) find_captured_names(p, token);
        if (token->kind == V_ID) {
            if (token >= body) find_local_function_captures(p, token);
            const VToken *next = token + 1;
            while (next < end && next->kind == ')') next++;
            if (next->kind == '=' || next->kind == V_ADD_EQ) {
                uint8_t *count = &p->array_assignments[cf_str_hash(token->text) & 255u];
                if (*count < 2) (*count)++;
            }
        }
        bool address = token->kind == '&';
        if (address && token != p->unit->tokens) {
            const VToken previous = token[-1];
            switch (previous.kind) {
            case V_ID:
                address = vala_word(previous, CF_STR_LIT("return"));
                break;
            case V_INT: case V_REAL: case V_TEXT: case V_VERBATIM: case V_CHAR: case V_REGEX:
            case ')': case ']': case V_INC: case V_DEC:
                address = false;
                break;
            default: break;
            }
        }
        if (address || vala_word(*token, CF_STR_LIT("ref")) || vala_word(*token, CF_STR_LIT("out"))) {
            const VToken *name = token + 1;
            while (name->kind == '(') name++;
            if (name->kind == V_ID) {
                uint32_t hash = cf_str_hash(name->text) & 1023u;
                p->address_taken[hash / 64] |= UINT64_C(1) << (hash % 64);
            }
        }
    }
}

static bool declaration(VParser *p, bool *function) {
    if (vala_take_word(p, CF_STR_LIT("const"))) {
        VType type = vala_type(p, true);
        do {
            CfStr name = vala_name(p);
            vala_expect(p, '=', "'=' in constant declaration");
            VConstant value = vala_constant_expression(p, type);
            local(p, name, vala_value(type, V_NONE), false)->constant = value;
        } while (vala_take(p, ','));
        return true;
    }
    uint32_t start = p->pos;
    bool is_static = function && vala_take_word(p, CF_STR_LIT("static"));
    const VToken *token = p->unit->tokens + p->pos;
    bool borrowed = vala_word(token[0], CF_STR_LIT("unowned")) && vala_word(token[1], CF_STR_LIT("var"));
    if (borrowed) p->pos++;
    bool inferred = vala_take_word(p, CF_STR_LIT("var"));
    VType declared = inferred ? VT(TY_VOID) : vala_type(p, false);
    if (borrowed) declared.unowned = true;
    if (!inferred && (declared.base == UINT16_MAX || vala_kind(p) != V_ID)) {
        p->pos = start;
        return false;
    }
    do {
        CfStr name = vala_name(p);
        if (function && !inferred && vala_kind(p) == '(') {
            declare_local_function(p, name, declared, is_static);
            *function = true;
            return true;
        }
        if (is_static) {
            p->pos = start;
            return false;
        }
        bool initialized = vala_take(p, '=');
        if (!initialized && inferred) cf_die(vala_line(p), "Vala: inferred locals require an initializer");
        VExpr init = {0};
        if (initialized) {
            init = vala_expected_expr(p, declared);
        }
        VType type = inferred ? init.type : declared;
        if (inferred) type.unowned = borrowed;
        if (vala_types_equal(type, VT(TY_VOID)) || type.base == V_NULL)
            cf_die(vala_line(p), "Vala: cannot declare a local with this type");
        VExpr target = {.type = type, .length = V_NONE, .managed_string = vala_owns_string(type)};
        bool memory = backs_memory(p, name);
        unsigned writes = p->array_assignments[cf_str_hash(name) & 255u];
        target.managed_array = type.array && !type.unowned &&
                               (memory || !init.stack_array || writes > 1);
        if (p->async) {
            target = captured_local(p, name) ? vala_async_box(p, type) : vala_async_local(p, type);
        } else if (captured_local(p, name)) {
            if (type.base == V_TYPE_PARAMETER)
                cf_die(vala_line(p), "Vala: capturing a type-parameter value is unsupported");
            target = vala_box(p, type);
        } else if (vala_is_struct(p, type)) {
            target.place = V_MEMORY;
            if (init.temporary_record && vala_types_equal(type, init.type)) {
                target.wire = init.wire;
                local(p, name, target, vala_owns_storage(p, type));
                if (inferred) break;
                continue;
            }
            target.wire = vala_stack(p, vala_size(p, type), vala_align(p, type));
        } else if (memory) {
            target.place = V_MEMORY;
            target.wire = vala_stack(p, vala_field_size(p, type), vala_align(p, type));
            target.inline_array_length = type.array;
        } else {
            target.place = V_SLOT;
            target.wire = vala_slot(p, type);
            /* Stable stack arrays carry their literal lengths into bounds checks. */
            target.fixed_array_lengths = type.array && !target.managed_array && writes == 1 &&
                                         (init.stack_array || init.fixed_array_lengths);
            for (unsigned i = 0; i < type.array; i++)
                target.lengths[i] = target.fixed_array_lengths ? init.lengths[i] : vala_slot(p, VT(TY_I32));
            if (vala_delegate_has_target(p, type)) target.length = vala_slot(p, VP(TY_VOID));
        }
        bool owns = target.managed_array || vala_owns_storage(p, type);
        if (initialized) vala_assign(p, target, init, true);
        else if (owns && vala_is_struct(p, type)) {
            vala_copy(p, vala_rvalue(p, target).wire, V_NONE, vala_size(p, type), vala_align(p, type));
        }
        else if (owns) {
            VExpr zero = vala_value(type, vala_int(p, 0));
            for (unsigned i = 0; i < type.array; i++) zero.lengths[i] = zero.wire;
            /* Initialize ownership storage so early exits and later writes can clean it up. */
            vala_assign(p, target, zero, true);
        }
        VLocal *binding = local(p, name, target, owns);
        binding->owns_box = target.boxed;
        if (!initialized) {
            binding->value.assignment_local = p->local_count;
            vala_note_assignment(p, binding->value, V_ASSIGN_RESET);
        }
        if (inferred) break;
    } while (vala_take(p, ','));
    return true;
}

static bool statement(VParser *p);

static bool scoped_statement(VParser *p) {
    uint16_t before = p->local_count;
    bool flows = statement(p);
    if (flows) release_locals(p, before);
    p->local_count = before;
    return flows;
}

static bool block_body(VParser *p) {
    bool flows = true;
    while (vala_kind(p) != '}') {
        if (vala_kind(p) == V_EOF) cf_die(vala_line(p), "Vala: unterminated function body");
        bool next = statement(p);
        flows = flows && next;
    }
    p->pos++;
    return flows;
}

static bool block(VParser *p) {
    vala_expect(p, '{', "'{'");
    return block_body(p);
}

void vala_check_error_effect(VParser *p, VErrorSpec effect) {
    if (vala_posix_profile()) cf_die(vala_line(p), "Vala: throwing calls are not supported in the POSIX profile");
    for (const VTry *scope = p->error_scope; scope && (!p->inside_finally || scope != p->finally_boundary);
         scope = scope->parent) {
        if (scope->catch_count && vala_error_covered(p, scope->catches, scope->catch_count, effect))
            return;
    }
    if (p->inside_finally) cf_die(vala_line(p), "Vala: jump out of finally block is not permitted");
    if (!p->function) cf_die(vala_line(p), "Vala: throwing operations require a function body");
    if (p->function->error_count &&
        vala_error_covered(p, p->function->errors, p->function->error_count, effect)) return;
    CfStr name = p->unit->records[effect.domain].name;
    VToken token = vala_peek(p);
    vala_warn(p->unit, token.source, token.line, "unhandled error '%.*s'", CF_STR_FMT(name));
}

static void emit_finally(VParser *p, const VTry *scope) {
    if (!scope->finally_body) return;
    uint32_t position = p->pos;
    uint16_t locals = p->local_count;
    size_t hidden = locals - scope->locals;
    VUnit *u = p->unit;
    size_t saved = u->saved_local_count;
    if (hidden) {
        u->saved_locals = vala_grow(u->saved_locals, &u->saved_local_capacity,
                                    sizeof(*u->saved_locals), saved + hidden);
        memcpy(u->saved_locals + saved, p->locals + scope->locals, hidden * sizeof(*u->saved_locals));
        u->saved_local_count += hidden;
    }
    const VLoop *loop = p->loop;
    const VTry *active = p->error_scope, *boundary = p->finally_boundary;
    bool inside = p->inside_finally;
    p->pos = scope->finally_body;
    p->local_count = scope->locals;
    p->loop = NULL;
    p->error_scope = p->finally_boundary = scope->parent;
    p->inside_finally = true;
    scoped_statement(p);
    if (hidden) memcpy(p->locals + scope->locals, u->saved_locals + saved, hidden * sizeof(*u->saved_locals));
    u->saved_local_count = saved;
    p->local_count = locals;
    p->loop = loop;
    p->error_scope = active;
    p->finally_boundary = boundary;
    p->inside_finally = inside;
    p->pos = position;
}

static void unwind_locals(VParser *p, const VTry *stop, uint16_t first) {
    uint16_t locals = p->local_count;
    for (const VTry *scope = p->error_scope; scope != stop; scope = scope->parent) {
        release_locals(p, scope->locals);
        emit_finally(p, scope);
        p->local_count = scope->locals;
    }
    release_locals(p, first);
    p->local_count = locals;
}

void vala_raise(VParser *p, VExpr error) {
    for (const VTemporary *temporary = p->temporaries; temporary; temporary = temporary->parent) {
        if (temporary->value) {
            vala_discard(p, *temporary->value);
        } else {
            const VInitializerTemporaries *members = (const VInitializerTemporaries *)temporary;
            for (size_t i = members->end; i > members->start;) {
                VExpr value = p->unit->member_initializers.data[--i].value;
                if (value.owned_reference) vala_discard(p, value);
            }
        }
    }
    const VTry *scope = p->error_scope;
    if (scope && (!p->inside_finally || scope != p->finally_boundary)) {
        vala_node(p, OP_FFLOP_WR, 0, 0, error.wire, V_NONE, V_NONE, scope->error.wire);
        release_locals(p, scope->locals);
        vala_branch(p, OP_JMP, V_NONE, scope->handler);
    } else {
        /* Runtime libraries can violate their declared error set. Keep a
         * failing call inside finally from escaping past its own boundary. */
        if (p->inside_finally) {
            vala_discard(p, error);
            const VBinding abort_call = {.path = "abort", .symbol = "abort", .result = VT(TY_VOID)};
            vala_call_binding(p, &abort_call, NULL, 0);
            return;
        }
        vala_propagate_error(p, error);
        uint16_t locals = p->local_count;
        if (p->constructor_object) {
            release_locals(p, 0);
            p->local_count = 0;
            VExpr instance = vala_value(p->function->result, p->self);
            instance.owned_reference = true;
            vala_discard(p, instance);
        }
        vala_failed_precondition(p);
        p->local_count = locals;
    }
}

static VErrorSpec catch_spec(VParser *p, CfStr *name) {
    if (!vala_take(p, '(')) return (VErrorSpec){.domain = p->unit->error_record};
    VErrorSpec spec = vala_error_spec(p);
    *name = vala_name(p);
    vala_expect(p, ')', "')' after catch declaration");
    return spec;
}

static void scan_try_handlers(VParser *p, VTry *scope) {
    uint32_t start = p->pos;
    scope->catches = (uint32_t)p->unit->error_count;
    skip_block(p);
    while (vala_take_word(p, CF_STR_LIT("catch"))) {
        CfStr ignored = {0};
        VErrorSpec spec = catch_spec(p, &ignored);
        if (spec.code.len) (void)vala_error_code(p, spec);
        if (scope->catch_count && vala_error_covered(p, scope->catches, scope->catch_count, spec))
            cf_die(vala_line(p), "Vala: unreachable catch clause");
        vala_add_error_spec(p, spec);
        scope->catch_count++;
        skip_block(p);
    }
    if (vala_take_word(p, CF_STR_LIT("finally"))) scope->finally_body = p->pos;
    else if (!scope->catch_count) cf_die(vala_line(p), "Vala: try requires catch or finally");
    p->pos = start;
}

static bool try_statement(VParser *p) {
    if (vala_posix_profile()) cf_die(vala_line(p), "Vala: try is not supported in the POSIX profile");
    uint32_t dispatch = cf_new_label(vala_line(p)), escape = cf_new_label(vala_line(p));
    uint32_t normal = cf_new_label(vala_line(p));
    VTry scope = {.parent = p->error_scope, .locals = p->local_count, .handler = dispatch,
                  .error = {.type = vala_error_type(p), .place = V_SLOT, .wire = vala_slot(p, vala_error_type(p))}};
    scan_try_handlers(p, &scope);
    p->error_scope = &scope;
    bool flows = scoped_statement(p);
    if (flows) vala_branch(p, OP_JMP, V_NONE, normal);
    vala_branch(p, OP_LABEL, V_NONE, dispatch);

    scope.handler = escape;
    uint32_t caught = scope.catch_count;
    scope.catch_count = 0;
    for (uint32_t i = 0; i < caught; i++) {
        vala_take_word(p, CF_STR_LIT("catch"));
        CfStr name = {0};
        VErrorSpec spec = catch_spec(p, &name);
        uint32_t next = cf_new_label(vala_line(p));
        VExpr error = vala_rvalue(p, scope.error);
        if (spec.domain != p->unit->error_record)
            vala_branch(p, OP_BRZ, vala_error_matches(p, error, spec), next);

        error.type = VT(TY_STRUCT_BASE + spec.domain);
        error.owned_reference = true;
        if (name.len) {
            VExpr target = p->async ? vala_async_local(p, error.type) :
                (VExpr){.type = error.type, .place = V_SLOT, .wire = vala_slot(p, error.type)};
            vala_assign(p, target, error, true);
            local(p, name, target, true);
        } else {
            vala_discard(p, error);
        }
        if (scoped_statement(p)) {
            release_locals(p, scope.locals);
            vala_branch(p, OP_JMP, V_NONE, normal);
            flows = true;
        }
        p->local_count = scope.locals;
        vala_branch(p, OP_LABEL, V_NONE, next);
    }
    if (scope.finally_body) {
        vala_take_word(p, CF_STR_LIT("finally"));
        skip_block(p);
    }

    p->error_scope = scope.parent;
    vala_branch(p, OP_LABEL, V_NONE, escape);
    VExpr error = vala_rvalue(p, scope.error);
    error.owned_reference = true;
    emit_finally(p, &scope);
    vala_raise(p, error);

    vala_branch(p, OP_LABEL, V_NONE, normal);
    if (flows) emit_finally(p, &scope);
    return flows;
}

static uint16_t condition(VParser *p) {
    vala_expect(p, '(', "'('");
    uint16_t value = vala_bool(p, vala_expr(p));
    vala_expect(p, ')', "')'");
    return value;
}

static VExpr contract_string(VParser *p, const char *text, size_t length) {
    uint32_t offset = cf_store_literal(text, length + 1);
    return vala_value(VT(V_STRING), vala_node(p, OP_STR_ADDR, FLAG_PURE, 0,
                                            V_NONE, V_NONE, V_NONE, (int32_t)offset));
}

static void report_contract_failure(VParser *p, const VToken *keyword, bool precondition) {
    const char *first = keyword[1].text.ptr + 1;
    const char *last = p->unit->tokens[p->pos - 1].text.ptr;
    size_t length = (size_t)(last - first);
    char expression[256];
    if (length >= sizeof(expression)) length = sizeof(expression) - 1;
    memcpy(expression, first, length);
    expression[length] = '\0';
    char name[2 * CF_IDENT_SIZE];
    CfStr owner = p->record == V_NO_RECORD ? p->space : p->unit->records[p->record].name;
    CfStr method = p->function->name;
    if (p->function->ctor && !method.len) method = CF_STR_LIT("new");
    snprintf(name, sizeof(name), "%.*s%s%.*s",
             CF_STR_FMT(owner), owner.len ? "." : "", CF_STR_FMT(method));
    if (vala_posix_profile()) {
        char message[sizeof(name) + sizeof(expression) + 60];
        int size = snprintf(message, sizeof(message), "Vala: %s: %s failed: %s\n",
                            name, precondition ? "precondition" : "postcondition", expression);
        VExpr args[] = {vala_value(VT(TY_I32), vala_int(p, 2)), contract_string(p, message, (size_t)size),
                        vala_value(VT(TY_U64), vala_int(p, size))};
        const VBinding *write = vala_binding(CF_STR_LIT("Posix.write"), true);
        vala_call_binding(p, write, args, 3);
    } else {
        VExpr domain = vala_value(VT(V_NULL), vala_int(p, 0));
        VExpr function = contract_string(p, name, strlen(name));
        VExpr text = contract_string(p, expression, length);
        if (precondition) {
            const VBinding report = {.path = "g_return_if_fail_warning", .symbol = "g_return_if_fail_warning",
                .result = VT(TY_VOID), .params = {VT(V_STRING), VT(V_STRING), VT(V_STRING)},
                .count = 3, .flags = V_BIND_GLIB};
            VExpr args[] = {domain, function, text};
            vala_call_binding(p, &report, args, 3);
        } else {
            const VBinding report = {.path = "g_warn_message", .symbol = "g_warn_message",
                .result = VT(TY_VOID), .params = {VT(V_STRING), VT(V_STRING), VT(TY_I32), VT(V_STRING), VT(V_STRING)},
                .count = 5, .flags = V_BIND_GLIB};
            const char *file = vala_source_path(p->unit, keyword->source);
            if (!file) file = "<vala>";
            VExpr args[] = {domain, contract_string(p, file, strlen(file)),
                            vala_value(VT(TY_I32), vala_int(p, keyword->line)), function, text};
            vala_call_binding(p, &report, args, 5);
        }
    }
}

void vala_failed_precondition(VParser *p) {
    VType type = p->function->result;
    if (type.array && !p->async) {
        VExpr zero = vala_value(type, V_NONE);
        for (unsigned i = 0; i < type.array; i++) zero.lengths[i] = vala_int(p, 0);
        vala_write_array_lengths(p, zero, p->result_lengths);
    }
    else if (vala_delegate_has_target(p, type))
        vala_store_pointer(p, p->result, 0, vala_int(p, 0));
    else if (vala_is_struct(p, type)) {
        vala_copy(p, p->result, V_NONE, vala_size(p, type), vala_align(p, type));
        type = VT(TY_VOID);
    }
    uint16_t wire = V_NONE;
    uint8_t flags = vala_flags(type);
    bool negative = !vala_posix_profile() && vala_is_numeric(type) && !ty_is_unsigned(vala_abi_type(type));
    if (flags) {
        VExpr fallback = vala_value(VT(TY_I32), vala_int(p, negative ? -1 : 0));
        wire = vala_convert(p, fallback, type, false).wire;
    } else if (p->function->entry || !vala_types_equal(type, VT(TY_VOID))) {
        wire = vala_int(p, negative ? -1 : 0);
    }
    release_locals(p, 0);
    if (p->async) {
        vala_async_complete(p, vala_value(type.array ? VT(V_NULL) : type, wire));
        return;
    }
    vala_node(p, OP_RET, flags, 0, wire, V_NONE, V_NONE, 0);
}

static void emit_contracts(VParser *p, uint32_t start, const VExpr *result, bool precondition) {
    if (!start) return;
    uint32_t resume = p->pos;
    uint16_t locals = p->local_count;
    p->pos = start;
    p->local_count = p->function->count;
    p->contract_result = result;
    p->in_precondition = precondition;
    CfStr keyword = precondition ? CF_STR_LIT("requires") : CF_STR_LIT("ensures");
    bool pure_prefix = precondition;
    if (precondition) p->function->guard_count = 0;
    if (precondition) p->function->first_guard = (uint32_t)p->unit->contract_guard_count;
    while (vala_take_word(p, keyword)) {
        uint32_t clause = p->pos - 1;
        uint32_t first = g_cf.node_count;
        uint16_t wire = condition(p);
        if (p->function->external) continue;
        const VToken *token = &p->unit->tokens[clause];
        // Only reuse guards whose parameter reads still observe the incoming values.
        if (pure_prefix) {
            for (uint32_t i = first; i < g_cf.node_count; i++)
                pure_prefix &= (g_cf.nodes[i].flags & FLAG_PURE) != 0;
        }
        uint64_t value;
        if (vala_contract_value(p, wire, &value)) {
            if (value) continue;
            vala_warn(p->unit, token->source, token->line, "%s in '%.*s' is false on this path",
                      precondition ? "precondition" : "postcondition", CF_STR_FMT(p->function->name));
        } else if (pure_prefix) {
            VUnit *u = p->unit;
            u->contract_guards = vala_grow(u->contract_guards, &u->contract_guard_capacity,
                                           sizeof(*u->contract_guards), u->contract_guard_count + 1);
            u->contract_guards[u->contract_guard_count++] = (VContractGuard){
                .wire = wire, .line = token->line, .source = token->source,
                .batch = (uint32_t)u->object_batch_count,
            };
            p->function->guard_count++;
        }
        uint32_t passed = cf_new_label(token->line);
        p->core->has_contract_checks = true;
        vala_branch(p, OP_BRNZ, wire, passed);
        report_contract_failure(p, token, precondition);
        if (precondition) vala_failed_precondition(p);
        vala_branch(p, OP_LABEL, V_NONE, passed);
    }
    p->in_precondition = false;
    p->contract_result = NULL;
    p->local_count = locals;
    p->pos = resume;
}

static void expression_list(VParser *p, int end) {
    if (vala_kind(p) == end) return;
    do { vala_discard(p, vala_expr(p)); } while (vala_take(p, ','));
}

static bool loop_body_with_locals(VParser *p, uint32_t next, uint32_t end, uint16_t locals) {
    VLoop loop = {.parent = p->loop, .error_scope = p->error_scope,
                  .locals = locals, .next = next, .end = end};
    p->loop = &loop;
    bool flows = scoped_statement(p);
    p->loop = loop.parent;
    return flows;
}

static void loop_body(VParser *p, uint32_t next, uint32_t end) {
    loop_body_with_locals(p, next, end, p->local_count);
}

static uint32_t for_step_end(VParser *p) {
    uint32_t pos = p->pos;
    unsigned parens = 0;
    for (;;) {
        int kind = p->unit->tokens[pos].kind;
        if (kind == ')' && !parens) return pos;
        if (kind == V_EOF || kind == ';' || kind == '}')
            cf_die(vala_line(p), "Vala: expected ')' after for iteration");
        if (kind == '(') parens++;
        if (kind == ')') parens--;
        pos++;
    }
}

static void for_statement(VParser *p) {
    vala_expect(p, '(', "'(' after for");
    uint16_t before = p->local_count;
    if (!declaration(p, NULL)) expression_list(p, ';');
    vala_expect(p, ';', "';' after for initializer");
    uint32_t start = cf_new_label(vala_line(p)), next = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, start);
    if (vala_kind(p) != ';') vala_branch(p, OP_BRZ, vala_bool(p, vala_expr(p)), end);
    vala_expect(p, ';', "';' after for condition");
    uint32_t step = p->pos;
    p->pos = for_step_end(p) + 1;
    loop_body(p, next, end);
    uint32_t after = p->pos;
    vala_branch(p, OP_LABEL, V_NONE, next);
    p->pos = step;
    expression_list(p, ')');
    vala_expect(p, ')', "')' after for iteration");
    p->pos = after;
    vala_branch(p, OP_JMP, V_NONE, start);
    vala_branch(p, OP_LABEL, V_NONE, end);
    release_locals(p, before);
    p->local_count = before;
}

static VExpr foreach_storage(VParser *p, VType type) {
    VExpr value = {.type = type, .length = V_NONE, .managed_string = vala_owns_string(type),
                   .managed_array = type.array && !type.unowned};
    if (vala_is_struct(p, type)) {
        value.place = V_MEMORY;
        value.wire = vala_stack(p, vala_size(p, type), vala_align(p, type));
    } else {
        value.place = V_SLOT;
        value.wire = vala_slot(p, type);
        for (unsigned i = 0; i < type.array; i++) value.lengths[i] = vala_slot(p, VT(TY_I32));
        if (vala_delegate_has_target(p, type)) value.length = vala_slot(p, VP(TY_VOID));
    }
    return value;
}

static void foreach_item(VParser *p, CfStr name, VType type, VExpr source, uint32_t next, uint32_t end) {
    if (vala_types_equal(type, VT(TY_VOID))) {
        bool unowned = type.unowned;
        type = source.type;
        type.unowned = unowned;
    }
    uint16_t locals = p->local_count;
    VExpr item;
    if (captured_local(p, name)) {
        item = p->async ? vala_async_box(p, type) : vala_box(p, type);
    } else if (backs_memory(p, name) && !vala_is_struct(p, type)) {
        item = (VExpr){.type = type, .place = V_MEMORY,
                       .managed_string = vala_owns_string(type),
                       .managed_array = type.array && !type.unowned, .inline_array_length = type.array,
                       .wire = vala_stack(p, vala_field_size(p, type), vala_align(p, type))};
    } else {
        item = foreach_storage(p, type);
    }
    vala_assign(p, item, source, true);
    VLocal *binding = local(p, name, item, item.managed_array || vala_owns_storage(p, type));
    binding->owns_box = item.boxed;
    if (loop_body_with_locals(p, next, end, locals)) release_locals(p, locals);
    p->local_count = locals;
}

static void foreach_list(VParser *p, VExpr list, CfStr name, VType type) {
    uint16_t before = p->local_count;
    if (list.owned_reference) {
        VExpr owner = {.type = list.type, .place = V_SLOT, .wire = vala_slot(p, list.type)};
        vala_assign(p, owner, list, true);
        local(p, (CfStr){0}, owner, true);
    }
    VExpr cursor = {.type = VP(TY_VOID), .place = V_SLOT, .wire = vala_slot(p, VP(TY_VOID))};
    vala_assign(p, cursor, vala_value(VP(TY_VOID), list.wire), true);
    uint32_t start = cf_new_label(vala_line(p)), next = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, start);
    uint16_t node = vala_rvalue(p, cursor).wire;
    vala_branch(p, OP_BRZ, node, end);
    foreach_item(p, name, type, vala_list_element(p, list.type, node), next, end);
    vala_branch(p, OP_LABEL, V_NONE, next);
    vala_assign(p, cursor, vala_list_next(p, node), false);
    vala_branch(p, OP_JMP, V_NONE, start);
    vala_branch(p, OP_LABEL, V_NONE, end);
    release_locals(p, before);
    p->local_count = before;
}

static void foreach_array(VParser *p, VExpr array, CfStr name, VType type) {
    /* Flat iteration uses one length and one loop comparison for any rank. */
    array.length = vala_array_count(p, array);
    array.type.array = 1;
    VExpr iterable = {.type = array.type, .place = V_SLOT, .wire = vala_slot(p, array.type),
                      .length = vala_slot(p, VT(TY_I32)), .managed_array = array.owned_reference};
    vala_assign(p, iterable, array, true);
    VExpr index = {.type = VT(TY_I32), .place = V_SLOT, .wire = vala_slot(p, VT(TY_I32))};
    uint16_t before = p->local_count;
    if (iterable.managed_array) local(p, (CfStr){0}, iterable, true);
    vala_assign(p, index, vala_value(VT(TY_I32), vala_int(p, 0)), true);
    uint32_t start = cf_new_label(vala_line(p)), next = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, start);
    array = vala_rvalue(p, iterable);
    uint16_t i = vala_rvalue(p, index).wire;
    uint16_t check = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, i, array.length, V_NONE, 0);
    vala_branch(p, OP_BRNZ, check, end);
    foreach_item(p, name, type, vala_array_item(p, array, i), next, end);
    vala_branch(p, OP_LABEL, V_NONE, next);
    vala_assign(p, index, vala_value(VT(TY_I32), vala_op(p, OP_ADD, i, vala_int(p, 1))), false);
    vala_branch(p, OP_JMP, V_NONE, start);
    vala_branch(p, OP_LABEL, V_NONE, end);
    release_locals(p, before);
    p->local_count = before;
}

static bool foreach_method(VParser *p, const VFunction *method, uint8_t count) {
    return method && method->receiver && !method->async && !method->variadic &&
           method->count == count && vala_can_call(p, method);
}

static VExpr foreach_call(VParser *p, const VFunction *method, VExpr receiver, VExpr *args, uint8_t count) {
    receiver = vala_rvalue(p, receiver);
    receiver.owned_reference = false;
    VExpr result = vala_call_function(p, method, receiver, args, count);
    if (method->external && vala_owns_string(result.type)) result.owned_reference = true;
    return result;
}

static VExpr foreach_owner(VParser *p, VExpr source) {
    VType type = source.type;
    type.unowned = false;
    VExpr owner = foreach_storage(p, type);
    vala_assign(p, owner, source, true);
    if (vala_is_struct(p, type)) {
        /* Reload the cursor address on each trip through the loop. */
        VExpr address = foreach_storage(p, VP(TY_VOID));
        vala_assign(p, address, vala_value(address.type, owner.wire), true);
        owner = address;
        owner.type = type;
    }
    local(p, (CfStr){0}, owner, vala_owns_storage(p, type));
    return owner;
}

static void foreach_iterator(VParser *p, VExpr iterable, const VFunction *factory, CfStr name, VType type) {
    uint16_t before = p->local_count;
    if (!foreach_method(p, factory, 0))
        cf_die(vala_line(p), "Vala: foreach iterator() must be an accessible parameterless instance method");
    VType cursor = factory->result;
    if (!vala_is_struct(p, cursor) && !vala_is_class(p, cursor))
        cf_die(vala_line(p), "Vala: foreach iterator() must return a class, interface, or struct");
    uint16_t record = cursor.base - TY_STRUCT_BASE;
    const VFunction *step = vala_function(p, record, (CfStr){0}, CF_STR_LIT("next_value"), false);
    const VFunction *get = NULL;
    if (step) {
        if (!foreach_method(p, step, 0) || !step->result.nullable ||
            !vala_is_pointer(step->result) || vala_is_struct(p, step->result))
            cf_die(vala_line(p), "Vala: foreach next_value() must be an accessible parameterless method returning a nullable value");
    } else {
        step = vala_function(p, record, (CfStr){0}, CF_STR_LIT("next"), false);
        get = vala_function(p, record, (CfStr){0}, CF_STR_LIT("get"), false);
        if (!foreach_method(p, step, 0) || !vala_types_equal(step->result, VT(TY_BOOL)))
            cf_die(vala_line(p), "Vala: foreach iterator requires a parameterless bool next() or nullable next_value()");
        if (!foreach_method(p, get, 0) || vala_types_equal(get->result, VT(TY_VOID)))
            cf_die(vala_line(p), "Vala: foreach iterator requires a parameterless get() returning an element");
    }
    VTemporary temporary = {p->temporaries, &iterable};
    if (iterable.owned_reference) p->temporaries = &temporary;
    VExpr initial = foreach_call(p, factory, iterable, NULL, 0);
    VExpr iterator = foreach_owner(p, initial);
    p->temporaries = temporary.parent;
    vala_discard(p, iterable);

    uint32_t start = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, start);
    VExpr value = foreach_call(p, step, iterator, NULL, 0);
    vala_branch(p, OP_BRZ, get ? vala_bool(p, value) : value.wire, end);
    if (get) value = foreach_call(p, get, iterator, NULL, 0);
    foreach_item(p, name, type, value, start, end);
    vala_branch(p, OP_JMP, V_NONE, start);
    vala_branch(p, OP_LABEL, V_NONE, end);
    release_locals(p, before);
    p->local_count = before;
}

static bool foreach_integer(VType type) {
    return vala_is_numeric(type) && !vala_flags(type);
}

static void foreach_indexed(VParser *p, VExpr iterable, const VField *size, const VFunction *get,
                           CfStr name, VType type) {
    uint16_t before = p->local_count;
    VExpr owner = foreach_owner(p, iterable);
    VExpr length;
    if (size) {
        length = vala_rvalue(p, vala_member(p, size, vala_rvalue(p, owner).wire));
    } else {
        const VRecord *record = &p->unit->records[owner.type.base - TY_STRUCT_BASE];
        CfStr property = record->collection == V_COLLECTION_ARRAY ? CF_STR_LIT("length") : CF_STR_LIT("size");
        if (!vala_collection_property(p, owner, property, &length))
            cf_die(vala_line(p), "Vala: foreach cannot read the collection size");
    }
    bool uns = ty_is_unsigned(vala_abi_type(length.type));
    VType counter = VT(uns ? TY_U64 : TY_I64);
    VExpr limit = foreach_storage(p, counter);
    vala_assign(p, limit, length, true);
    VExpr index = foreach_storage(p, counter);
    vala_assign(p, index, vala_value(counter, vala_int(p, 0)), true);
    uint32_t start = cf_new_label(vala_line(p)), next = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, start);
    VExpr position = vala_rvalue(p, index);
    uint16_t finished = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, uns ? CC_HS : CC_GE,
                                  position.wire, vala_rvalue(p, limit).wire, V_NONE, 0);
    vala_branch(p, OP_BRNZ, finished, end);
    VExpr item;
    if (get) item = foreach_call(p, get, owner, &position, 1);
    else if (!vala_collection_index(p, owner, position, false, &item))
        cf_die(vala_line(p), "Vala: foreach cannot index the collection");
    foreach_item(p, name, type, item, next, end);
    vala_branch(p, OP_LABEL, V_NONE, next);
    vala_assign(p, index, vala_value(counter, vala_op(p, OP_ADD, position.wire, vala_int(p, 1))), false);
    vala_branch(p, OP_JMP, V_NONE, start);
    vala_branch(p, OP_LABEL, V_NONE, end);
    release_locals(p, before);
    p->local_count = before;
}

static void foreach_statement(VParser *p) {
    vala_expect(p, '(', "'(' after foreach");
    VType type = VT(TY_VOID);
    bool unowned = vala_take_word(p, CF_STR_LIT("unowned"));
    if (!vala_take_word(p, CF_STR_LIT("var"))) {
        type = vala_type(p, true);
        if (vala_types_equal(type, VT(TY_VOID))) cf_die(vala_line(p), "Vala: foreach item cannot have type void");
        if (unowned && !vala_is_pointer(type))
            cf_die(vala_line(p), "Vala: 'unowned' requires a reference or struct type");
    }
    type.unowned |= unowned;
    CfStr name = vala_name(p);
    if (!vala_take_word(p, CF_STR_LIT("in"))) cf_die(vala_line(p), "Vala: expected 'in' in foreach");
    VExpr iterable = vala_rvalue(p, vala_expr(p));
    vala_expect(p, ')', "')' after foreach");
    if (iterable.type.array) {
        foreach_array(p, iterable, name, type);
        return;
    }
    if (vala_is_list(p, iterable.type)) {
        foreach_list(p, iterable, name, type);
        return;
    }
    if (!vala_is_class(p, iterable.type) && !vala_is_struct(p, iterable.type))
        cf_die(vala_line(p), "Vala: foreach requires an iterable value");
    uint16_t record = iterable.type.base - TY_STRUCT_BASE;
    enum VCollection collection = p->unit->records[record].collection;
    if (collection == V_COLLECTION_ARRAY || collection == V_COLLECTION_GEE_LIST) {
        foreach_indexed(p, iterable, NULL, NULL, name, type);
        return;
    }
    const VField *size = vala_field(p, record, CF_STR_LIT("size"));
    const VFunction *get = vala_function(p, record, (CfStr){0}, CF_STR_LIT("get"), false);
    if (size && size->getter && !size->static_member && foreach_integer(size->type) &&
        vala_can_call(p, &p->unit->functions[size->getter - 1]) &&
        foreach_method(p, get, 1) && !vala_types_equal(get->result, VT(TY_VOID)) &&
        p->unit->params[get->params].mode == V_IN && foreach_integer(p->unit->params[get->params].type)) {
        foreach_indexed(p, iterable, size, get, name, type);
        return;
    }
    foreach_iterator(p, iterable, vala_function(p, record, (CfStr){0}, CF_STR_LIT("iterator"), false), name, type);
}

static void emit_return(VParser *p, VExpr value) {
    VType type = p->function->result;
    if (p->function->class_constructor) {
        if (!vala_types_equal(value.type, VT(TY_VOID)))
            cf_die(vala_line(p), "Vala: a constructor cannot return a value");
        value = vala_value(type, p->self == V_NONE ? vala_int(p, 0) : p->self);
        value.owned_reference = true;
    }
    if (type.array && type.unowned && value.type.array && !value.type.unowned && !value.persistent_field)
        cf_die(vala_line(p), "Vala: cannot return an owning array as unowned");
    if (vala_is_struct(p, type)) {
        VExpr target = {.type = type, .place = V_MEMORY, .wire = p->result};
        vala_assign(p, target, value, true);
        value = vala_value(VT(TY_VOID), V_NONE);
    } else {
        value = vala_convert(p, value, type, false);
        bool delegate = vala_delegate_has_target(p, type);
        if (delegate && type.unowned && value.owned_reference && !value.borrowed_delegate_ref)
            cf_die(vala_line(p), "Vala: cannot return an owned value as unowned");
        if (vala_owns_class(p, type) || vala_owns_string(type) || vala_owns_value_box(type) ||
            vala_owns_parameter(type) || delegate || (type.array && !type.unowned))
            value = vala_own(p, value);
        else if (type.unowned && (value.owned_reference || (value.managed_string && !value.persistent_field)))
            cf_die(vala_line(p), "Vala: cannot return an owned value as unowned");
        if (delegate)
            vala_store_pointer(p, p->result, 0, value.length == V_NONE ? vala_int(p, 0) : value.length);
        else if (type.array && !p->async)
            vala_write_array_lengths(p, value, p->result_lengths);
    }
    if (p->function->ensures) {
        VExpr result = vala_is_struct(p, type) ? vala_value(type, p->result) : value;
        result.owned_reference = false;
        result.read_only = true;
        emit_contracts(p, p->function->ensures,
                       p->function->ctor || vala_types_equal(type, VT(TY_VOID)) ? NULL : &result, false);
    }
    if (p->function->property_accessor && p->function->setter && !p->function->automatic_accessor)
        vala_notify_property(p, p->function);
    /* A default expression has its own scope and never returns the callee's outputs. */
    uint8_t param_count = p->function->parameter_default ? 0 : p->function->count;
    for (uint8_t i = 0; i < param_count; i++) {
        const VLocal *local_var = &p->locals[i];
        if (p->unit->params[p->function->params + i].mode != V_OUT) continue;
        VExpr output = local_var->value;
        vala_note_assignment(p, output, V_ASSIGN_READ);
        if (p->async) continue;  /* The finish function transfers frame outputs. */
        if (output.type.array) {
            if (local_var->owns) output = vala_move(p, output);
            vala_write_array_output(p, output, local_var->out_parameter, local_var->out_lengths);
            continue;
        }
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, local_var->out_parameter, done);
        uint32_t size = vala_size(p, output.type), align = vala_align(p, output.type);
        vala_copy(p, local_var->out_parameter, output.wire, size, align);
        if (local_var->owns) vala_copy(p, output.wire, V_NONE, size, align);
        vala_branch(p, OP_LABEL, V_NONE, done);
    }
    if (p->function->entry && !p->async && vala_types_equal(type, VT(TY_VOID)))
        value = vala_value(VT(TY_I32), vala_int(p, 0));
    unwind_locals(p, NULL, 0);
    if (p->async) {
        vala_async_complete(p, value);
        return;
    }
    vala_node(p, OP_RET, vala_flags(value.type), 0, value.wire, V_NONE, V_NONE, 0);
}

static bool switch_label(VParser *p) {
    return vala_at_word(p, CF_STR_LIT("case")) || vala_at_word(p, CF_STR_LIT("default"));
}

static bool identical_case(VConstant a, VConstant b) {
    if (a.string_literal != b.string_literal) return false;
    if (a.string_literal) return !strcmp(g_cf.str_pool + a.bits, g_cf.str_pool + b.bits);
    return a.bits == b.bits;
}

static bool switch_statement(VParser *p) {
    vala_expect(p, '(', "'(' after switch");
    VExpr value = vala_rvalue(p, vala_expr(p));
    vala_expect(p, ')', "')' after switch value");
    bool string = vala_types_equal(value.type, VT(V_STRING));
    if (!string && !vala_is_enum(value.type) && (!vala_is_numeric(value.type) || vala_flags(value.type)))
        cf_die(vala_line(p), "Vala: switch requires an integer, enum, or string");

    uint16_t before = p->local_count;
    if (string && (value.owned_reference || value.managed_string)) {
        VExpr owner = {.type = value.type, .place = V_SLOT, .wire = vala_slot(p, value.type),
                       .managed_string = true};
        vala_assign(p, owner, value, true);
        local(p, (CfStr){0}, owner, true);
        value = vala_rvalue(p, owner);
    }

    bool reaches_end = false;
    uint32_t dispatch = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
    uint32_t fallback = end, cases = UINT32_MAX;
    VLoop scope = {.parent = p->loop, .error_scope = p->error_scope, .locals = p->local_count, .next = UINT32_MAX,
                   .end = end, .has_break = &reaches_end};
    p->loop = &scope;
    vala_branch(p, OP_JMP, V_NONE, dispatch);
    vala_expect(p, '{', "'{' after switch");
    while (vala_kind(p) != '}') {
        if (!switch_label(p)) cf_die(vala_line(p), "Vala: expected case or default");
        uint32_t body = cf_new_label(vala_line(p));
        do {
            if (vala_take_word(p, CF_STR_LIT("case"))) {
                VConstant match = vala_constant_expression(p, value.type);
                VUnit *u = p->unit;
                for (uint32_t i = cases; i != UINT32_MAX; i = u->cases[i].next) {
                    if (identical_case(match, u->cases[i].value))
                        cf_die(vala_line(p), "Vala: duplicate switch case");
                }
                u->cases = vala_grow(u->cases, &u->case_capacity, sizeof(*u->cases), u->case_count + 1);
                u->cases[u->case_count] = (VCase){.value = match, .label = body, .next = cases};
                cases = (uint32_t)u->case_count++;
            } else {
                p->pos++;
                if (fallback != end) cf_die(vala_line(p), "Vala: duplicate switch default");
                fallback = body;
            }
            vala_expect(p, ':', "':' after switch label");
        } while (switch_label(p));
        vala_branch(p, OP_LABEL, V_NONE, body);
        bool flows = true;
        while (vala_kind(p) != '}' && !switch_label(p)) {
            if (vala_kind(p) == V_EOF) cf_die(vala_line(p), "Vala: unterminated switch");
            flows = statement(p) && flows;
        }
        if (flows) {
            reaches_end = true;
            release_locals(p, scope.locals);
            vala_branch(p, OP_JMP, V_NONE, end);
        }
        p->local_count = scope.locals;
    }
    p->pos++;
    p->loop = scope.parent;
    vala_branch(p, OP_LABEL, V_NONE, dispatch);
    for (uint32_t i = cases; i != UINT32_MAX; i = p->unit->cases[i].next) {
        VCase item = p->unit->cases[i];
        uint16_t matches = vala_equal(p, value, vala_constant(p, item.value));
        vala_branch(p, OP_BRNZ, matches, item.label);
    }
    vala_branch(p, OP_JMP, V_NONE, fallback);
    vala_branch(p, OP_LABEL, V_NONE, end);
    release_locals(p, before);
    p->local_count = before;
    return reaches_end || fallback == end;
}

static bool lock_statement(VParser *p, bool acquire) {
    if (p->async) cf_die(vala_line(p), "Vala: locks in async methods are unsupported");
    if (vala_posix_profile() || p->record == V_NO_RECORD ||
        (!p->unit->records[p->record].gobject && !p->unit->records[p->record].fundamental))
        cf_die(vala_line(p), "Vala: lock and unlock require a non-compact class in the GObject profile");
    vala_expect(p, '(', "'(' after lock or unlock");
    uint32_t first = p->pos, close = closing_paren(p->unit, first - 1), last = close;
    if (!close) cf_die(vala_line(p), "Vala: unterminated lock operand");
    trim_lock_parens(p->unit, &first, &last);
    if (!lock_member_token(p->unit, first, last))
        cf_die(vala_line(p), "Vala: a lock operand must be a field or property");
    CfStr name = p->unit->tokens[last - 1].text;
    VType self_type = VT(TY_STRUCT_BASE + p->record);
    VExpr owner = vala_value(self_type, p->self);
    const VField *field = NULL;
    if (last - first > 1) {
        p->pos = first;
        VType class_type = vala_type(p, false);
        if (p->pos == last - 2 && vala_is_class(p, class_type))
            field = vala_qualified_field(p, class_type.base - TY_STRUCT_BASE, name);
        if (field) {
            owner = vala_value(class_type, V_NONE);
        } else {
            p->pos = first;
            uint32_t limit = p->member_limit;
            p->member_limit = last - 2;
            owner = vala_expr(p);
            if (p->pos != last - 2) cf_die(vala_line(p), "Vala: expected a lockable member");
            p->member_limit = limit;
        }
    } else {
        for (uint16_t i = 0; i < p->local_count; i++)
            if (cf_str_eq(name, p->locals[i].name))
                cf_die(vala_line(p), "Vala: a local variable cannot be locked");
    }
    if (!vala_is_subtype(p, owner.type, self_type))
        cf_die(vala_line(p), "Vala: a lock requires an instance of the current class");
    if (!field) field = vala_field(p, owner.type.base - TY_STRUCT_BASE, name);
    if (!field || field->record != p->record || !field->locked || field->class_member)
        cf_die(vala_line(p), "Vala: only members of the current class can be locked");
    p->pos = close + 1;
    bool scoped = acquire && vala_kind(p) != ';';
    uint16_t before = p->local_count;
    if (owner.wire == V_NONE && !field->static_member)
        cf_die(vala_line(p), "Vala: a lock on an instance member requires a receiver");
    owner = vala_rvalue(p, owner);
    if (scoped && owner.wire != V_NONE && owner.wire != p->self) {
        owner = vala_own(p, owner);
        local(p, (CfStr){0}, owner, true);
    } else if (owner.owned_reference) {
        if (!scoped) cf_die(vala_line(p), "Vala: unscoped locks require a named instance");
        local(p, (CfStr){0}, owner, true);
    }
    uint16_t mutex = vala_field_mutex(p, field, owner.wire);
    vala_mutex_call(p, mutex, acquire ? "g_rec_mutex_lock" : "g_rec_mutex_unlock");
    if (!scoped) {
        vala_expect(p, ';', "';' after lock or unlock");
        return true;
    }
    local(p, (CfStr){0}, vala_value(VP(TY_VOID), mutex), false)->unlock = true;
    bool flows = scoped_statement(p);
    if (flows) release_locals(p, before);
    p->local_count = before;
    return flows;
}

static bool statement_inner(VParser *p) {
    if (vala_kind(p) == '{') {
        uint16_t before = p->local_count;
        bool flows = block(p);
        if (flows) release_locals(p, before);
        p->local_count = before;
        return flows;
    }
    if (vala_take(p, ';')) return true;
    if ((g_cf.cli_flags & CLI_CHECKED_VIEWS) && vala_take_checked_idle(p, p->function)) {
        vala_async_checked_idle(p);
        return true;
    }
    if (vala_at_word(p, CF_STR_LIT("yield")) && p->unit->tokens[p->pos + 1].kind == ';') {
        vala_async_pause(p);
        p->pos += 2;
        return true;
    }
    if (vala_take_word(p, CF_STR_LIT("lock"))) return lock_statement(p, true);
    if (vala_take_word(p, CF_STR_LIT("unlock"))) return lock_statement(p, false);
    if (vala_take_word(p, CF_STR_LIT("try"))) return try_statement(p);
    if (vala_take_word(p, CF_STR_LIT("throw"))) {
        if (vala_posix_profile()) cf_die(vala_line(p), "Vala: throw is not supported in the POSIX profile");
        VExpr error = vala_expr(p);
        if (!vala_is_error(p, error.type)) cf_die(vala_line(p), "Vala: throw requires an error");
        VErrorSpec effect = {.domain = error.type.base - TY_STRUCT_BASE};
        if (error.error_code) effect.code = p->unit->constants[error.error_code - 1].name;
        vala_check_error_effect(p, effect);
        vala_expect(p, ';', "';' after throw");
        error = vala_own(p, error);
        if (error.type.nullable) vala_abort_unless(p, error.wire);
        vala_raise(p, error);
        return false;
    }
    if (vala_take_word(p, CF_STR_LIT("return"))) {
        if (p->inside_finally) cf_die(vala_line(p), "Vala: jump out of finally block is not permitted");
        VType type = p->function->result;
        VExpr value = vala_kind(p) == ';' ? vala_value(VT(TY_VOID), V_NONE) : vala_expected_expr(p, type);
        vala_expect(p, ';', "';' after return");
        emit_return(p, value);
        return false;
    }
    if (vala_take_word(p, CF_STR_LIT("if"))) {
        uint32_t otherwise = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, condition(p), otherwise);
        bool yes = scoped_statement(p);
        if (vala_take_word(p, CF_STR_LIT("else"))) {
            uint32_t end = cf_new_label(vala_line(p));
            if (yes) vala_branch(p, OP_JMP, V_NONE, end);
            vala_branch(p, OP_LABEL, V_NONE, otherwise);
            bool no = scoped_statement(p);
            if (yes) vala_branch(p, OP_LABEL, V_NONE, end);
            return yes || no;
        }
        vala_branch(p, OP_LABEL, V_NONE, otherwise);
        return true;
    }
    if (vala_take_word(p, CF_STR_LIT("while"))) {
        uint32_t start = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
        vala_branch(p, OP_LABEL, V_NONE, start);
        vala_branch(p, OP_BRZ, condition(p), end);
        loop_body(p, start, end);
        vala_branch(p, OP_JMP, V_NONE, start);
        vala_branch(p, OP_LABEL, V_NONE, end);
        return true;
    }
    if (vala_take_word(p, CF_STR_LIT("do"))) {
        uint32_t start = cf_new_label(vala_line(p)), next = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
        vala_note_loop_test(p, next);
        vala_branch(p, OP_LABEL, V_NONE, start);
        loop_body(p, next, end);
        vala_branch(p, OP_LABEL, V_NONE, next);
        if (!vala_take_word(p, CF_STR_LIT("while"))) cf_die(vala_line(p), "Vala: expected 'while' after do body");
        vala_branch(p, OP_BRNZ, condition(p), start);
        vala_expect(p, ';', "';' after do-while");
        vala_branch(p, OP_LABEL, V_NONE, end);
        return true;
    }
    if (vala_take_word(p, CF_STR_LIT("for"))) {
        for_statement(p);
        return true;
    }
    if (vala_take_word(p, CF_STR_LIT("foreach"))) {
        foreach_statement(p);
        return true;
    }
    if (vala_take_word(p, CF_STR_LIT("switch"))) return switch_statement(p);
    bool stop = vala_take_word(p, CF_STR_LIT("break"));
    if (stop || vala_take_word(p, CF_STR_LIT("continue"))) {
        const VLoop *scope = p->loop;
        while (scope && !stop && scope->next == UINT32_MAX) scope = scope->parent;
        if (!scope) cf_die(vala_line(p), p->inside_finally ?
            "Vala: jump out of finally block is not permitted" : "Vala: loop control outside a loop or switch");
        vala_expect(p, ';', "';' after loop control");
        if (stop && scope->has_break) *scope->has_break = true;
        unwind_locals(p, scope->error_scope, scope->locals);
        vala_branch(p, OP_JMP, V_NONE, stop ? scope->end : scope->next);
        return false;
    }
    bool flows = true;
    bool function = false;
    if (!declaration(p, &function)) {
        VExpr value = vala_expr(p);
        flows = !value.never_returns;
        vala_discard(p, value);
    }
    if (!function) vala_expect(p, ';', "';' after statement");
    return flows;
}

static bool statement(VParser *p) {
    vala_enter(p);
    bool flows = statement_inner(p);
    p->depth--;
    return flows;
}

static uint32_t object_chain_position(VParser *p) {
    if (!p->unit->records[p->record].gobject) return p->pos;
    const VToken *tokens = p->unit->tokens;
    unsigned depth = 0;
    for (uint32_t i = p->pos; i < p->function->body_end; i++) {
        if (!depth && vala_word(tokens[i], CF_STR_LIT("Object")) && tokens[i + 1].kind == '(' &&
            (i == p->pos || tokens[i - 1].kind == ';' || tokens[i - 1].kind == '}'))
            return i;
        switch (tokens[i].kind) {
        case '{': case '(': case '[': case V_TEMPLATE: depth++; break;
        case '}': case ')': case ']': case V_TEMPLATE_END:
            if (!depth) return p->pos;
            depth--;
            break;
        default: break;
        }
    }
    return p->pos;
}

static VExpr parameter(VParser *p, VType type) {
    return (VExpr){.type = type, .place = V_SLOT, .wire = vala_slot(p, type), .length = V_NONE};
}

static void lower_function(VParser *p, VFunction *fn, bool wrapper) {
    p->function = fn;
    p->error_scope = p->finally_boundary = NULL;
    p->temporaries = NULL;
    p->inside_finally = p->constructor_object = false;
    p->yielding = false;
    p->space = fn->space;
    p->record = fn->record;
    p->class_context = fn->class_block || fn->class_method;
    p->specialization = fn->specialization;
    p->constructor_generics = NULL;
    p->pos = wrapper ? (fn->requires ? fn->requires : fn->ensures) : fn->body;
    p->local_count = 0;
    p->unit->assignment_count = 0;
    if (wrapper || fn->expression_body || fn->automatic_accessor) {
        memset(p->address_taken, 0, sizeof(p->address_taken));
        memset(p->captured_names, 0, sizeof(p->captured_names));
    } else {
        find_address_taken(p);
    }
    IPCore scratch = {0};
    IPCore *core = p->core = fn->external ? &scratch :
        &g_cf.cores[wrapper ? fn->contract_core - 1 : fn->async ? fn->async_resume : fn->core];
    size_t contract_calls = p->unit->contract_call_count;
    if (g_cf.cli_flags & CLI_CHECKED_VIEWS) {
        core->has_checked_memory = true;
        core->checked_scalar_inline = true;
        core->no_inline = true;
    }
    core->start_node = g_cf.node_count;
    VAsyncState async = {0};
    VExpr result = {0}, self = {0};
    if (fn->async && !fn->external) {
        vala_async_enter(p, &async);
        for (uint8_t i = 0; i < fn->count; i++) {
            const VParam *param = &p->unit->params[fn->params + i];
            bool output = param->mode == V_OUT;
            VType type = param->type;
            if (output) type.stars--;
            VExpr value = vala_async_parameter(p, type);
            if (output) {
                value.assignment_out = true;
                value.assignment_local = p->local_count + 1;
            }
            local(p, param->name, value, !output && vala_owns_field(p, value.type));
            if (output) vala_note_assignment(p, value, V_ASSIGN_RESET);
        }
        /* The entry and finish thunks use the prefix of the frame for the
         * declared parameters. Allocate box slots after that prefix. */
        for (uint8_t i = 0; i < fn->count; i++) {
            VLocal *binding = &p->locals[i];
            VExpr source = binding->value;
            if (!captured_local(p, binding->name)) continue;
            if (source.assignment_out) cf_die(vala_line(p), "Vala: cannot capture an out parameter");
            VExpr target = vala_async_box(p, source.type);
            source.owned_reference = binding->owns;
            vala_assign(p, target, source, true);
            binding->value = target;
            binding->owns_box = true;
        }
        goto body;
    }
    if (vala_is_struct(p, fn->result) || vala_delegate_has_target(p, fn->result))
        result = parameter(p, VP(TY_VOID));
    if (fn->receiver) {
        VType type = vala_record_type(p, fn->record);
        self = parameter(p, vala_is_enum(type) ? type : VP(TY_VOID));
    }
    uint16_t generic_slots[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
    uint16_t generic_metadata[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
    unsigned generic_count = fn->class_constructor ? p->unit->records[fn->record].type_param_count : 0;
    for (unsigned i = 0; i < generic_count * V_GENERIC_WORDS; i++) {
        VType type = i % V_GENERIC_WORDS == V_GENERIC_TYPE ? vala_gtype() : VP(TY_VOID);
        generic_slots[i] = parameter(p, type).wire;
    }
    /* All incoming slot numbers must precede locals and temporaries. */
    uint16_t argc = V_NONE;
    if (fn->entry && fn->count) argc = parameter(p, VT(TY_I32)).wire;
    for (uint8_t i = 0; i < fn->count; i++) {
        VParam *param = &p->unit->params[fn->params + i];
        VExpr value = parameter(p, param->type);
        if (vala_is_compact(p, value.type) && !param->owned_value) value.type.unowned = true;
        if (value.type.base == V_TYPE_PARAMETER && !param->owned_value) value.type.unowned = true;
        if (param->type.array) {
            VType length_type = param->mode == V_IN ? VT(TY_I32) : VP(TY_I32);
            for (unsigned j = 0; j < param->type.array; j++)
                value.lengths[j] = fn->entry ? argc : parameter(p, length_type).wire;
        }
        else if (vala_delegate_has_target(p, value.type))
            value.length = parameter(p, VP(TY_VOID)).wire;
        value.managed_string = vala_owns_string(value.type);
        value.managed_array = param->owned_array;
        local(p, param->name, value, value.managed_string || value.managed_array || vala_owns_class(p, value.type) ||
              vala_owns_value_box(value.type) || vala_owns_parameter(value.type) ||
              vala_delegate_has_target(p, value.type));
    }
    uint16_t result_slots[V_MAX_ARRAY_RANK];
    for (unsigned i = 0; i < fn->result.array; i++) result_slots[i] = parameter(p, VP(TY_I32)).wire;
    VType error_pointer = {.base = TY_VOID, .stars = 2};
    uint16_t context = fn->closure_context ? vala_read_parameter(p, VP(TY_VOID)) : V_NONE;
    p->error_out = fn->error_count ? vala_read_parameter(p, error_pointer) : V_NONE;
    VExpr contract_result;
    bool has_contract_result = fn->external && fn->ensures && !fn->ctor &&
                               !vala_types_equal(fn->result, VT(TY_VOID));
    if (has_contract_result) {
        contract_result = parameter(p, fn->result);
        for (unsigned i = 0; i < fn->result.array; i++)
            contract_result.lengths[i] = vala_read_parameter(p, VT(TY_I32));
    }
    p->self = fn->receiver ? vala_rvalue(p, self).wire : V_NONE;
    for (unsigned i = 0; i < generic_count * V_GENERIC_WORDS; i++) {
        VType type = i % V_GENERIC_WORDS == V_GENERIC_TYPE ? vala_gtype() : VP(TY_VOID);
        generic_metadata[i] = vala_rvalue(p, (VExpr){.type = type, .place = V_SLOT, .wire = generic_slots[i]}).wire;
    }
    if (generic_count) p->constructor_generics = generic_metadata;
    if (p->class_context) {
        p->class_self = p->self;
        p->self = V_NONE;
    }
    p->result = result.place == V_SLOT ? vala_rvalue(p, result).wire : V_NONE;
    for (unsigned i = 0; i < fn->result.array; i++)
        p->result_lengths[i] = vala_rvalue(p, (VExpr){.type = VP(TY_I32), .place = V_SLOT,
                                                    .wire = result_slots[i]}).wire;
    for (uint8_t i = 0; i < fn->count; i++) {
        VLocal *binding = &p->locals[i];
        const VParam *param = &p->unit->params[fn->params + i];
        VExpr value = binding->value;
        value.owned_reference = param->owned_value || param->owned_array;
        if (param->mode != V_IN) {
            VType pointee = value.type;
            pointee.stars--;
            enum VParamMode mode = p->unit->params[fn->params + i].mode;
            VExpr incoming = vala_rvalue(p, value);
            uint16_t address = incoming.wire;
            if (mode == V_OUT) {
                binding->out_parameter = address;
                memcpy(binding->out_lengths, incoming.lengths, pointee.array * sizeof(*incoming.lengths));
                binding->owns = vala_owns_field(p, pointee);
                uint32_t size = vala_field_size(p, pointee), align = vala_align(p, pointee);
                address = vala_stack(p, size, align);
                vala_copy(p, address, V_NONE, size, align);
            }
            binding->value = (VExpr){.type = pointee, .place = V_MEMORY, .wire = address,
                                    .managed_string = vala_owns_string(pointee),
                                    .managed_array = pointee.array && !pointee.unowned,
                                    .inline_array_length = pointee.array && mode == V_OUT,
                                    .assignment_out = mode == V_OUT,
                                    .assignment_local = mode == V_OUT ? i + 1 : 0};
            memcpy(binding->value.lengths, incoming.lengths, pointee.array * sizeof(*incoming.lengths));
            vala_note_assignment(p, binding->value, V_ASSIGN_RESET);
        } else if (captured_local(p, binding->name)) {
            if (value.type.base == V_TYPE_PARAMETER)
                cf_die(vala_line(p), "Vala: capturing a type-parameter value is unsupported");
            if (vala_is_compact(p, value.type) && vala_can_retain_class(p, value.type))
                value.type.unowned = p->unit->params[fn->params + i].type.unowned;
            if (value.type.array && !fn->entry && !param->owned_array)
                value.type.unowned = true;
            VExpr storage = vala_box(p, value.type);
            vala_assign(p, storage, value, true);
            binding->value = storage;
            binding->owns_box = true;
        } else if (value.type.array && (fn->entry || backs_memory(p, binding->name))) {
            VExpr source = vala_rvalue(p, value);
            if (fn->entry) {
                /* Process argv points into storage supplied by the operating system. */
                value.managed_array = true;
                binding->owns = true;
            } else if (value.managed_array) {
                source.owned_reference = true;
            } else {
                value.type.unowned = true;
            }
            if (backs_memory(p, binding->name)) {
                value.place = V_MEMORY;
                value.inline_array_length = true;
                value.wire = vala_stack(p, vala_field_size(p, value.type), vala_align(p, value.type));
            }
            vala_assign(p, value, source, true);
            binding->value = value;
        } else if (vala_is_struct(p, value.type)) {
            VExpr storage = {.type = value.type, .place = V_MEMORY, .wire = vala_rvalue(p, value).wire};
            if (vala_owns_storage(p, value.type)) {
                storage.wire = vala_stack(p, vala_size(p, value.type), vala_align(p, value.type));
                vala_assign(p, storage, value, true);
                binding->owns = true;
            }
            binding->value = storage;
        } else if (!value.type.array && backs_memory(p, binding->name)) {
            VExpr storage = {.type = value.type, .place = V_MEMORY,
                             .wire = vala_stack(p, vala_size(p, value.type), vala_align(p, value.type)),
                             .managed_string = value.managed_string};
            vala_assign(p, storage, value, true);
            binding->value = storage;
        } else if (!param->owned_value && (vala_owns_value_box(value.type) || value.managed_string)) {
            vala_assign(p, value, value, true);
        } else if (!param->owned_value &&
                   (vala_owns_class(p, value.type) || vala_delegate_has_target(p, value.type))) {
            (void)vala_own(p, value);
        } else if ((vala_is_numeric(value.type) || vala_is_enum(value.type)) && !vala_flags(value.type) &&
                   vala_size(p, value.type) < 8) {
            VExpr raw = vala_value(VT(TY_I64), vala_rvalue(p, value).wire);
            vala_assign(p, value, vala_convert(p, raw, value.type, true), true);
        }
    }
    for (uint16_t i = 0; i < fn->capture_count; i++) {
        VCapture field = p->unit->captures[fn->captures + i];
        VExpr value = vala_value(field.type, V_NONE);
        if (field.boxed)
            value = vala_box_place(field.type, vala_load_pointer(p, context, (int32_t)field.offset));
        if (cf_str_eq(field.name, CF_STR_LIT("this"))) {
            p->self = vala_rvalue(p, value).wire;
            continue;
        }
        local(p, field.name, value, false)->constant = field.constant;
    }
body:;
    uint16_t receiver = p->self;
    if (fn->class_constructor && fn->requires) p->self = vala_int(p, 0);
    emit_contracts(p, fn->requires, NULL, true);
    p->self = receiver;
    if (fn->external) {
        /* There is no Vala body on which to enforce an extern contract. */
        emit_contracts(p, fn->ensures, has_contract_result ? &contract_result : NULL, false);
        g_cf.node_count = core->start_node;
        p->unit->contract_call_count = contract_calls;
        p->core = NULL;
        return;
    }
    bool flows = !fn->expression_body && !fn->automatic_accessor;
    if (wrapper) {
        VExpr args[MAX_CALL_ARGS];
        for (uint8_t i = 0; i < fn->count; i++) {
            const VParam *param = &p->unit->params[fn->params + i];
            VExpr value = p->locals[i].value;
            if (param->mode != V_IN) {
                VExpr storage = value;
                value = vala_value(param->type, value.wire);
                for (unsigned j = 0; j < storage.type.array; j++)
                    value.lengths[j] = vala_array_length_address(p, storage, j);
                value.argument_mode = param->mode;
                value.assignment_local = p->locals[i].value.assignment_local;
            }
            args[i] = value;
        }
        VExpr value = vala_dispatch_body(p, fn, vala_value(vala_record_type(p, fn->record), p->self),
                                         args, fn->count);
        emit_return(p, value);
        flows = false;
    } else if (fn->automatic_accessor) {
        const VField *field = &p->unit->fields[fn->accessor_field];
        VExpr storage = field->class_member ? vala_class_storage(p, field, p->class_self) :
                                             vala_field_storage(p, field, p->self);
        if (fn->setter) {
            const VFunction *origin = vala_dispatch_origin(p, fn);
            const VField *property = &p->unit->fields[origin->accessor_field];
            VExpr source = p->locals[0].value;
            uint32_t done = property->gproperty ? cf_new_label(vala_line(p)) : 0;
            if (property->gproperty) {
                uint16_t equal = storage.type.array ?
                    vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, vala_rvalue(p, storage).wire,
                              vala_rvalue(p, source).wire, V_NONE, 0) : vala_equal(p, storage, source);
                vala_branch(p, OP_BRNZ, equal, done);
            }
            if (source.managed_array) source = vala_move(p, source);
            vala_assign(p, storage, source, false);
            if (property->gproperty) {
                vala_notify_property(p, fn);
                vala_branch(p, OP_LABEL, V_NONE, done);
            }
            emit_return(p, vala_value(VT(TY_VOID), V_NONE));
        } else {
            emit_return(p, storage);
        }
    } else if (fn->expression_body) {
        VExpr value = vala_expected_expr(p, fn->result);
        if (vala_types_equal(fn->result, VT(TY_VOID))) {
            vala_discard(p, value);
            value = vala_value(VT(TY_VOID), V_NONE);
        }
        emit_return(p, value);
    } else if (fn->ctor && vala_is_class(p, VT(TY_STRUCT_BASE + fn->record))) {
        vala_expect(p, '{', "'{'");
        uint32_t chain = object_chain_position(p);
        uint16_t construction_type = p->self;
        p->self = V_NONE;
        while (p->pos < chain) {
            bool next = statement(p);
            flows = flows && next;
        }
        p->self = construction_type;
        vala_chain_constructor(p);
        if (generic_count) vala_store_generic_metadata(p, fn->record, p->self, generic_metadata);
        p->constructor_object = true;
        bool body_flows = block_body(p);
        flows = flows && body_flows;
    } else if (fn->main_block) {
        flows = true;
        while (vala_kind(p) != V_EOF) {
            bool next = statement(p);
            flows = flows && next;
        }
    } else {
        flows = block(p);
    }
    if (flows) {
        if (!fn->class_constructor && !vala_types_equal(fn->result, VT(TY_VOID))) {
            vala_note_fallthrough(p);
            vala_failed_precondition(p);
        } else {
            emit_return(p, vala_value(VT(TY_VOID), V_NONE));
        }
    }
    core->end_node = g_cf.node_count;
    vala_check_assignments(p);
    core->local_mem_bytes = (core->local_mem_bytes + 15u) & ~15u;
    if (fn->async) vala_async_leave(p);
    p->constructor_generics = NULL;
}

static bool references_name(VParser *p, uint32_t first, uint32_t end, CfStr name) {
    for (uint32_t i = first; i < end; i++) {
        const VToken *token = &p->unit->tokens[i];
        if (vala_word(*token, name) && token[-1].kind != '.') return true;
    }
    return false;
}

static bool lambda_uses_receiver(VParser *p, uint32_t body, uint32_t end, uint8_t count, uint32_t params) {
    if (p->self == V_NONE) return false;
    for (uint32_t i = body; i < end; i++) {
        const VToken *token = &p->unit->tokens[i];
        if (token->kind != V_ID || token[-1].kind == '.') continue;
        CfStr name = token->text;
        if (cf_str_eq(name, CF_STR_LIT("this")) || cf_str_eq(name, CF_STR_LIT("base"))) return true;
        bool shadowed = false;
        for (uint8_t j = 0; j < count; j++)
            shadowed |= cf_str_eq(name, p->unit->params[params + j].name);
        for (uint16_t j = 0; j < p->local_count; j++) shadowed |= cf_str_eq(name, p->locals[j].name);
        if (shadowed) continue;
        const VField *field = vala_field(p, p->record, name);
        if (field && !field->static_member) return true;
        if ((token[1].kind == '(' || token[1].kind == '[' || token[1].kind == '.') &&
            vala_find_signal(p, p->record, name).name.len) return true;
        bool async_call = token[1].kind == '.' && i + 3 < end && token[3].kind == '(' &&
            (vala_word(token[2], CF_STR_LIT("begin")) || vala_word(token[2], CF_STR_LIT("end")));
        if (token[1].kind != '(' && !async_call) continue;
        const VFunction *fn = vala_function(p, p->record, (CfStr){0}, name, false);
        if (fn && fn->receiver && (!async_call || fn->async)) return true;
    }
    return false;
}

static void skip_lambda_expression(VParser *p) {
    unsigned depth = 0, conditional = 0;
    for (;;) {
        int kind = vala_kind(p);
        if (kind == V_EOF || kind == ';') return;
        if (!depth) {
            if (kind == ')' || kind == ']' || kind == '}' || kind == ',') return;
            if (kind == '?') conditional++;
            if (kind == ':') {
                if (!conditional) return;
                conditional--;
            }
        }
        if (kind == '(' || kind == '[' || kind == '{' || kind == V_TEMPLATE) depth++;
        if (kind == ')' || kind == ']' || kind == '}' || kind == V_TEMPLATE_END) depth--;
        p->pos++;
    }
}

static const CfStr async_capture_name = CF_STR_LIT("<async continuation>");

VExpr vala_captured_async_callback(VParser *p) {
    for (uint16_t i = p->local_count; i; i--)
        if (cf_str_eq(p->locals[i - 1].name, async_capture_name)) return p->locals[i - 1].value;
    cf_die(vala_line(p), "Vala: missing captured async continuation");
}

CfStr vala_async_owner(const VParser *p) {
    if (!p->function) return (CfStr){0};
    return p->async ? p->function->name : p->function->async_owner;
}

unsigned vala_async_callback_tokens(const VToken *token, CfStr owner) {
    if (!owner.len) return 0;
    unsigned qualifier = vala_word(*token, CF_STR_LIT("this")) && token[1].kind == '.' ? 2 : 0;
    return vala_word(token[qualifier], owner) && token[qualifier + 1].kind == '.' &&
        vala_word(token[qualifier + 2], CF_STR_LIT("callback")) ? qualifier + 3 : 0;
}

static bool references_async_callback(VParser *p, uint32_t first, uint32_t end, CfStr owner) {
    if (!owner.len) return false;
    for (uint32_t i = first; i < end; i++)
        if (p->unit->tokens[i - 1].kind != '.' && vala_async_callback_tokens(&p->unit->tokens[i], owner))
            return true;
    return false;
}

static VExpr box_async_callback(VParser *p) {
    if (p->async) {
        VExpr resume = vala_async_resume_value(p);
        VExpr storage = vala_box(p, resume.type);
        vala_assign(p, storage, resume, true);
        return storage;
    }
    VExpr storage = vala_resolve_box(p, vala_captured_async_callback(p));
    vala_box_retain(p, storage.wire);
    return storage;
}

static uint16_t capture_closure(VParser *p, VFunction *fn, bool no_target, uint32_t body, uint32_t end) {
    VUnit *u = p->unit;
    uint32_t first = (uint32_t)u->capture_count;
    uint32_t boxes = 0;
    for (uint16_t i = p->local_count; i > 0; i--) {
        const VLocal *binding = &p->locals[i - 1];
        if (!references_name(p, body, end, binding->name)) continue;
        bool shadowed = false;
        for (uint8_t j = 0; j < fn->count; j++)
            shadowed |= cf_str_eq(binding->name, u->params[fn->params + j].name);
        for (size_t j = first; j < u->capture_count; j++)
            shadowed |= cf_str_eq(binding->name, u->captures[j].name);
        if (shadowed) continue;
        VCapture capture = {.name = binding->name, .type = binding->value.type, .constant = binding->constant};
        if (capture.type.base == V_VA_LIST)
            cf_die(vala_line(p), "Vala: a delegate cannot capture va_list");
        if (!capture.constant.type.base) {
            if (no_target)
                cf_die(vala_line(p), "Vala: a delegate without a target cannot capture '%.*s'", CF_STR_FMT(binding->name));
            vala_note_assignment(p, binding->value, V_ASSIGN_READ);
            if (!binding->value.boxed)
                cf_die(vala_line(p), "Vala: closure capture requires a local with shareable storage");
            capture.boxed = true;
            capture.offset = V_CLOSURE_PAYLOAD + boxes++ * cf_ptr_size();
        }
        u->captures = vala_grow(u->captures, &u->capture_capacity, sizeof(*u->captures), u->capture_count + 1);
        u->captures[u->capture_count++] = capture;
    }
    CfStr async_owner = vala_async_owner(p);
    uint16_t continuation_box = V_NONE;
    if (references_async_callback(p, body, end, async_owner)) {
        if (no_target)
            cf_die(vala_line(p), "Vala: capturing the async continuation requires a stateful delegate");
        VExpr storage = box_async_callback(p);
        continuation_box = storage.wire;
        VCapture resume = {.name = async_capture_name, .type = storage.type, .boxed = true,
                           .offset = V_CLOSURE_PAYLOAD + boxes++ * cf_ptr_size()};
        u->captures = vala_grow(u->captures, &u->capture_capacity, sizeof(*u->captures), u->capture_count + 1);
        u->captures[u->capture_count++] = resume;
    } else {
        async_owner = (CfStr){0};
    }
    uint16_t self_box = V_NONE;
    if (lambda_uses_receiver(p, body, end, fn->count, fn->params)) {
        VType self_type = vala_self_type(p);
        if (no_target || !vala_is_class(p, self_type))
            cf_die(vala_line(p), "Vala: capturing the receiver requires a stateful class delegate");
        VCapture self = {.name = CF_STR_LIT("this"), .type = self_type, .boxed = true,
                         .offset = V_CLOSURE_PAYLOAD + boxes++ * cf_ptr_size()};
        u->captures = vala_grow(u->captures, &u->capture_capacity, sizeof(*u->captures), u->capture_count + 1);
        u->captures[u->capture_count++] = self;
        VExpr storage = vala_box(p, self_type);
        vala_assign(p, storage, vala_value(self_type, p->self), true);
        self_box = storage.wire;
    }
    uint16_t context = V_NONE;
    if (boxes) {
        uint16_t destroy = vala_native_core(p, "capture_cleanup", 1);
        u->closure_cleanups = vala_grow(u->closure_cleanups, &u->closure_cleanup_capacity,
                                       sizeof(*u->closure_cleanups), u->closure_cleanup_count + 1);
        u->closure_cleanups[u->closure_cleanup_count++] =
            (VClosureCleanup){first, (uint32_t)u->capture_count, destroy};
        context = vala_closure_context(p, boxes * cf_ptr_size(), destroy, V_NONE);
        for (size_t i = first; i < u->capture_count; i++) {
            VCapture capture = u->captures[i];
            if (!capture.boxed) continue;
            if (cf_str_eq(capture.name, CF_STR_LIT("this"))) {
                vala_store_pointer(p, context, (int32_t)capture.offset, self_box);
                continue;
            }
            if (cf_str_eq(capture.name, async_capture_name)) {
                vala_store_pointer(p, context, (int32_t)capture.offset, continuation_box);
                continue;
            }
            for (uint16_t j = p->local_count; j > 0; j--) {
                const VLocal *binding = &p->locals[j - 1];
                if (!cf_str_eq(binding->name, capture.name)) continue;
                uint16_t box = vala_resolve_box(p, binding->value).wire;
                vala_box_retain(p, box);
                vala_store_pointer(p, context, (int32_t)capture.offset, box);
                break;
            }
        }
    }
    fn->captures = first;
    fn->capture_count = (uint16_t)(u->capture_count - first);
    fn->closure_context = boxes != 0;
    fn->async_owner = async_owner;
    return context;
}

static void declare_local_function(VParser *p, CfStr name, VType result, bool is_static) {
    VUnit *u = p->unit;
    uint16_t index = u->function_count;
    define_function(p, name, result, MOD_PRIVATE | MOD_LOCAL_FUNCTION | (is_static ? MOD_STATIC : 0),
                    false, (VAttributes){0}, 0);
    VFunction *fn = &u->functions[index];
    uint16_t context = capture_closure(p, fn, is_static, fn->body, fn->body_end);
    if (fn->closure_context) {
        IPCore *core = &g_cf.cores[fn->core];
        if (core->num_params == MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many function parameters");
        CType types[MAX_CALL_ARGS];
        memcpy(types, g_cf.param_types + core->param_offset, core->num_params * sizeof(*types));
        types[core->num_params] = vala_abi_type(VP(TY_VOID));
        core->param_offset = cf_reserve_param_types(++core->num_params);
        memcpy(g_cf.param_types + core->param_offset, types, core->num_params * sizeof(*types));
    }
    prepare_function_defaults(p, fn);

    if (u->delegate_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many delegate types");
    VType type = VT(V_DELEGATE_BASE + u->delegate_count);
    u->delegates[u->delegate_count++] = (VDelegate){
        .local_function = index + 1, .result = result, .params = fn->params, .count = fn->count,
        .target_index = fn->count, .enclosing = V_NO_RECORD, .no_target = is_static,
    };
    VExpr value = vala_value(type, vala_core_pointer(p, fn->core));
    if (context != V_NONE) vala_store_pointer(p, context, V_CLOSURE_ENTRY, value.wire);
    value.length = context;
    value.owned_reference = fn->closure_context;
    bool boxed = captured_local(p, name);
    VExpr storage;
    if (p->async) {
        storage = boxed ? vala_async_box(p, type) : vala_async_local(p, type);
    } else if (boxed) {
        storage = vala_box(p, type);
    } else {
        storage = (VExpr){.type = type, .place = V_SLOT, .wire = vala_slot(p, type), .length = V_NONE};
        if (!is_static) storage.length = vala_slot(p, VP(TY_VOID));
    }
    vala_assign(p, storage, value, true);
    local(p, name, storage, !is_static)->owns_box = boxed;
}

VExpr vala_lambda(VParser *p, VType type) {
    vala_require_runtime(p);
    if (!vala_is_delegate(type)) cf_die(vala_line(p), "Vala: lambda requires a delegate type");
    const VDelegate *delegate = &p->unit->delegates[type.base - V_DELEGATE_BASE];
    bool parens = vala_take(p, '(');
    uint32_t params = (uint32_t)p->unit->param_count;
    for (uint8_t i = 0; i < delegate->count; i++) {
        VParam param = p->unit->params[delegate->params + i];
        bool omitted = vala_kind(p) == (parens ? ')' : V_LAMBDA);
        CfStr name = {0};
        if (omitted) {
            if (param.mode != V_IN)
                cf_die(vala_line(p), "Vala: lambda cannot omit a ref or out parameter");
        } else {
            if (i) vala_expect(p, ',', "',' between lambda parameters");
            if (vala_arg_mode(p) != param.mode)
                cf_die(vala_line(p), "Vala: lambda ref/out parameter does not match the delegate signature");
            name = vala_name(p);
        }
        p->unit->params = vala_grow(p->unit->params, &p->unit->param_capacity,
                                   sizeof(*p->unit->params), p->unit->param_count + 1);
        param.name = name;
        p->unit->params[p->unit->param_count++] = param;
    }
    if (parens) vala_expect(p, ')', "')' after lambda parameters");
    vala_expect(p, V_LAMBDA, "'=>' after lambda parameters");
    uint32_t body = p->pos;
    bool expression_body = vala_kind(p) != '{';
    if (expression_body) skip_lambda_expression(p);
    else skip_block(p);
    VUnit *u = p->unit;
    VFunction fn = {
        .name = CF_STR_LIT("<lambda>"), .errors = delegate->errors, .error_count = delegate->error_count,
        .space = p->space, .record = p->record, .result = delegate->result, .params = params,
        .count = delegate->count, .body = body, .expression_body = expression_body,
        .specialization = p->specialization,
    };
    uint16_t context = capture_closure(p, &fn, delegate->no_target, body, p->pos);
    if (u->function_count == V_MAX_FUNCTIONS) cf_die(vala_line(p), "Vala: too many functions");
    const IPCore *local_signature = NULL;
    uint8_t abi_count = delegate->count;
    if (delegate->local_function) {
        const VFunction *original = &u->functions[delegate->local_function - 1];
        local_signature = &g_cf.cores[original->core];
        abi_count = local_signature->num_params - original->closure_context;
    }
    if (abi_count + fn.closure_context + (delegate->error_count != 0) > MAX_CALL_ARGS)
        cf_die(vala_line(p), "Vala: too many lambda parameters");
    uint16_t core = vala_native_core(p, "lambda", abi_count + fn.closure_context + (delegate->error_count != 0));
    IPCore *native = &g_cf.cores[core];
    native->ret_type = local_signature ? local_signature->ret_type : vala_abi_type(delegate->result);
    if (local_signature) {
        memcpy(g_cf.param_types + native->param_offset, g_cf.param_types + local_signature->param_offset,
               abi_count * sizeof(*g_cf.param_types));
    } else {
        for (uint8_t i = 0; i < delegate->count; i++)
            g_cf.param_types[native->param_offset + i] = vala_abi_type(p->unit->params[params + i].type);
    }
    if (delegate->error_count)
        g_cf.param_types[native->param_offset + native->num_params - 1] = (CType){.base = TY_VOID, .ptr_depth = 2};
    fn.core = core;
    u->functions[u->function_count++] = fn;
    VExpr value = vala_value(type, vala_core_pointer(p, core));
    if (context != V_NONE) vala_store_pointer(p, context, V_CLOSURE_ENTRY, value.wire);
    value.length = context;
    value.owned_reference = fn.closure_context;
    return value;
}

static VExpr capture_place(VCapture capture, uint16_t environment) {
    return (VExpr){.type = capture.type, .wire = environment, .place = V_MEMORY,
                   .offset = (int32_t)capture.offset, .read_only = true};
}

static VExpr connect_signal_callback(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail, bool after,
                                     uint16_t callback, uint16_t context, uint16_t destroy, bool object_target) {
    VType handler_id = VT(cf_long_size() == 4 ? TY_U32 : TY_U64);
    VType ptr = VP(TY_VOID);
    VBinding connect = {.path = "connect", .symbol = object_target ? "g_signal_connect_object" : "g_signal_connect_data",
        .result = handler_id, .params = {ptr, VT(V_STRING), ptr, ptr},
        .count = object_target ? 5 : 6, .flags = V_BIND_GOBJECT};
    VExpr args[MAX_CALL_ARGS] = {
        vala_value(ptr, vala_rvalue(p, receiver).wire), vala_signal_name(p, signal, detail),
        vala_value(ptr, vala_core_pointer(p, callback)), vala_value(ptr, context),
    };
    if (!object_target) {
        connect.params[4] = ptr;
        args[4] = vala_value(ptr, destroy == V_NONE ? vala_int(p, 0) : vala_core_pointer(p, destroy));
    }
    connect.params[connect.count - 1] = VT(TY_U32);
    args[connect.count - 1] = vala_value(VT(TY_U32), vala_int(p, after));
    VExpr result = vala_call_binding(p, &connect, args, connect.count);
    vala_discard(p, receiver);
    return result;
}

static VSignalReference signal_method_reference(VParser *p, uint32_t end) {
    VSignalReference reference = {.end = end};
    VSignalReference *saved = p->signal_reference;
    p->signal_reference = &reference;
    (void)vala_expected_expr(p, VT(TY_VOID));
    p->signal_reference = saved;
    vala_expect(p, ')', "')' after signal handler");
    if (!reference.method) cf_die(vala_line(p), "Vala: expected a named signal handler");
    if (reference.method->receiver &&
        (reference.receiver.wire == V_NONE || !vala_is_gobject(p, reference.receiver.type)))
        cf_die(vala_line(p), "Vala: bound signal handlers need a GObject instance");
    return reference;
}

static VExpr connect_signal_method(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail, bool after,
                                   uint32_t end) {
    VSignalReference reference = signal_method_reference(p, end);
    uint16_t method = vala_signal_method(p, signal, &reference);
    VExpr target = reference.receiver;
    bool bound = reference.method->receiver;
    uint16_t data = bound ? target.wire : vala_int(p, 0);
    VExpr result = connect_signal_callback(p, receiver, signal, detail, after, method, data, V_NONE, bound);
    vala_discard(p, target);
    return result;
}

VExpr vala_disconnect_signal(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail) {
    uint32_t open = p->pos;
    vala_expect(p, '(', "'(' after disconnect");
    VSignalReference reference = signal_method_reference(p, closing_paren(p->unit, open));
    uint16_t method = vala_signal_method(p, signal, &reference);
    vala_disconnect_signal_method(p, receiver, signal, detail, method, reference.receiver);
    return vala_value(VT(TY_VOID), V_NONE);
}

VExpr vala_connect_signal(VParser *p, VExpr receiver, VExpr sender, VNativeSignal signal, VExpr detail, bool after) {
    vala_require_runtime(p);
    VUnit *u = p->unit;
    uint32_t open = p->pos;
    vala_expect(p, '(', "'(' after connect");
    if (!vala_lambda_start(p)) return connect_signal_method(p, receiver, signal, detail, after, closing_paren(u, open));
    bool parens = vala_take(p, '(');
    uint8_t count = 0;
    CfStr names[MAX_CALL_ARGS];
    if (!parens || vala_kind(p) != ')') {
        do {
            if (count > signal.count) cf_die(vala_line(p), "Vala: too many signal handler parameters");
            names[count++] = vala_name(p);
        } while (parens && vala_take(p, ','));
    }
    if (parens) vala_expect(p, ')', "')' after signal handler parameters");
    bool has_sender = count == signal.count + 1;
    CfStr sender_parameter = has_sender ? names[0] : (CfStr){0};
    count -= has_sender;
    uint32_t params = (uint32_t)u->param_count;
    u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + signal.count);
    for (uint8_t i = 0; i < signal.count; i++) {
        VType type = u->params[signal.params + i].type;
        CfStr name = i < count ? names[i + has_sender] : (CfStr){0};
        u->params[u->param_count++] = (VParam){.name = name, .type = type};
    }
    vala_expect(p, V_LAMBDA, "'=>' in signal callback");
    uint32_t body = p->pos;
    bool expression_body = vala_kind(p) != '{';
    if (expression_body) skip_lambda_expression(p);
    else skip_block(p);
    uint32_t end = p->pos;
    vala_expect(p, ')', "')' after callback");

    uint32_t data_size = 0;
    uint32_t first = (uint32_t)u->capture_count;
    for (uint16_t i = p->local_count; i > 0; i--) {
        VLocal *local_var = &p->locals[i - 1];
        if (!references_name(p, body, end, local_var->name)) continue;
        bool shadowed = has_sender && cf_str_eq(local_var->name, sender_parameter);
        for (uint8_t j = 0; j < count; j++) shadowed |= cf_str_eq(local_var->name, u->params[params + j].name);
        for (size_t j = first; j < u->capture_count; j++)
            shadowed |= cf_str_eq(local_var->name, u->captures[j].name);
        if (shadowed) continue;
        VExpr value = local_var->value;
        VType type = value.type;
        VCapture capture = {.name = local_var->name, .type = type, .offset = data_size,
                            .constant = local_var->constant, .boxed = value.boxed};
        if (type.base == V_VA_LIST)
            cf_die(vala_line(p), "Vala: a signal closure cannot capture va_list");
        if (!capture.constant.type.base) {
            if ((!capture.boxed && (type.array || vala_is_delegate(type) || vala_is_struct(p, type) ||
                                    type.base == V_STRING)) ||
                (vala_is_compact(p, type) && !vala_can_retain_class(p, type)) ||
                type.stars ||
                (value.place == V_MEMORY && !value.read_only && !value.boxed))
                cf_die(vala_line(p), "Vala: unsupported capture of '%.*s'", CF_STR_FMT(local_var->name));
            /* GObject supplies the sender, so this capture can avoid a reference cycle. */
            capture.sender = value.wire == sender.wire && value.place == sender.place &&
                             value.offset == sender.offset && vala_types_equal(type, sender.type);
            if (capture.sender) capture.boxed = false;
            if (!capture.boxed && !value.boxed) local_var->value.read_only = true;
            if (!capture.sender) data_size += 8;
        }
        u->captures = vala_grow(u->captures, &u->capture_capacity, sizeof(*u->captures), u->capture_count + 1);
        u->captures[u->capture_count++] = capture;
    }

    CfStr async_owner = vala_async_owner(p);
    uint16_t continuation_box = V_NONE;
    if (references_async_callback(p, body, end, async_owner)) {
        VExpr storage = box_async_callback(p);
        continuation_box = storage.wire;
        u->captures = vala_grow(u->captures, &u->capture_capacity, sizeof(*u->captures), u->capture_count + 1);
        u->captures[u->capture_count++] = (VCapture){.name = async_capture_name, .type = storage.type,
                                                     .boxed = true, .offset = data_size};
        data_size += 8;
    } else {
        async_owner = (CfStr){0};
    }

    if (lambda_uses_receiver(p, body, end, count, params)) {
        VType type = vala_record_type(p, p->record);
        if (!vala_is_class(p, type))
            cf_die(vala_line(p), "Vala: a signal closure requires a class receiver");
        bool same_sender = sender.wire == p->self && sender.place == V_VALUE;
        VCapture capture = {.name = CF_STR_LIT("this"), .type = type, .offset = data_size, .sender = same_sender};
        if (!same_sender) data_size += 8;
        u->captures = vala_grow(u->captures, &u->capture_capacity, sizeof(*u->captures), u->capture_count + 1);
        u->captures[u->capture_count++] = capture;
    }
    uint16_t context = data_size ? vala_allocate(p, data_size) : vala_int(p, 0);
    for (size_t i = first; i < u->capture_count; i++) {
        VCapture capture = u->captures[i];
        if (capture.sender || capture.constant.type.base) continue;
        if (cf_str_eq(capture.name, async_capture_name)) {
            vala_store_pointer(p, context, (int32_t)capture.offset, continuation_box);
            continue;
        }
        if (cf_str_eq(capture.name, CF_STR_LIT("this"))) {
            vala_assign(p, capture_place(capture, context), vala_value(capture.type, p->self), true);
            continue;
        }
        for (uint16_t j = p->local_count; j > 0; j--) {
            const VLocal *local_var = &p->locals[j - 1];
            if (!cf_str_eq(local_var->name, capture.name)) continue;
            if (capture.boxed) {
                uint16_t box = vala_resolve_box(p, local_var->value).wire;
                vala_box_retain(p, box);
                vala_store_pointer(p, context, (int32_t)capture.offset, box);
            } else {
                vala_assign(p, capture_place(capture, context), local_var->value, true);
            }
            break;
        }
    }

    uint16_t callback = vala_native_core(p, "signal", vala_signal_arity(u, signal) + 2);
    vala_signal_signature(u, signal, &g_cf.cores[callback]);
    uint16_t destroy = data_size ? vala_native_core(p, "signal_destroy", 2) : V_NONE;
    u->closures = vala_grow(u->closures, &u->closure_capacity, sizeof(*u->closures), u->closure_count + 1);
    u->closures[u->closure_count++] = (VSignalClosure){
        .space = p->space, .body = body, .body_end = end, .captures = first, .record = p->record,
        .count = (uint32_t)u->capture_count - first, .callback = callback, .destroy = destroy,
        .params = params, .parameter_count = signal.count, .result = signal.result, .expression_body = expression_body,
        .sender_parameter = sender_parameter, .sender_type = sender.type, .async_owner = async_owner,
    };
    return connect_signal_callback(p, receiver, signal, detail, after, callback, context, destroy, false);
}

static void lower_signal_closure(VParser *p, VSignalClosure closure) {
    p->class_context = false;
    VFunction function = {.name = CF_STR_LIT("<signal handler>"), .result = closure.result,
                          .record = V_NO_RECORD, .body = closure.body, .body_end = closure.body_end,
                          .expression_body = closure.expression_body, .async_owner = closure.async_owner};
    p->function = &function;
    p->error_scope = p->finally_boundary = NULL;
    p->temporaries = NULL;
    p->inside_finally = p->constructor_object = false;
    p->error_out = V_NONE;
    p->space = closure.space;
    p->record = closure.record;
    p->specialization = 0;
    p->self = p->result = V_NONE;
    p->pos = closure.body;
    p->local_count = 0;
    p->unit->assignment_count = 0;
    p->loop = NULL;
    find_address_taken(p);
    IPCore *core = p->core = &g_cf.cores[closure.callback];
    core->start_node = g_cf.node_count;
    uint16_t sender = vala_read_parameter(p, VP(TY_VOID));
    if (closure.sender_parameter.len) {
        VExpr value = vala_value(closure.sender_type, sender);
        value.type.unowned = value.read_only = true;
        local(p, closure.sender_parameter, value, false);
    }
    for (uint8_t i = 0; i < closure.parameter_count; i++) {
        const VParam *param = &p->unit->params[closure.params + i];
        VExpr value = parameter(p, param->type);
        if (value.type.array) value.length = vala_slot(p, VT(TY_I32));
        value.type.unowned = true;
        if (param->name.len) local(p, param->name, value, false);
    }
    uint16_t context = vala_read_parameter(p, VP(TY_VOID));
    for (uint16_t i = 0; i < p->local_count; i++) {
        VLocal *binding = &p->locals[i];
        if (!captured_local(p, binding->name)) continue;
        VExpr source = binding->value;
        VType type = source.type;
        if (vala_can_retain_class(p, type)) type.unowned = false;
        VExpr storage = vala_box(p, type);
        vala_assign(p, storage, source, true);
        storage.read_only = source.read_only;
        binding->value = storage;
        binding->owns_box = true;
    }
    for (uint32_t i = 0; i < closure.count; i++) {
        VCapture capture = p->unit->captures[closure.captures + i];
        VExpr value = capture.sender ? vala_value(capture.type, sender) : capture_place(capture, context);
        if (capture.boxed)
            value = vala_box_place(capture.type, vala_load_pointer(p, context, (int32_t)capture.offset));
        else
            value.read_only = true;
        if (cf_str_eq(capture.name, CF_STR_LIT("this"))) p->self = vala_rvalue(p, value).wire;
        else local(p, capture.name, value, false)->constant = capture.constant;
    }
    if (closure.expression_body) {
        VExpr value = vala_expected_expr(p, closure.result);
        if (vala_types_equal(closure.result, VT(TY_VOID))) {
            vala_discard(p, value);
            value = vala_value(VT(TY_VOID), V_NONE);
        }
        emit_return(p, value);
    } else if (block(p)) {
        if (!vala_types_equal(closure.result, VT(TY_VOID))) {
            vala_note_fallthrough(p);
            vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
        } else {
            emit_return(p, vala_value(VT(TY_VOID), V_NONE));
        }
    }
    core->end_node = g_cf.node_count;
    vala_check_assignments(p);
    core->local_mem_bytes = (core->local_mem_bytes + 15u) & ~15u;

    p->function = NULL;
    if (closure.destroy == V_NONE) return;
    core = p->core = &g_cf.cores[closure.destroy];
    core->start_node = g_cf.node_count;
    context = vala_read_parameter(p, VP(TY_VOID));
    (void)vala_slot(p, VP(TY_VOID));  /* GClosureNotify's GClosure* parameter. */
    for (uint32_t i = 0; i < closure.count; i++) {
        VCapture capture = p->unit->captures[closure.captures + i];
        if (capture.sender) continue;
        if (capture.boxed) vala_box_release(p, vala_load_pointer(p, context, (int32_t)capture.offset));
        else if (vala_is_class(p, capture.type) || vala_owns_value_box(capture.type)) {
            VExpr value = capture_place(capture, context);
            value.owned_reference = true;
            vala_discard(p, value);
        }
    }
    vala_free(p, context);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
    p->function = NULL;
}

static void prepare_function_defaults(VParser *p, const VFunction *function) {
    VUnit *u = p->unit;
    for (uint8_t j = 0; j < function->count; j++) {
        VParam *param = &u->params[function->params + j];
        if (!param->initializer) continue;
        if (u->function_count == V_MAX_FUNCTIONS) cf_die(vala_line(p), "Vala: too many functions");
        uint8_t abi_count = vala_delegate_has_target(p, param->type);
        CType types[MAX_CALL_ARGS];
        if (abi_count) types[0] = vala_abi_type(VP(TY_VOID));
        VType result = param->type;
        uint32_t body = param->initializer;
        param->default_function = u->function_count;
        uint32_t parameters = (uint32_t)u->param_count;
        u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), parameters + j);
        for (uint8_t k = 0; k < j; k++) {
            VParam prior = u->params[function->params + k];
            /* The thunk uses the Vala ABI and only borrows its inputs. */
            prior.no_length = prior.length_first = prior.native_terminated_array = false;
            prior.native_delegate_ref = prior.owned_array = prior.owned_value = prior.native_closure = false;
            prior.native_length_base = TY_I32;
            u->params[u->param_count++] = prior;
            bool target = vala_delegate_has_target(p, prior.type);
            if (abi_count + 1 + prior.type.array + target > MAX_CALL_ARGS)
                cf_die(vala_line(p), "Vala: too many default argument parameters");
            types[abi_count++] = vala_abi_type(prior.type);
            for (unsigned dim = 0; dim < prior.type.array; dim++)
                types[abi_count++] = vala_abi_type(prior.mode == V_IN ? VT(TY_I32) : VP(TY_I32));
            if (target) types[abi_count++] = vala_abi_type(VP(TY_VOID));
        }
        uint16_t core = vala_native_core(p, "default_argument", abi_count);
        g_cf.cores[core].ret_type = vala_abi_type(result);
        memcpy(g_cf.param_types + g_cf.cores[core].param_offset, types, abi_count * sizeof(*types));
        u->functions[u->function_count++] = (VFunction){
            .name = CF_STR_LIT("<parameter default>"), .space = function->space,
            .record = function->record, .result = result, .core = core,
            .params = parameters, .count = j, .body = body,
            .expression_body = true, .parameter_default = true,
            .specialization = function->specialization,
        };
    }
}

static void prepare_defaults(VParser *p) {
    uint16_t count = p->unit->function_count;
    for (uint16_t i = 0; i < count; i++)
        prepare_function_defaults(p, &p->unit->functions[i]);
}

static void parse_sources(VParser *p, uint32_t source_end, bool predeclare) {
    p->binding_source = true;
    for (size_t i = 0; i < p->unit->source_count; i++) {
        p->pos = p->unit->sources[i].first;
        declarations(p, predeclare);
        vala_expect(p, V_EOF, "end of Vala binding");
    }
    p->binding_source = false;
    for (p->pos = 0; p->pos < source_end;) {
        uint32_t first = p->pos;
        declarations(p, predeclare);
        vala_expect(p, V_EOF, "end of source");
        if (predeclare && vala_posix_profile() && vala_binding_package("posix")) {
            VUnit *u = p->unit;
            u->imports = vala_grow(u->imports, &u->import_capacity, sizeof(*u->imports), u->import_count + 1);
            u->imports[u->import_count++] = (VImport){.name = CF_STR_LIT("Posix"), .first = first, .end = p->pos};
        }
    }
}

static void check_implicit_constructors(VParser *p) {
    for (uint16_t id = 0; id < p->unit->record_count; id++) {
        const VRecord *record = &p->unit->records[id];
        if (!record->is_class || record->interface || record->foreign ||
            vala_function(p, id, (CfStr){0}, (CfStr){0}, true)) continue;
        for (uint16_t parent = record->parent; parent != V_NO_RECORD; parent = p->unit->records[parent].parent) {
            if (p->unit->records[parent].foreign) break;
            const VFunction *ctor = vala_function(p, parent, (CfStr){0}, (CfStr){0}, true);
            if (!ctor) continue;
            p->pos = record->declaration;
            if (ctor->private)
                cf_die(vala_line(p), "Vala: unable to chain to a private base constructor");
            for (uint8_t i = 0; i < ctor->count; i++)
                if (!p->unit->params[ctor->params + i].initializer)
                    cf_die(vala_line(p), "Vala: unable to chain to a base constructor requiring arguments");
            break;
        }
    }
}

static void check_constructor_chains(VParser *p) {
    uint8_t state[V_MAX_FUNCTIONS] = {0};
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        uint16_t cursor = i + 1;
        while (cursor && !state[cursor - 1]) {
            state[cursor - 1] = 1;
            cursor = p->unit->functions[cursor - 1].constructor_target;
        }
        if (cursor && state[cursor - 1] == 1) {
            VFunction *fn = &p->unit->functions[cursor - 1];
            cf_die(p->unit->tokens[fn->body].line, "Vala: cyclic constructor chain");
        }
        for (cursor = i + 1; cursor && state[cursor - 1] == 1;
             cursor = p->unit->functions[cursor - 1].constructor_target)
            state[cursor - 1] = 2;
    }
}

static void check_contract_calls(VParser *p) {
    const VUnit *u = p->unit;
    for (size_t i = 0; i < u->contract_call_count; i++) {
        const VContractCall *site = &u->contract_calls[i];
        const VFunction *fn = &u->functions[site->function];
        for (uint32_t j = 0; j < fn->guard_count; j++) {
            const VContractGuard *guard = &u->contract_guards[fn->first_guard + j];
            uint64_t value;
            const Node *nodes = guard->batch < u->object_batch_count
                ? u->object_nodes.data + u->object_batches[guard->batch].offset : g_cf.nodes;
            if (!vala_contract_guard(p, nodes, guard->wire, site, &value) || value)
                continue;
            const char *file = vala_source_path(u, guard->source);
            vala_warn(u, site->source, site->line, "call to '%.*s' violates its precondition (%s%s%d)",
                      CF_STR_FMT(fn->name), file ? file : "line ", file ? ":" : "", guard->line);
            break;
        }
    }
}

static void prepare_contract_dispatch(VParser *p) {
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        VFunction *fn = &p->unit->functions[i];
        if (fn->virtual_decl && (fn->requires || fn->ensures)) {
            IPCore *body = &g_cf.cores[fn->core];
            uint16_t id = vala_native_core(p, "contract", body->num_params);
            IPCore *wrapper = &g_cf.cores[id];
            wrapper->ret_type = body->ret_type;
            memcpy(g_cf.param_types + wrapper->param_offset, g_cf.param_types + body->param_offset,
                   body->num_params * sizeof(*g_cf.param_types));
            if (!body->is_static) {
                char internal[sizeof(body->name)];
                strcpy(internal, wrapper->name);
                strcpy(wrapper->name, body->name);
                strcpy(body->name, internal);
                wrapper->is_static = false;
                body->is_static = true;
            }
            fn->contract_core = id + 1;
        }
    }
}

void vala_clear_inputs(void) {
    vala_clear_object_batches(&unit);
    unit.member_initializers.count = 0;
    g_cf.diagnostic_file = NULL;
    while (unit.input_count) free(unit.inputs[--unit.input_count]);
    unit.source_path = NULL;
    unit.paths = NULL;
}

static void compile_sources(const char *source, const char *path, const char *const *paths, int count) {
    vala_clear_inputs();
    vala_reset_header_bridges();
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    unit.param_count = unit.field_count = unit.global_field_count = 0;
    unit.function_count = unit.record_count = unit.import_count = 0;
    unit.interface_count = 0;
    unit.constant_count = 0;
    unit.error_count = unit.saved_local_count = 0;
    unit.case_count = 0;
    unit.contract_guard_count = 0;
    unit.contract_call_count = 0;
    unit.delegate_count = 0;
    unit.generic_count = 0;
    unit.specialization_count = 0;
    unit.instantiation_count = 0;
    unit.namespace_count = 0;
    memset(unit.namespace_declared, 0, sizeof(unit.namespace_declared));
    unit.retain_core = -1;
    unit.release_core = -1;
    unit.fundamental_ref = unit.fundamental_unref = V_NONE;
    unit.closure_release_core = -1;
    unit.closure_count = unit.capture_count = 0;
    unit.bound_delegate_count = unit.signal_method_count = unit.box_cleanup_count = unit.closure_cleanup_count = 0;
    unit.native_callback_cleanup = unit.native_import_cleanup = V_NONE;
    unit.native_result_bridge_count = 0;
    unit.native_signal_count = 0;
    unit.async_callback = unit.async_delegate = unit.async_source_destroy = V_NONE;
    unit.thread_pool_worker = unit.checked_worker = V_NONE;
    unit.token_count = 0;
    unit.lex_source = 0;
    unit.source_path = path;
    unit.paths = paths;
    if (source) vala_lex(&unit, source, path);
    for (int i = 0; i < count; i++) {
        const char *text = cf_load_source(paths[i]);
        if (!text) {
            char error[sizeof(g_cf.last_err)];
            snprintf(error, sizeof(error), "%s", g_cf.last_err);
            vala_clear_inputs();
            cf_die(0, "%s", error + sizeof("cfabric: ") - 1);
        }
        unit.inputs = vala_grow(unit.inputs, &unit.input_capacity, sizeof(*unit.inputs), unit.input_count + 1);
        size_t length = strlen(text) + 1;
        char *copy = malloc(length);
        if (!copy) cf_die(0, "Vala: cannot allocate source text");
        unit.inputs[unit.input_count++] = copy;
        memcpy(copy, text, length);
        vala_lex(&unit, copy, paths[i]);
    }
    uint32_t source_end = (uint32_t)unit.token_count;
    vala_load_bindings(&unit);
    vala_project_bindings(&unit, source_end);
    VParser p = {.unit = &unit, .record = V_NO_RECORD, .self = V_NONE};
    vala_import_gobject(&p);
    vala_import_error(&p);
    uint16_t builtin_records = unit.record_count;
    parse_sources(&p, source_end, true);
    for (size_t i = 0; i < unit.import_count; i++) {
        VImport *import = &unit.imports[i];
        p.space = import->scope;
        import->name = vala_qualified_space(&p, import->name);
    }
    define_record_bases(&p);
    parse_sources(&p, source_end, false);
    /* Keep a valid source position while emitting helpers outside declarations. */
    p.pos = 0;
    define_nested_records(&p);
    for (size_t i = 0; i < unit.error_count; i++)
        if (unit.error_specs[i].code.len) (void)vala_error_code(&p, unit.error_specs[i]);
    if (g_cf.cli_flags & CLI_CHECKED_VIEWS) {
        bool user_record = false;
        for (uint16_t i = builtin_records; i < unit.record_count; i++)
            user_record |= !unit.records[i].binding_source && !unit.records[i].error_type;
        if (user_record || unit.generic_count)
            cf_die(0, "Vala: --checked-views supports top-level functions without classes or generics");
        vala_check_views(&p);
    }
    for (size_t i = 0; i < unit.import_count; i++) {
        CfStr name = unit.imports[i].name;
        if ((cf_str_eq(name, CF_STR_LIT("GLib")) && vala_has_glib()) ||
            (cf_str_eq(name, CF_STR_LIT("Gee")) && cf_pkg_config_has(g_cf.packages, "gee-0.8")) ||
            cf_str_eq(name, CF_STR_LIT("Posix"))) continue;
        bool found = false;
        for (uint16_t j = 0; j < unit.namespace_count; j++)
            found |= unit.namespace_declared[j] && enclosed_by(cf_str_cstr(unit.namespaces[j]), name);
        for (uint16_t j = 0; j < unit.record_count; j++)
            found |= cf_str_eq(name, unit.records[j].space);
        if (!found) {
            p.pos = unit.imports[i].position;
            cf_die(vala_line(&p), "Vala: unknown namespace '%.*s'", CF_STR_FMT(name));
        }
    }
    mark_lock_fields(&p);
    for (uint16_t i = 0; i < unit.record_count; i++) {
        VRecord *record = &unit.records[i];
        if (record->simple_type && record->native_c_layout) prepare_native_value_fields(&p, record);
    }
    for (uint16_t i = 0; i < unit.record_count; i++) layout(&p, &unit.records[i]);
    vala_resolve_dispatch(&p);
    vala_prepare_native_slots(&p);
    check_implicit_constructors(&p);
    for (size_t i = 0; i < unit.constant_count; i++) vala_evaluate_constant(&p, &unit.constants[i]);
    vala_prepare_global_fields(&p);
    vala_prepare_static_fields(&p);
    prepare_defaults(&p);
    vala_prepare_gtypes(&p);
    prepare_contract_dispatch(&p);
    vala_prepare_error_domains(&p);
    int64_t parsed = cf_now_ns();
    vala_emit_gtypes(&p);
    vala_save_object_batch(&p, false);
    vala_emit_static_fields(&p);
    vala_save_object_batch(&p, false);
    uint16_t function = 0;
    size_t signal = 0;
    while (function < unit.function_count || signal < unit.closure_count) {
        while (function < unit.function_count) {
            VFunction *fn = &unit.functions[function++];
            if (!fn->abstract && (!fn->external || fn->requires || fn->ensures))
                lower_function(&p, fn, false);
            if (fn->contract_core) lower_function(&p, fn, true);
            vala_save_object_batch(&p, false);
        }
        if (signal < unit.closure_count) lower_signal_closure(&p, unit.closures[signal++]);
        vala_save_object_batch(&p, false);
        vala_emit_class_allocators(&p);
    }
    check_constructor_chains(&p);
    vala_emit_error_domains(&p);
    vala_emit_enum_types(&p);
    vala_emit_async_callback(&p);
    vala_emit_checked_worker(&p);
    vala_save_object_batch(&p, false);
    if (vala_cli.api_output[VALA_HEADER] || vala_cli.api_output[VALA_VAPI] || vala_cli.api_output[VALA_GIR])
        vala_emit_public_api(&p);
    vala_save_object_batch(&p, false);
    vala_emit_delegates(&p);
    vala_save_object_batch(&p, false);
    check_contract_calls(&p);
    vala_emit_collection_helpers(&p);
    vala_emit_thread_pool_worker(&p);
    vala_emit_reference_helpers(&p);
    vala_emit_dispatch_tables(&p);
    if (unit.object_batch_count) {
        vala_save_object_batch(&p, true);
        cf_codegen_object_batches(start, parsed, cf_now_ns(), vala_load_object_batch, &unit);
    } else {
        cf_codegen(start, parsed, cf_now_ns());
    }
    vala_clear_inputs();
}

void vala_compile_pipeline(const char *source, const char *path) {
    compile_sources(source, path, NULL, 0);
}

void vala_compile_files(const char *const *paths, int count) {
    if (g_cf.cli_flags & CLI_CHECKED)
        cf_die(0, "--checked is only supported by the C frontend");
    compile_sources(NULL, NULL, paths, count);
}
