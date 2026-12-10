#include "vala.h"

#include <stdlib.h>

enum ViewKind { VIEW_SCALAR, VIEW_OWNER, VIEW_PARAMETER, VIEW_BORROW, VIEW_TABLE, VIEW_ENTRY };
enum ViewOp { VIEW_USE, VIEW_DEFINE, VIEW_WRITE, VIEW_CALL, VIEW_SUSPEND };

#define NO_VIEW_EDGE SIZE_MAX
#define VIEW_WORDS ((MAX_LOCALS + 63) / 64)

typedef struct {
    CfStr name;
    enum ViewKind kind;
    uint16_t owner, parameter;
    uint8_t rank;
} ViewLocal;

typedef struct {
    uint16_t caller, callee, owner, local, parameter, argument;
    int line;
    bool borrowed;
} ViewCall;

typedef struct {
    size_t previous;
    enum ViewOp op;
    uint16_t local;
    int line;
    bool replace;
    size_t first_call, end_call;
} ViewEvent;

typedef struct {
    size_t last, next, alternate;
    uint64_t live[VIEW_WORDS];
} ViewBlock;

typedef struct {
    VParser *parser;
    ViewLocal locals[MAX_LOCALS];
    uint16_t bindings[MAX_LOCALS];
    uint16_t local_count, binding_count, function;
    bool has_borrows;
    ViewBlock *blocks;
    size_t block, exit, handler, block_count, block_capacity;
    ViewEvent *events;
    size_t event_count, event_capacity;
    uint64_t (*writes)[CF_PARAM_WORDS];
    ViewCall *calls;
    size_t call_count, call_capacity;
} ViewCheck;

static void check_expression(ViewCheck *check);
static void check_statement(ViewCheck *check);

static bool is_borrow(enum ViewKind kind) {
    return kind == VIEW_BORROW || kind == VIEW_ENTRY;
}

static size_t new_block(ViewCheck *check) {
    size_t id = check->block_count++;
    check->blocks = vala_grow(check->blocks, &check->block_capacity, sizeof(*check->blocks), check->block_count);
    check->blocks[id] = (ViewBlock){.last = NO_VIEW_EDGE, .next = NO_VIEW_EDGE, .alternate = NO_VIEW_EDGE};
    return id;
}

static void emit_event(ViewCheck *check, ViewEvent event) {
    size_t id = check->event_count++;
    check->events = vala_grow(check->events, &check->event_capacity, sizeof(*check->events), check->event_count);
    ViewBlock *block = &check->blocks[check->block];
    event.previous = block->last;
    check->events[id] = event;
    block->last = id;
}

static void record_use(ViewCheck *check, uint16_t local) {
    if (is_borrow(check->locals[local].kind))
        emit_event(check, (ViewEvent){.op = VIEW_USE, .local = local});
}

static void add_local(ViewCheck *check, CfStr name, enum ViewKind kind, uint16_t owner, uint16_t parameter,
                      uint8_t rank) {
    if (check->local_count == MAX_LOCALS)
        cf_die(vala_line(check->parser), "Vala: too many locals for --checked-views");
    uint16_t local = check->local_count++;
    check->bindings[check->binding_count++] = local;
    check->locals[local] = (ViewLocal){name, kind, owner, parameter, rank};
    if (is_borrow(kind)) {
        check->has_borrows = true;
        emit_event(check, (ViewEvent){.op = VIEW_DEFINE, .local = local});
    }
}

static uint16_t local_index(ViewCheck *check, VToken token) {
    for (uint16_t i = check->binding_count; i; i--) {
        uint16_t local = check->bindings[i - 1];
        if (cf_str_eq(check->locals[local].name, token.text)) return local;
    }
    cf_die(token.line, "Vala: --checked-views expected a local '%.*s'", CF_STR_FMT(token.text));
}

static uint16_t array_owner(ViewCheck *check, uint16_t local) {
    ViewLocal *value = &check->locals[local];
    if (value->kind != VIEW_OWNER && value->kind != VIEW_PARAMETER && value->kind != VIEW_BORROW)
        cf_die(vala_line(check->parser), "Vala: --checked-views expected an array local or parameter");
    return value->kind == VIEW_BORROW ? value->owner : local;
}

static bool has_view(const ViewCheck *check, uint16_t owner, const uint64_t *live) {
    for (size_t w = 0; w < VIEW_WORDS; w++) {
        for (uint64_t bits = live[w]; bits; bits &= bits - 1) {
            uint16_t source = check->locals[w * 64 + __builtin_ctzll(bits)].owner;
            if (source == owner) return true;
            /* Two parameters can refer to the same allocation. */
            if (check->locals[owner].kind == VIEW_PARAMETER && check->locals[source].kind == VIEW_PARAMETER)
                return true;
        }
    }
    return false;
}

