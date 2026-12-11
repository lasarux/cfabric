#include "cfabric_ir.h"
#include "cf_vec.h"

#include <stdlib.h>
#include <string.h>

/* Collect definitions and references before assigning code offsets. A linked
 * program collects every translation unit first, then emits only live cores. */
typedef struct {
    uint32_t first_edge;
    bool live;
} GcVertex;

typedef struct {
    uint32_t target, next;
} GcEdge;

typedef struct {
    size_t name_offset;
    uint32_t vertex;
    uint16_t name_length;
} GcSymbol;

typedef CF_VEC(char) GcNames;

typedef struct {
    uint32_t first, globals, externs, unowned;
} GcUnit;

typedef struct {
    uint32_t offset, size, global;
} GcRange;

static GcVertex *s_vertices;
static GcEdge *s_edges;
static GcSymbol *s_definitions, *s_references;
static GcNames s_names;
static size_t s_vertex_count, s_edge_count, s_def_count, s_ref_count;
static size_t s_vertex_capacity, s_edge_capacity, s_def_capacity, s_ref_capacity;
static GcUnit *s_units;
static int s_unit_count, s_unit;
static bool s_discovering;
static CF_SCRATCH(GcRange, s_ranges, MAX_GLOBALS);
static uint32_t s_range_count;
static bool s_live_globals[MAX_GLOBALS];
static CF_SCRATCH(const char *, s_roots, MAX_CORES);
static uint32_t s_root_count;

void cf_function_gc_add_root(const char *name) {
    if (!*name) cf_die(0, "--keep-function requires a symbol name");
    if (s_root_count == MAX_CORES) cf_die(0, "too many function collection roots");
    s_roots[s_root_count++] = name;
}

const char *cf_function_gc_root(uint32_t index) {
    return index < s_root_count ? s_roots[index] : NULL;
}

bool cf_function_gc_is_explicit_root(const char *name) {
    for (uint32_t i = 0; i < s_root_count; i++)
        if (!strcmp(name, s_roots[i])) return true;
    return false;
}

static void *gc_reserve(void *array, size_t *capacity, size_t count, size_t element) {
    if (count <= *capacity) return array;
    size_t next = *capacity ? *capacity : 64;
    while (next < count) next *= 2;
    if (next > UINT32_MAX || next > SIZE_MAX / element)
        cf_die(0, "function reachability graph is too large");
    void *result = realloc(array, next * element);
    if (!result) cf_die(0, "cannot allocate function reachability graph");
    *capacity = next;
    return result;
}

void cf_function_gc_begin(int units) {
    s_units = calloc((size_t)units, sizeof(*s_units));
    if (!s_units) cf_die(0, "cannot allocate function reachability graph");
    s_unit_count = units;
    s_unit = 0;
    s_discovering = true;
}

void cf_function_gc_unit(int unit) {
    s_unit = unit;
}

bool cf_function_gc_discovering(void) {
    return s_discovering;
}

void cf_function_gc_end(void) {
    free(s_names.data);
    s_names = (GcNames){0};
    free(s_units);
    free(s_vertices);
    free(s_edges);
    free(s_definitions);
    free(s_references);
    s_units = NULL;
    s_vertices = NULL;
    s_edges = NULL;
    s_definitions = s_references = NULL;
    s_unit_count = 0;
    s_discovering = false;
    s_vertex_count = s_edge_count = s_def_count = s_ref_count = 0;
    s_vertex_capacity = s_edge_capacity = s_def_capacity = s_ref_capacity = 0;
}

static int compare_ranges(const void *left, const void *right) {
    uint32_t a = ((const GcRange *)left)->offset, b = ((const GcRange *)right)->offset;
    return (a > b) - (a < b);
}

static void index_globals(void) {
    s_range_count = 0;
    for (uint32_t id = 0; id < g_cf.global_count; id++) {
        const GlobalVar *var = &g_cf.globals[id];
        if (!var->replacement && var->byte_size)
            s_ranges[s_range_count++] = (GcRange){var->data_off, var->byte_size, id};
    }
    qsort(s_ranges, s_range_count, sizeof(*s_ranges), compare_ranges);
}

static uint32_t global_at(uint32_t offset) {
    uint32_t low = 0, high = s_range_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (s_ranges[middle].offset <= offset) low = middle + 1;
        else high = middle;
    }
    if (!low) return UINT32_MAX;
    const GcRange *range = &s_ranges[low - 1];
    return offset - range->offset < range->size ? range->global : UINT32_MAX;
}

static void add_edge(uint32_t source, uint32_t target) {
    if (source == target) return;
    s_edges = gc_reserve(s_edges, &s_edge_capacity, s_edge_count + 1, sizeof(*s_edges));
    s_edges[s_edge_count++] = (GcEdge){target, s_vertices[source].first_edge};
    s_vertices[source].first_edge = (uint32_t)s_edge_count;
}