static bool record_write(ViewCheck *check, uint16_t function, uint16_t parameter) {
    uint64_t *word = &check->writes[function][parameter / 64];
    uint64_t bit = UINT64_C(1) << (parameter % 64);
    if (*word & bit) return false;
    *word |= bit;
    return true;
}

static void reject_write(const ViewLocal *array, int line, bool replace) {
    if (array->kind == VIEW_TABLE)
        cf_die(line, "Vala: mutation of '%.*s' conflicts with a live borrowed HashTable entry",
               CF_STR_FMT(array->name));
    cf_die(line, "Vala: %s of '%.*s' conflicts with a live unowned view",
           replace ? "replacement" : "write", CF_STR_FMT(array->name));
}

static void record_write_access(ViewCheck *check, uint16_t local, int line, bool replace) {
    uint16_t owner = array_owner(check, local);
    const ViewLocal *array = &check->locals[owner];
    if (check->locals[local].kind == VIEW_BORROW) reject_write(array, line, replace);
    if (array->kind == VIEW_PARAMETER) {
        if (replace)
            cf_die(line, "Vala: --checked-views cannot replace array parameter '%.*s'", CF_STR_FMT(array->name));
        record_write(check, check->function, array->parameter);
    }
    emit_event(check, (ViewEvent){.op = VIEW_WRITE, .local = owner, .line = line, .replace = replace});
}

static uint16_t borrowed_input(const VUnit *u, const VFunction *fn) {
    uint16_t input = V_NONE;
    for (uint8_t i = 0; i < fn->count; i++) {
        if (!u->params[fn->params + i].type.array) continue;
        if (input != V_NONE) return V_NONE;
        input = i;
    }
    return input;
}

static bool returns_view(const VFunction *fn) {
    return fn->result.array && fn->result.unowned && fn->result.base == TY_I32;
}

static void expect_word(VParser *p, const char *word) {
    if (!vala_take_word(p, cf_str_cstr(word))) cf_die(vala_line(p), "Vala: expected '%s'", word);
}

static void hash_table_type(VParser *p) {
    expect_word(p, "GLib");
    vala_expect(p, '.', "'.' after GLib");
    expect_word(p, "HashTable");
    vala_expect(p, '<', "'<' after HashTable");
    expect_word(p, "string");
    vala_expect(p, ',', "',' between HashTable types");
    expect_word(p, "string");
    vala_expect(p, '>', "'>' after HashTable types");
}

static uint16_t hash_table_root(ViewCheck *check, uint16_t local, int line) {
    const ViewLocal *table = &check->locals[local];
    if (table->kind != VIEW_TABLE)
        cf_die(line, "Vala: checked HashTable operation requires a local HashTable");
    return table->owner == V_NONE ? local : table->owner;
}

static uint16_t check_hash_method(ViewCheck *check, uint16_t table, bool lookup) {
    VParser *p = check->parser;
    vala_expect(p, '.', "'.' before a checked HashTable method");
    int line = vala_line(p);
    CfStr name = vala_name(p);
    const VHashMethod *method = vala_hash_method(name);
    if (!method || lookup != (method->effect == V_HASH_LOOKUP))
        cf_die(line, "Vala: unsupported checked HashTable method '%.*s'", CF_STR_FMT(name));
    vala_expect(p, '(', "'(' after a checked HashTable method");
    for (uint8_t i = 0; i < method->count; i++) {
        if (i) vala_expect(p, ',', "',' between HashTable arguments");
        vala_expect(p, V_TEXT, "a string literal as a checked HashTable argument");
    }
    vala_expect(p, ')', "')' after HashTable arguments");
    uint16_t root = hash_table_root(check, table, line);
    if (method->effect == V_HASH_MUTATE)
        emit_event(check, (ViewEvent){.op = VIEW_WRITE, .local = root, .line = line});
    return root;
}

static void check_hash_table_local(ViewCheck *check) {
    VParser *p = check->parser;
    if (!vala_has_glib()) cf_die(vala_line(p), "Vala: checked HashTable requires the GObject profile");
    hash_table_type(p);
    CfStr name = vala_name(p);
    vala_expect(p, '=', "'=' in a checked HashTable declaration");
    uint16_t root = V_NONE;
    if (vala_take_word(p, CF_STR_LIT("new"))) {
        hash_table_type(p);
        vala_expect(p, '(', "'(' after the checked HashTable type");
        expect_word(p, "GLib");
        vala_expect(p, '.', "'.' after GLib");
        expect_word(p, "str_hash");
        vala_expect(p, ',', "',' between HashTable callbacks");
        expect_word(p, "GLib");
        vala_expect(p, '.', "'.' after GLib");
        expect_word(p, "str_equal");
        vala_expect(p, ')', "')' after the checked HashTable callbacks");
    } else {
        VToken source = vala_peek(p);
        vala_expect(p, V_ID, "a local HashTable alias");
        root = hash_table_root(check, local_index(check, source), source.line);
    }
    vala_expect(p, ';', "';' after a checked HashTable declaration");
    add_local(check, name, VIEW_TABLE, root, V_NONE, 0);
}

static void check_hash_entry(ViewCheck *check) {
    VParser *p = check->parser;
    vala_expect(p, '?', "'?' in a checked HashTable entry type");
    CfStr name = vala_name(p);
    vala_expect(p, '=', "'=' in a checked HashTable entry declaration");
    VToken source = vala_peek(p);
    vala_expect(p, V_ID, "a local HashTable or borrowed entry");
    uint16_t local = local_index(check, source);
    uint16_t root;
    if (check->locals[local].kind == VIEW_ENTRY) {
        record_use(check, local);
        root = check->locals[local].owner;
    } else {
        root = check_hash_method(check, local, true);
    }
    vala_expect(p, ';', "';' after a checked HashTable entry declaration");
    add_local(check, name, VIEW_ENTRY, root, V_NONE, 0);
}

static void check_call_error_edge(ViewCheck *check) {
    if (check->handler == NO_VIEW_EDGE) return;
    size_t normal = new_block(check);
    check->blocks[check->block].next = normal;
    check->blocks[check->block].alternate = check->handler;
    check->block = normal;
}

static void check_thread_call(ViewCheck *check, VToken token) {
    VParser *p = check->parser;
    vala_expect(p, '(', "'(' after __checked_thread");
    (void)vala_checked_worker(p, token.line);
    vala_expect(p, ',', "',' before the checked thread array");
    VToken array = vala_peek(p);
    vala_expect(p, V_ID, "a local owned array for the checked worker");
    uint16_t owner = local_index(check, array);
    if (check->locals[owner].kind != VIEW_OWNER || check->locals[owner].rank != 1)
        cf_die(array.line, "Vala: a checked thread requires a local owned int array");
    vala_expect(p, ')', "')' after the checked thread array");
    record_write_access(check, owner, token.line, false);
}

static uint16_t check_call(ViewCheck *check, VToken token, bool view_result, bool waits) {
    VParser *p = check->parser;
    if (vala_word(token, CF_STR_LIT("__checked_thread"))) {
        if (view_result || waits)
            cf_die(token.line, "Vala: a checked thread returns a scalar after joining");
        check_thread_call(check, token);
        return V_NONE;
    }
    const VFunction *target = vala_function(p, V_NO_RECORD, (CfStr){0}, token.text, false);
    if (!target || target->external || target->entry)
        cf_die(token.line, "Vala: unknown call effects for '%.*s' in --checked-views", CF_STR_FMT(token.text));
    if (target->async != waits)
        cf_die(token.line, "Vala: checked async calls must be yielded in an async function");
    if (view_result != returns_view(target))
        cf_die(token.line, "Vala: checked call result must match the scalar or borrowed destination");
    uint16_t input = view_result ? borrowed_input(p->unit, target) : V_NONE;
    if (view_result && input == V_NONE)
        cf_die(token.line, "Vala: a borrowed result requires exactly one array parameter");
    uint16_t result = V_NONE;
    uint16_t callee = (uint16_t)(target - p->unit->functions);
    uint16_t arguments[MAX_CALL_ARGS];
    int lines[MAX_CALL_ARGS];
    vala_expect(p, '(', "'('");
    for (uint8_t arg = 0; arg < target->count; arg++) {
        if (arg) vala_expect(p, ',', "',' between checked call arguments");
        arguments[arg] = V_NONE;
        if (!p->unit->params[target->params + arg].type.array) {
            check_expression(check);
            continue;
        }
        VToken name = vala_peek(p);
        vala_expect(p, V_ID, "a local array or view as the checked argument");
        arguments[arg] = local_index(check, name);
        lines[arg] = name.line;
    }
    vala_expect(p, ')', "')' after checked call arguments");
    /* A view argument is still in use during the call, including after
     * evaluation of later scalar arguments and their nested calls. */
    size_t first = check->call_count;
    for (uint8_t arg = 0; arg < target->count; arg++) {
        uint16_t local = arguments[arg];
        if (local == V_NONE) continue;
        uint16_t owner = array_owner(check, local);
        if (arg == input) result = owner;
        check->calls = vala_grow(check->calls, &check->call_capacity,
                                sizeof(*check->calls), check->call_count + 1);
        check->calls[check->call_count++] = (ViewCall){
            .caller = check->function, .callee = callee, .owner = owner, .local = local,
            .parameter = check->locals[owner].parameter, .argument = arg, .line = lines[arg],
        };
    }
    if (first != check->call_count)
        emit_event(check, (ViewEvent){.op = VIEW_CALL, .first_call = first, .end_call = check->call_count});
    if (waits) emit_event(check, (ViewEvent){.op = VIEW_SUSPEND, .line = token.line});
    if (target->error_count) check_call_error_edge(check);
    return result;
}