static void add_symbol(GcSymbol **symbols, size_t *capacity, size_t *count,
                       const char *name, uint32_t vertex) {
    *symbols = gc_reserve(*symbols, capacity, *count + 1, sizeof(**symbols));
    size_t offset = s_names.count, length = strlen(name);
    if (length > UINT16_MAX || length > SIZE_MAX - offset)
        cf_die(0, "function reachability names are too large");
    size_t end = offset + length;
    if (end > s_names.capacity) {
        char *names = cf_vec_reserve(s_names.data, &s_names.capacity, end, sizeof(*names));
        if (!names) cf_die(0, "cannot grow function reachability names");
        s_names.data = names;
    }
    if (length) memcpy(s_names.data + offset, name, length);
    s_names.count = end;
    (*symbols)[(*count)++] = (GcSymbol){offset, vertex, (uint16_t)length};
}

static void add_external(const GcUnit *unit, uint32_t source, uint32_t id, bool *seen) {
    if (s_unit_count == 1 || id >= g_cf.extern_count) return;
    uint32_t vertex = unit->externs + id;
    if (!seen[id]) {
        add_symbol(&s_references, &s_ref_capacity, &s_ref_count, g_cf.externs[id].name, vertex);
        seen[id] = true;
    }
    add_edge(source, vertex);
}

static CF_SCRATCH(bool, s_extern_seen, MAX_EXTERNS);

static void collect_unit(bool c_initializers) {
    GcUnit *unit = &s_units[s_unit];
    unit->first = (uint32_t)s_vertex_count;
    unit->globals = unit->first + g_cf.core_count;
    unit->externs = unit->globals + g_cf.global_count;
    unit->unowned = unit->externs + g_cf.extern_count;
    size_t end = (size_t)unit->unowned + 1;
    s_vertices = gc_reserve(s_vertices, &s_vertex_capacity, end, sizeof(*s_vertices));
    memset(s_vertices + unit->first, 0, (end - unit->first) * sizeof(*s_vertices));
    s_vertex_count = end;
    s_vertices[unit->unowned].live = true;

    bool module = g_cf.target_arch == ARCH_WASM || (g_cf.cli_flags & CLI_VERILOG);
    bool *seen = s_extern_seen;
    memset(seen, 0, MAX_EXTERNS * sizeof(*seen));
    uint32_t *labels = calloc(g_cf.label_count ? g_cf.label_count : 1, sizeof(*labels));
    if (!labels) cf_die(0, "cannot index labels for function collection");
    for (uint32_t id = 0; id < g_cf.core_count; id++) {
        const IPCore *core = &g_cf.cores[id];
        if (!core->is_defined) continue;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *node = &g_cf.nodes[i];
            if (node->op == OP_LABEL && (uint32_t)node->imm < g_cf.label_count)
                labels[node->imm] = unit->first + id + 1;
        }
    }
    for (uint32_t id = 0; id < g_cf.core_count; id++) {
        const IPCore *core = &g_cf.cores[id];
        if (!core->is_defined) continue;
        uint32_t source = unit->first + id;
        if (id == (uint32_t)g_cf.main_core_id || id == (uint32_t)g_cf.init_core_id ||
            (module && !core->is_static) || cf_function_gc_is_explicit_root(core->name))
            s_vertices[source].live = true;
        if (s_unit_count > 1 && !core->is_static)
            add_symbol(&s_definitions, &s_def_capacity, &s_def_count, core->name, source);
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *node = &g_cf.nodes[i];
            uint32_t target = (uint32_t)node->imm;
            if (node->flags & FLAG_DEAD) continue;
            switch (node->op) {
            case OP_CORE_CALL: case OP_CORE_TAIL: case OP_CORE_ADDR:
                if (node->op == OP_CORE_ADDR && node->aux)
                    add_external(unit, source, target, seen);
                else if (target < g_cf.core_count)
                    add_edge(source, unit->first + target);
                break;
            case OP_GLOB_ADDR:
                target = global_at(target);
                if (target != UINT32_MAX) add_edge(source, unit->globals + target);
                break;
            case OP_TLS_ADDR:
                if (node->aux) add_external(unit, source, target, seen);
                else if (target < g_cf.global_count) add_edge(source, unit->globals + target);
                break;
            case OP_EXTERN_CALL:
                add_external(unit, source, target, seen);
                break;
            case OP_LABEL_ADDR:
                if (target < g_cf.label_count && labels[target])
                    add_edge(source, labels[target] - 1);
                break;
            default:
                break;
            }
        }
    }
    for (uint32_t id = 0; id < g_cf.global_count; id++) {
        const GlobalVar *var = &g_cf.globals[id];
        if (var->replacement) continue;
        if (module && !var->is_static) s_vertices[unit->globals + id].live = true;
        if (s_unit_count > 1 && !var->is_static)
            add_symbol(&s_definitions, &s_def_capacity, &s_def_count, var->name, unit->globals + id);
    }
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        uint32_t owner = c_initializers ? global_at(init->data_off) : UINT32_MAX;
        uint32_t source = owner == UINT32_MAX ? unit->unowned : unit->globals + owner;
        uint32_t id = init->sym_id;
        switch (init->sym_kind) {
        case INIT_CORE:
            if (id < g_cf.core_count) add_edge(source, unit->first + id);
            break;
        case INIT_GLOBAL:
            if (id < g_cf.global_count) add_edge(source, unit->globals + cf_global_definition(id));
            break;
        case INIT_EXTERN:
            add_external(unit, source, id, seen);
            break;
        case INIT_LABEL:
            if (id < g_cf.label_count && labels[id]) add_edge(source, labels[id] - 1);
            break;
        default:
            break;
        }
    }
    free(labels);
}

static CfStr symbol_name(const GcSymbol *symbol) {
    const char *names = s_names.data ? s_names.data : "";
    return cf_str(names + symbol->name_offset, symbol->name_length);
}

static int compare_names(CfStr a, CfStr b) {
    size_t common = a.len < b.len ? a.len : b.len;
    int order = memcmp(a.ptr, b.ptr, common);
    return order ? order : (a.len > b.len) - (a.len < b.len);
}

static int compare_symbols(const void *left, const void *right) {
    const GcSymbol *a = left, *b = right;
    int cmp = compare_names(symbol_name(a), symbol_name(b));
    if (cmp) return cmp;
    return (a->vertex > b->vertex) - (a->vertex < b->vertex);
}

void cf_function_gc_solve(void) {
    s_discovering = false;
    if (s_def_count > 1) qsort(s_definitions, s_def_count, sizeof(*s_definitions), compare_symbols);
    for (size_t i = 0; i < s_ref_count; i++) {
        const GcSymbol *ref = &s_references[i];
        CfStr name = symbol_name(ref);
        size_t low = 0, high = s_def_count;
        while (low < high) {
            size_t middle = low + (high - low) / 2;
            if (compare_names(symbol_name(&s_definitions[middle]), name) < 0) low = middle + 1;
            else high = middle;
        }
        if (low < s_def_count && cf_str_eq(symbol_name(&s_definitions[low]), name))
            add_edge(ref->vertex, s_definitions[low].vertex);
    }
    uint32_t *queue = malloc(s_vertex_count * sizeof(*queue));
    if (!queue && s_vertex_count) cf_die(0, "cannot allocate function reachability worklist");
    size_t tail = 0;
    for (uint32_t i = 0; i < s_vertex_count; i++)
        if (s_vertices[i].live) queue[tail++] = i;
    for (size_t head = 0; head < tail; head++) {
        for (uint32_t e = s_vertices[queue[head]].first_edge; e; e = s_edges[e - 1].next) {
            uint32_t target = s_edges[e - 1].target;
            if (s_vertices[target].live) continue;
            s_vertices[target].live = true;
            queue[tail++] = target;
        }
    }
    free(queue);
}

void cf_function_gc_prepare(bool c_initializers) {
    if (g_cf.function_gc_prepared || !(g_cf.cli_flags & CLI_GC_FUNCTIONS) ||
        (g_cf.cli_flags & CLI_HOSTED_OBJ) || cf_target_gpu()) return;
    g_cf.function_gc_prepared = true;
    index_globals();
    bool single = !s_units;
    if (single) cf_function_gc_begin(1);
    if (s_discovering) collect_unit(c_initializers);
    if (single) cf_function_gc_solve();
    if (s_discovering) return;
    const GcUnit *unit = &s_units[s_unit];
    for (uint32_t id = 0; id < g_cf.core_count; id++) {
        if (!s_vertices[unit->first + id].live) {
            g_cf.cores[id].is_defined = false;
            g_cf.cores[id].state = CF_CORE_PRUNED;
        }
    }
    for (uint32_t id = 0; id < g_cf.global_count; id++)
        s_live_globals[id] = s_vertices[unit->globals + id].live;
    if (single) cf_function_gc_end();
    cf_unit_transition(CF_UNIT_GC_PREPARED);
}

bool cf_function_gc_init_live(uint32_t offset) {
    if (!g_cf.function_gc_prepared) return true;
    uint32_t id = global_at(offset);
    return id == UINT32_MAX || s_live_globals[id];
}

#ifdef CF_EMBED
const CfScratch cf_scratch_function_gc[] = {
    CF_SCRATCH_ENTRY(s_ranges),
    CF_SCRATCH_ENTRY(s_roots),
    CF_SCRATCH_ENTRY(s_extern_seen),
    {NULL, 0}
};
#endif