static void check_indices(ViewCheck *check, unsigned rank) {
    VParser *p = check->parser;
    for (unsigned i = 0; i < rank; i++) {
        if (i) vala_expect(p, ',', "',' between array indices");
        check_expression(check);
    }
    vala_expect(p, ']', "']' after array indices");
}

static void check_async_wait(ViewCheck *check, int line) {
    VParser *p = check->parser;
    if (!p->unit->functions[check->function].async)
        cf_die(line, "Vala: checked yield requires an async function");
    VToken callee = vala_peek(p);
    if (callee.kind != V_ID)
        cf_die(line, "Vala: checked yield requires a known async call or a preceding GLib.Idle.add callback");
    p->pos++;
    check_call(check, callee, false, true);
}

static void check_atom(ViewCheck *check) {
    VParser *p = check->parser;
    while (vala_take(p, '!') || vala_take(p, '-') || vala_take(p, '+')) {}
    if (vala_take(p, '(')) {
        check_expression(check);
        vala_expect(p, ')', "')'");
        return;
    }
    int line = vala_line(p);
    if (vala_take_word(p, CF_STR_LIT("yield"))) {
        check_async_wait(check, line);
        return;
    }
    if (vala_take(p, V_INT) || vala_take(p, V_TEXT) || vala_take_word(p, CF_STR_LIT("true")) ||
        vala_take_word(p, CF_STR_LIT("false")) || vala_take_word(p, CF_STR_LIT("null"))) return;
    VToken token = vala_peek(p);
    vala_expect(p, V_ID, "a scalar expression in --checked-views");
    if (vala_kind(p) == '(') {
        check_call(check, token, false, false);
        return;
    }
    uint16_t local = local_index(check, token);
    if (check->locals[local].kind == VIEW_SCALAR) return;
    if (check->locals[local].kind == VIEW_ENTRY) {
        record_use(check, local);
        return;
    }
    if (check->locals[local].kind == VIEW_TABLE) {
        check_hash_method(check, local, false);
        return;
    }
    if (vala_take(p, '[')) {
        check_indices(check, check->locals[local].rank);
    } else {
        vala_expect(p, '.', "an array index or '.length' in --checked-views");
        if (!vala_take_word(p, CF_STR_LIT("length")))
            cf_die(vala_line(p), "Vala: --checked-views supports only the array length member");
        if (check->locals[local].rank > 1) {
            vala_expect(p, '[', "'[' after multidimensional array length");
            check_indices(check, 1);
        }
    }
    record_use(check, local);
}

static bool take_binary(VParser *p) {
    switch (vala_kind(p)) {
    case '+': case '-': case '*': case '/': case '%': case '<': case '>':
    case V_EQ: case V_NE: case V_LE: case V_GE: case V_AND: case V_OR:
        p->pos++;
        return true;
    default:
        return false;
    }
}

static void check_expression(ViewCheck *check) {
    VParser *p = check->parser;
    vala_enter(p);
    /* Expressions introduce no view bindings. Visiting both operands of
     * a short-circuit expression conservatively includes all their uses. */
    do { check_atom(check); } while (take_binary(p));
    p->depth--;
}

static void check_array_initializer(ViewCheck *check, unsigned rank) {
    VParser *p = check->parser;
    vala_expect(p, '{', "'{' in checked array initializer");
    while (vala_kind(p) != '}') {
        if (rank == 1) check_expression(check);
        else check_array_initializer(check, rank - 1);
        if (!vala_take(p, ',')) break;
    }
    vala_expect(p, '}', "'}' after checked array initializer");
}

static void check_new_array(ViewCheck *check, unsigned rank) {
    VParser *p = check->parser;
    if (vala_kind(p) == '{') {
        check_array_initializer(check, rank);
        return;
    }
    if (!vala_take_word(p, CF_STR_LIT("new")) || !vala_take_word(p, CF_STR_LIT("int")))
        cf_die(vala_line(p), "Vala: a checked owner requires a fresh int array");
    unsigned inferred = vala_array_rank(p->unit->tokens + p->pos);
    if (inferred && inferred == rank) p->pos += inferred + 1;
    else {
        vala_expect(p, '[', "'[' after new int");
        check_indices(check, rank);
    }
    if (inferred || vala_kind(p) == '{') check_array_initializer(check, rank);
}

static uint16_t check_view_expression(ViewCheck *check) {
    VParser *p = check->parser;
    VToken source = vala_peek(p);
    vala_expect(p, V_ID, "a slice or borrowed call result");
    if (vala_kind(p) == '(') return check_call(check, source, true, false);
    uint16_t local = local_index(check, source);
    uint16_t owner = array_owner(check, local);
    if (!vala_take(p, '[')) {
        if (check->locals[local].kind != VIEW_BORROW && check->locals[local].rank == 1)
            cf_die(source.line, "Vala: a checked view of an owner requires a slice");
        record_use(check, local);
        return owner;
    }
    if (check->locals[local].rank != 1)
        cf_die(source.line, "Vala: a checked slice requires a one-dimensional array");
    if (vala_kind(p) != ':') check_expression(check);
    vala_expect(p, ':', "':' in the checked slice");
    if (vala_kind(p) != ']') check_expression(check);
    vala_expect(p, ']', "']' after the checked slice");
    record_use(check, local);
    return owner;
}

static void check_local(ViewCheck *check, bool unowned, bool integer) {
    VParser *p = check->parser;
    unsigned rank = integer ? vala_array_rank(p->unit->tokens + p->pos) : 0;
    if (rank > V_MAX_ARRAY_RANK) cf_die(vala_line(p), "Vala: array rank exceeds %d", V_MAX_ARRAY_RANK);
    if (rank) p->pos += rank + 1;
    if (unowned && !rank)
        cf_die(vala_line(p), "Vala: --checked-views supports unowned int arrays");
    CfStr name = vala_name(p);
    vala_expect(p, '=', "'=' in a checked initializer");
    uint16_t owner = V_NONE;
    if (unowned) {
        owner = check_view_expression(check);
    } else if (rank) {
        check_new_array(check, rank);
    } else {
        check_expression(check);
    }
    vala_expect(p, ';', "';' after the checked initializer");
    add_local(check, name, unowned ? VIEW_BORROW : rank ? VIEW_OWNER : VIEW_SCALAR, owner, V_NONE, rank);
}

static void check_scope(ViewCheck *check) {
    uint16_t count = check->binding_count;
    check_statement(check);
    check->binding_count = count;
}

static void check_condition(ViewCheck *check) {
    VParser *p = check->parser;
    vala_expect(p, '(', "'(' in --checked-views");
    check_expression(check);
    vala_expect(p, ')', "')' after the condition");
}

static void checked_error_name(VParser *p) {
    vala_expect(p, V_ID, "a checked error type");
    while (vala_take(p, '.')) vala_expect(p, V_ID, "a member of the checked error type");
}

static void check_try(ViewCheck *check) {
    VParser *p = check->parser;
    size_t outer = check->handler;
    size_t handler = new_block(check);
    check->handler = handler;
    check_scope(check);
    size_t success = check->block;
    check->handler = outer;
    check->block = new_block(check);
    check->blocks[handler].next = check->block;
    check->blocks[handler].alternate = outer;
    if (!vala_take_word(p, CF_STR_LIT("catch")))
        cf_die(vala_line(p), "Vala: a checked try requires a catch");
    vala_expect(p, '(', "'(' after catch");
    checked_error_name(p);
    uint16_t count = check->binding_count;
    if (vala_kind(p) == V_ID)
        add_local(check, vala_name(p), VIEW_SCALAR, V_NONE, V_NONE, 0);
    vala_expect(p, ')', "')' after the checked catch parameter");
    check_scope(check);
    check->binding_count = count;
    if (vala_at_word(p, CF_STR_LIT("catch")) || vala_at_word(p, CF_STR_LIT("finally")))
        cf_die(vala_line(p), "Vala: checked try supports one catch clause");
    size_t done = new_block(check);
    check->blocks[success].next = done;
    check->blocks[check->block].next = done;
    check->block = done;
}

static void check_throw(ViewCheck *check) {
    VParser *p = check->parser;
    expect_word(p, "new");
    checked_error_name(p);
    vala_expect(p, '(', "'(' before the checked error message");
    vala_expect(p, V_TEXT, "a string literal as the checked error message");
    vala_expect(p, ')', "')' after the checked error message");
    vala_expect(p, ';', "';' after the checked throw");
    check->blocks[check->block].next = check->handler == NO_VIEW_EDGE ? check->exit : check->handler;
    check->block = new_block(check);
}

static void check_statement(ViewCheck *check) {
    VParser *p = check->parser;
    vala_enter(p);
    if (vala_take(p, '{')) {
        uint16_t count = check->binding_count;
        while (!vala_take(p, '}')) check_statement(check);
        check->binding_count = count;
    } else if (vala_take_word(p, CF_STR_LIT("if"))) {
        check_condition(check);
        size_t condition = check->block, yes = new_block(check);
        check->blocks[condition].next = yes;
        check->block = yes;
        check_scope(check);
        size_t yes_end = check->block, no = NO_VIEW_EDGE;
        if (vala_take_word(p, CF_STR_LIT("else"))) {
            no = new_block(check);
            check->block = no;
            check_scope(check);
        }
        size_t join = new_block(check);
        check->blocks[yes_end].next = join;
        if (no != NO_VIEW_EDGE) check->blocks[check->block].next = join;
        check->blocks[condition].alternate = no == NO_VIEW_EDGE ? join : no;
        check->block = join;
    } else if (vala_take_word(p, CF_STR_LIT("while"))) {
        size_t before = check->block, head = new_block(check);
        check->blocks[before].next = head;
        check->block = head;
        check_condition(check);
        size_t condition = check->block, body = new_block(check), done = new_block(check);
        check->blocks[condition].next = body;
        check->blocks[condition].alternate = done;
        check->block = body;
        check_scope(check);
        check->blocks[check->block].next = head;
        check->block = done;
    } else if (vala_take_word(p, CF_STR_LIT("foreach"))) {
        vala_expect(p, '(', "'(' after foreach");
        if (!vala_take_word(p, CF_STR_LIT("var"))) expect_word(p, "int");
        CfStr name = vala_name(p);
        expect_word(p, "in");
        VToken source = vala_peek(p);
        vala_expect(p, V_ID, "a local array or view to iterate");
        uint16_t local = local_index(check, source);
        uint16_t owner = array_owner(check, local);
        vala_expect(p, ')', "')' after foreach");
        record_use(check, local);
        uint16_t bindings = check->binding_count, loan = check->local_count;
        add_local(check, (CfStr){0}, VIEW_BORROW, owner, V_NONE, check->locals[local].rank);
        size_t head = new_block(check), body = new_block(check), done = new_block(check);
        check->blocks[check->block].next = head;
        check->blocks[head].next = body;
        check->blocks[head].alternate = done;
        check->block = body;
        add_local(check, name, VIEW_SCALAR, V_NONE, V_NONE, 0);
        check_scope(check);
        /* Iteration still uses the original storage after the body. */
        record_use(check, loan);
        check->blocks[check->block].next = head;
        check->block = done;
        check->binding_count = bindings;
    } else if (vala_take_word(p, CF_STR_LIT("try"))) {
        check_try(check);
    } else if (vala_take_word(p, CF_STR_LIT("throw"))) {
        check_throw(check);
    } else if (vala_take_checked_idle(p, &p->unit->functions[check->function])) {
        emit_event(check, (ViewEvent){.op = VIEW_SUSPEND, .line = p->unit->tokens[p->pos - 2].line});
    } else if (vala_take_word(p, CF_STR_LIT("yield"))) {
        check_async_wait(check, p->unit->tokens[p->pos - 1].line);
        vala_expect(p, ';', "';' after the checked yield");
    } else if (vala_take_word(p, CF_STR_LIT("return"))) {
        const VFunction *fn = &p->unit->functions[check->function];
        if (returns_view(fn)) {
            int line = vala_line(p);
            uint16_t origin = check_view_expression(check);
            if (check->locals[origin].kind != VIEW_PARAMETER ||
                check->locals[origin].parameter != borrowed_input(p->unit, fn))
                cf_die(line, "Vala: returned view must be borrowed from its array parameter");
        } else if (vala_kind(p) != ';') {
            check_expression(check);
        }
        vala_expect(p, ';', "';' after the checked return");
        check->blocks[check->block].next = check->exit;
        check->block = new_block(check);
    } else if (!vala_take(p, ';')) {
        if (vala_at_word(p, CF_STR_LIT("GLib"))) {
            check_hash_table_local(check);
            p->depth--;
            return;
        }
        bool unowned = vala_take_word(p, CF_STR_LIT("unowned"));
        bool integer = vala_take_word(p, CF_STR_LIT("int"));
        if (unowned && vala_take_word(p, CF_STR_LIT("string"))) {
            check_hash_entry(check);
        } else if (unowned || integer || vala_take_word(p, CF_STR_LIT("bool"))) {
            if (unowned && !integer)
                cf_die(vala_line(p), "Vala: --checked-views supports unowned int arrays");
            check_local(check, unowned, integer);
        } else {
            VToken token = vala_peek(p);
            vala_expect(p, V_ID, "a checked assignment or call");
            if (vala_kind(p) == '(') {
                check_call(check, token, false, false);
            } else {
                uint16_t local = local_index(check, token);
                if (check->locals[local].kind == VIEW_TABLE) {
                    check_hash_method(check, local, false);
                } else if (vala_take(p, '[')) {
                    check_indices(check, check->locals[local].rank);
                    vala_expect(p, '=', "'=' after the checked index");
                    check_expression(check);
                    record_write_access(check, local, token.line, false);
                } else if (vala_take(p, V_ADD_EQ)) {
                    if (check->locals[local].rank != 1)
                        cf_die(token.line, "Vala: append requires a one-dimensional array");
                    check_expression(check);
                    record_write_access(check, local, token.line, true);
                } else {
                    vala_expect(p, '=', "'=' in a checked assignment");
                    if (check->locals[local].kind == VIEW_SCALAR) {
                        check_expression(check);
                    } else {
                        check_new_array(check, check->locals[local].rank);
                        record_write_access(check, local, token.line, true);
                    }
                }
            }
            vala_expect(p, ';', "';' after the checked statement");
        }
    }
    p->depth--;
}

static void add_live(uint64_t *live, uint16_t local) {
    live[local / 64] |= UINT64_C(1) << (local % 64);
}

static void transfer_liveness(ViewCheck *check, const ViewEvent *event, uint64_t *live, bool validate) {
    switch (event->op) {
    case VIEW_USE:
        add_live(live, event->local);
        break;
    case VIEW_DEFINE:
        /* A declaration in a loop makes a fresh view each iteration. */
        live[event->local / 64] &= ~(UINT64_C(1) << (event->local % 64));
        break;
    case VIEW_WRITE:
        if (validate && has_view(check, event->local, live))
            reject_write(&check->locals[event->local], event->line, event->replace);
        break;
    case VIEW_SUSPEND:
        if (validate) {
            for (size_t w = 0; w < VIEW_WORDS; w++) {
                if (!live[w]) continue;
                CfStr name = check->locals[w * 64 + __builtin_ctzll(live[w])].name;
                cf_die(event->line, "Vala: unowned view '%.*s' is live across yield", CF_STR_FMT(name));
            }
        }
        break;
    case VIEW_CALL:
        for (size_t i = event->first_call; i < event->end_call; i++) {
            uint16_t local = check->calls[i].local;
            if (check->locals[local].kind == VIEW_BORROW) add_live(live, local);
        }
        if (validate)
            for (size_t i = event->first_call; i < event->end_call; i++)
                check->calls[i].borrowed = has_view(check, check->calls[i].owner, live);
        break;
    }
}

static void block_liveness(ViewCheck *check, const ViewBlock *block, uint64_t *live, bool validate) {
    for (size_t w = 0; w < VIEW_WORDS; w++) {
        live[w] = block->next == NO_VIEW_EDGE ? 0 : check->blocks[block->next].live[w];
        if (block->alternate != NO_VIEW_EDGE) live[w] |= check->blocks[block->alternate].live[w];
    }
    for (size_t i = block->last; i != NO_VIEW_EDGE; i = check->events[i].previous)
        transfer_liveness(check, &check->events[i], live, validate);
}

static void check_liveness(ViewCheck *check) {
    uint64_t live[VIEW_WORDS];
    /* A view used on either successor path stays live before the split. */
    bool changed;
    do {
        changed = false;
        for (size_t b = check->block_count; b-- > 0;) {
            ViewBlock *block = &check->blocks[b];
            block_liveness(check, block, live, false);
            for (size_t w = 0; w < VIEW_WORDS; w++) {
                changed |= block->live[w] != live[w];
                block->live[w] = live[w];
            }
        }
    } while (changed);
    for (size_t b = 0; b < check->block_count; b++)
        block_liveness(check, &check->blocks[b], live, true);
}

static void check_function(ViewCheck *check, const VFunction *fn) {
    VParser *p = check->parser;
    int line = p->unit->tokens[fn->body].line;
    if (fn->space.len || fn->record != V_NO_RECORD ||
        (fn->result.array && !returns_view(fn)) || fn->result.stars ||
        (fn->result.base != TY_I32 && fn->result.base != TY_BOOL && fn->result.base != TY_VOID) ||
        (fn->entry && fn->count))
        cf_die(line, "Vala: --checked-views requires top-level functions and a parameterless main");
    if (fn->async && fn->result.array)
        cf_die(line, "Vala: checked async results must be scalar or void");
    if (fn->async && fn->entry && fn->error_count)
        cf_die(line, "Vala: checked async main must handle errors locally");
    uint16_t input = returns_view(fn) ? borrowed_input(p->unit, fn) : V_NONE;
    if (returns_view(fn) && input == V_NONE)
        cf_die(line, "Vala: a borrowed result requires exactly one array parameter");
    check->local_count = check->binding_count = 0;
    check->block_count = check->event_count = 0;
    check->has_borrows = false;
    check->handler = NO_VIEW_EDGE;
    size_t entry = new_block(check);
    check->block = entry;
    check->exit = new_block(check);
    for (uint8_t i = 0; i < fn->count; i++) {
        const VParam *param = &p->unit->params[fn->params + i];
        if (param->mode != V_IN || param->initializer || param->type.stars || param->type.nullable ||
            (param->type.base != TY_I32 && (param->type.array || param->type.base != TY_BOOL)))
            cf_die(line, "Vala: --checked-views parameters must be int, bool, or int array input values");
        if (fn->async && param->type.array)
            cf_die(line, "Vala: checked async parameters must be scalar");
        add_local(check, param->name, param->type.array ? VIEW_PARAMETER : VIEW_SCALAR, V_NONE, i, param->type.array);
    }
    if (fn->requires) {
        p->pos = fn->requires;
        while (vala_take_word(p, CF_STR_LIT("requires"))) check_condition(check);
    }
    if (fn->ensures) {
        check->block = check->exit;
        p->pos = fn->ensures;
        uint16_t result = check->local_count;
        if (fn->result.base != TY_VOID)
            add_local(check, CF_STR_LIT("result"), returns_view(fn) ? VIEW_BORROW : VIEW_SCALAR, input, V_NONE,
                      fn->result.array);
        while (vala_take_word(p, CF_STR_LIT("ensures"))) check_condition(check);
        if (returns_view(fn)) record_use(check, result);
        check->binding_count = fn->count;
    }
    check->block = entry;
    p->pos = fn->body;
    check_statement(check);
    check->blocks[check->block].next = check->exit;
    if (check->has_borrows) check_liveness(check);
}

void vala_check_views(VParser *p) {
    VUnit *u = p->unit;
    ViewCheck check = {.parser = p, .writes = calloc(u->function_count, sizeof(*check.writes))};
    if (u->function_count && !check.writes) cf_die(0, "Vala: cannot allocate checked call effects");
    uint32_t saved = p->pos;
    for (uint16_t i = 0; i < u->function_count; i++) {
        if (u->functions[i].external) continue;
        check.function = i;
        check_function(&check, &u->functions[i]);
    }
    p->pos = saved;

    /* All checked functions have non-escaping parameters. Propagate writes
     * through forwarded arguments until even recursive call summaries settle. */
    bool changed;
    do {
        changed = false;
        for (size_t i = 0; i < check.call_count; i++) {
            const ViewCall *site = &check.calls[i];
            uint16_t arg = site->argument;
            if (!(check.writes[site->callee][arg / 64] & (UINT64_C(1) << (arg % 64)))) continue;
            if (site->borrowed)
                cf_die(site->line, "Vala: call to '%.*s' may write storage with a live unowned view",
                       CF_STR_FMT(u->functions[site->callee].name));
            if (site->parameter != V_NONE)
                changed |= record_write(&check, site->caller, site->parameter);
        }
    } while (changed);
    for (uint16_t i = 0; i < u->function_count; i++) {
        const VFunction *fn = &u->functions[i];
        if (fn->external || !returns_view(fn)) continue;
        uint16_t input = borrowed_input(u, fn);
        if (check.writes[i][input / 64] & (UINT64_C(1) << (input % 64)))
            cf_die(u->tokens[fn->body].line, "Vala: a borrowed-result function must leave its input read-only");
    }
    free(check.events);
    free(check.blocks);
    free(check.calls);
    free(check.writes);
}
