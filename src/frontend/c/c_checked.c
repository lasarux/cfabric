#include "c_synth_internal.h"
#include "checked.h"

#define MAX_CHECKED_C_OPS 2048
#define NO_BLOCK UINT16_MAX

typedef struct {
    CfCheckedFunction fn;
    CfCheckedBlock blocks[CF_CHECKED_MAX_BLOCKS];
    CfCheckedOp ops[MAX_CHECKED_C_OPS];
    CfCheckedPlace places[MAX_LOCALS];
    uint16_t bindings[MAX_LOCALS];
    uint16_t loans[MAX_LOCALS];
    uint16_t owners[MAX_LOCALS];
    uint16_t resize_core, malloc_external, free_external, create_thread_external, join_thread_external;
    uint16_t binding_count, scope_base, block, depth;
} CheckedC;

static bool take(uint16_t kind) {
    if (peek_kind() != kind) return false;
    cf_token_pos++;
    return true;
}

static bool at_word(CfStr word) {
    return peek_kind() == TOK_IDENT && cf_str_eq(tok_name(cur_tok()), word);
}

static bool take_word(CfStr word) {
    if (!at_word(word)) return false;
    cf_token_pos++;
    return true;
}

static CfCheckedSpan span(const Token *token) {
    return (CfCheckedSpan){.line = token->line};
}

static CfCheckedType parse_scalar_type(void) {
    if (take(TOK_KW_BOOL)) return CF_CHECKED_BOOL;
    take(TOK_KW_SIGNED);
    if (!take(TOK_KW_LONG) || !take(TOK_KW_LONG))
        cf_die((int)cur_line(), "--checked C supports _Bool and signed long long types");
    take(TOK_KW_INT);
    return CF_CHECKED_I64;
}

static bool local_reference(CfCheckedType type) {
    return type >= CF_CHECKED_SHARED_BOOL && type <= CF_CHECKED_EXCLUSIVE_I64;
}

static bool slice_owner(CfCheckedType type) {
    return type == CF_CHECKED_OWNED_SLICE_I64 || type == CF_CHECKED_OWNED_ATOMIC_SLICE_I64;
}

static bool slice_reference(CfCheckedType type) {
    return type == CF_CHECKED_SHARED_SLICE_I64 || type == CF_CHECKED_EXCLUSIVE_SLICE_I64 ||
           type == CF_CHECKED_ATOMIC_SLICE_I64;
}

static bool checked_declaration(void) {
    return at_word(CF_STR_LIT("__checked_slice")) || at_word(CF_STR_LIT("__checked_view")) ||
           at_word(CF_STR_LIT("__checked_mut_view")) || at_word(CF_STR_LIT("__checked_thread")) ||
           at_word(CF_STR_LIT("__checked_ref")) || at_word(CF_STR_LIT("__checked_shared_thread")) ||
           at_word(CF_STR_LIT("__checked_atomic_slice")) || at_word(CF_STR_LIT("__checked_atomic_view"));
}

static CfCheckedType pointee(CfCheckedType type) {
    return type == CF_CHECKED_SHARED_BOOL || type == CF_CHECKED_EXCLUSIVE_BOOL ? CF_CHECKED_BOOL : CF_CHECKED_I64;
}

static const Token *parse_name(void) {
    const Token *token = cur_tok();
    expect_tok(TOK_IDENT, "a name in --checked C");
    return token;
}

static uint16_t add_place(CheckedC *c, CfCheckedType type, CfStr name, uint32_t line) {
    if (c->fn.place_count == MAX_LOCALS)
        cf_die((int)line, "--checked C place capacity exceeded");
    uint16_t id = c->fn.place_count++;
    c->places[id] = (CfCheckedPlace){name, type};
    c->loans[id] = WIRE_NONE;
    return id;
}

static uint16_t bind_place(CheckedC *c, CfCheckedType type, const Token *token) {
    CfStr name = tok_name(token);
    for (unsigned i = c->scope_base; i < c->binding_count; i++) {
        if (cf_str_eq(name, c->places[c->bindings[i]].name))
            cf_die((int)token->line, "redefinition of '%.*s'", CF_STR_FMT(name));
    }
    uint16_t place = add_place(c, type, name, token->line);
    c->bindings[c->binding_count++] = place;
    return place;
}

static uint16_t find_place(const CheckedC *c, const Token *token) {
    CfStr name = tok_name(token);
    for (unsigned i = c->binding_count; i > 0; i--) {
        uint16_t place = c->bindings[i - 1];
        if (cf_str_eq(name, c->places[place].name)) return place;
    }
    cf_die((int)token->line, "unknown local '%.*s' in --checked C", CF_STR_FMT(name));
}

static uint16_t new_block(CheckedC *c) {
    if (c->fn.block_count == CF_CHECKED_MAX_BLOCKS)
        cf_die((int)cur_line(), "--checked C block capacity exceeded");
    uint16_t id = c->fn.block_count++;
    c->blocks[id] = (CfCheckedBlock){.first_op = c->fn.op_count};
    return id;
}

static void write_place(CheckedC *c, uint16_t dest, CfCheckedOp op);
static uint16_t materialize(CheckedC *c, CfCheckedType type, CfCheckedOp value);

static CfCheckedOp parse_value(CheckedC *c, CfCheckedType type, bool allow_index) {
    const Token *token = cur_tok();
    if (take(TOK_STAR)) {
        const Token *name = parse_name();
        uint16_t source = find_place(c, name);
        CfCheckedType ref = c->places[source].type;
        if (!local_reference(ref) || pointee(ref) != type)
            cf_die((int)name->line, "--checked C dereference requires a matching local borrow");
        return (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_LOAD, .value.source = source};
    }
    if (take(TOK_IDENT)) {
        uint16_t source = find_place(c, token);
        if (allow_index && take(TOK_LBRACK)) {
            if (type != CF_CHECKED_I64 || !slice_reference(c->places[source].type))
                cf_die((int)token->line, "--checked C indexing requires a slice view");
            uint16_t index = materialize(c, CF_CHECKED_I64, parse_value(c, CF_CHECKED_I64, false));
            expect_tok(TOK_RBRACK, "']' after the checked index");
            return (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_LOAD_INDEX,
                                 .value.indexed = {.place = source, .index = index}};
        }
        if (c->places[source].type != type)
            cf_die((int)token->line, "--checked C copies require matching types");
        return (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_COPY, .value.source = source};
    }

    int64_t value;
    if (take(TOK_KW_TRUE)) {
        value = 1;
    } else if (take(TOK_KW_FALSE)) {
        value = 0;
    } else {
        bool negative = take(TOK_MINUS);
        if (!negative) take(TOK_PLUS);
        const Token *literal = cur_tok();
        expect_tok(TOK_INT, "a signed integer literal or a local name in --checked C");
        value = negative ? -literal->val : literal->val;
    }
    if (type == CF_CHECKED_BOOL) value = value != 0;
    return (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_CONST, .value.constant = value};
}

static void write_place(CheckedC *c, uint16_t dest, CfCheckedOp op) {
    if (c->fn.op_count == MAX_CHECKED_C_OPS)
        cf_die((int)op.span.line, "--checked C operation capacity exceeded");
    op.dest = dest;
    c->ops[c->fn.op_count++] = op;
    c->blocks[c->block].op_count++;
}

static uint16_t materialize(CheckedC *c, CfCheckedType type, CfCheckedOp value) {
    if (value.opcode == CF_CHECKED_COPY) return value.value.source;
    uint16_t place = add_place(c, type, (CfStr){0}, value.span.line);
    write_place(c, place, value);
    return place;
}

static void parse_statement(CheckedC *c);

static void end_loans(CheckedC *c, uint16_t first, CfCheckedSpan location) {
    for (uint16_t i = c->binding_count; i > first; i--) {
        uint16_t loan = c->loans[c->bindings[i - 1]];
        if (loan != WIRE_NONE)
            write_place(c, WIRE_NONE, (CfCheckedOp){
                .span = location, .opcode = CF_CHECKED_END_LOAN, .value.loan = loan,
            });
    }
}

static void parse_strong_initializer(CheckedC *c, uint16_t dest) {
    CfCheckedSpan location = span(cur_tok());
    CfCheckedOpcode op = CF_CHECKED_RETAIN;
    if (!take_word(CF_STR_LIT("__checked_retain"))) {
        if (!take_word(CF_STR_LIT("__checked_move_ref")))
            cf_die((int)location.line, "initialize a strong handle with __checked_retain or __checked_move_ref");
        op = CF_CHECKED_MOVE;
    }
    expect_tok(TOK_LPAREN, "'(' before the strong handle");
    uint16_t source = find_place(c, parse_name());
    expect_tok(TOK_RPAREN, "')' after the strong handle");
    write_place(c, dest, (CfCheckedOp){.span = location, .opcode = op, .value.source = source});
}

static void parse_local(CheckedC *c) {
    bool shared = take(TOK_KW_CONST);
    CfCheckedType type;
    if (!shared && take_word(CF_STR_LIT("__checked_slice"))) {
        type = CF_CHECKED_OWNED_SLICE_I64;
    } else if (!shared && take_word(CF_STR_LIT("__checked_atomic_slice"))) {
        type = CF_CHECKED_OWNED_ATOMIC_SLICE_I64;
    } else if (!shared && take_word(CF_STR_LIT("__checked_atomic_view"))) {
        type = CF_CHECKED_ATOMIC_SLICE_I64;
    } else if (!shared && take_word(CF_STR_LIT("__checked_ref"))) {
        type = CF_CHECKED_STRONG_I64;
    } else if (!shared && take_word(CF_STR_LIT("__checked_thread"))) {
        type = CF_CHECKED_THREAD_I64;
    } else if (!shared && take_word(CF_STR_LIT("__checked_shared_thread"))) {
        type = CF_CHECKED_SHARED_THREAD_I64;
    } else if (!shared && take_word(CF_STR_LIT("__checked_view"))) {
        type = CF_CHECKED_SHARED_SLICE_I64;
    } else if (!shared && take_word(CF_STR_LIT("__checked_mut_view"))) {
        type = CF_CHECKED_EXCLUSIVE_SLICE_I64;
    } else {
        type = parse_scalar_type();
        bool pointer = take(TOK_STAR);
        if (shared && !pointer)
            cf_die((int)cur_line(), "expected '*' in a checked shared borrow declaration");
        if (pointer)
            type = type == CF_CHECKED_BOOL ? (shared ? CF_CHECKED_SHARED_BOOL : CF_CHECKED_EXCLUSIVE_BOOL) :
                                            (shared ? CF_CHECKED_SHARED_I64 : CF_CHECKED_EXCLUSIVE_I64);
    }
    uint16_t dest = bind_place(c, type, parse_name());
    if (type == CF_CHECKED_THREAD_I64 || type == CF_CHECKED_SHARED_THREAD_I64) {
        if (c->depth != 1)
            cf_die((int)cur_line(), "declare checked thread handles in the outer function block");
    } else if (type == CF_CHECKED_STRONG_I64) {
        if (c->depth != 1)
            cf_die((int)cur_line(), "declare checked strong handles in the outer function block");
        c->owners[c->fn.drop_count++] = dest;
        if (take(TOK_ASSIGN)) parse_strong_initializer(c, dest);
    } else if (slice_owner(type)) {
        if (c->depth != 1)
            cf_die((int)cur_line(), "declare checked slice owners in the outer function block");
        c->owners[c->fn.drop_count++] = dest;
        if (take(TOK_ASSIGN)) {
            if (!take_word(CF_STR_LIT("__checked_move_slice")))
                cf_die((int)cur_line(), "initialize a live slice with __checked_move_slice");
            expect_tok(TOK_LPAREN, "'(' after __checked_move_slice");
            const Token *name = parse_name();
            uint16_t source = find_place(c, name);
            expect_tok(TOK_RPAREN, "')' after the moved slice");
            write_place(c, dest, (CfCheckedOp){.span = span(name), .opcode = CF_CHECKED_MOVE, .value.source = source});
        }
    } else if (local_reference(type) || slice_reference(type)) {
        expect_tok(TOK_ASSIGN, "an initializer for the local borrow");
        const Token *start = cur_tok();
        bool borrow = take(TOK_AMP);
        uint16_t source = find_place(c, parse_name());
        CfCheckedType referent = type == CF_CHECKED_ATOMIC_SLICE_I64 ? CF_CHECKED_OWNED_ATOMIC_SLICE_I64 :
                                 slice_reference(type) ? CF_CHECKED_OWNED_SLICE_I64 : pointee(type);
        bool entry = borrow && c->places[source].type == CF_CHECKED_OWNED_SLICE_I64 && take(TOK_LBRACK);
        bool strong = borrow && c->places[source].type == CF_CHECKED_STRONG_I64;
        if (entry && type != CF_CHECKED_SHARED_I64)
            cf_die((int)start->line, "--checked C entry borrow requires 'const long long *'");
        if (strong && type != CF_CHECKED_SHARED_I64)
            cf_die((int)start->line, "a strong handle permits only 'const long long *' borrows");
        if (!entry && !strong && c->places[source].type != (borrow ? referent : type))
            cf_die((int)start->line, "--checked C borrow requires a matching local");
        if (borrow) {
            if (c->fn.loan_count == CF_CHECKED_MAX_LOANS)
                cf_die((int)start->line, "--checked C loan capacity exceeded");
            uint16_t loan = c->fn.loan_count++;
            c->loans[dest] = loan;
            if (entry) {
                uint16_t index = materialize(c, CF_CHECKED_I64, parse_value(c, CF_CHECKED_I64, false));
                expect_tok(TOK_RBRACK, "']' after the checked entry index");
                write_place(c, dest, (CfCheckedOp){
                    .span = span(start), .opcode = CF_CHECKED_BORROW_INDEX,
                    .value.indexed = {source, index, loan},
                });
            } else {
                write_place(c, dest, (CfCheckedOp){
                    .span = span(start), .opcode = CF_CHECKED_BORROW, .value.borrow = {source, loan},
                });
            }
        } else {
            write_place(c, dest, (CfCheckedOp){.span = span(start), .opcode = CF_CHECKED_COPY, .value.source = source});
        }
    } else if (take(TOK_ASSIGN)) {
        write_place(c, dest, parse_value(c, type, true));
    }
    expect_tok(TOK_SEMI, "';' after a checked local declaration");
}

static void parse_compound(CheckedC *c, bool function_body) {
    if (c->depth == CF_CHECKED_MAX_BLOCKS)
        cf_die((int)cur_line(), "--checked C nesting capacity exceeded");
    c->depth++;
    expect_tok(TOK_LBRACE, "'{' in --checked C");
    uint16_t saved_base = c->scope_base;
    uint16_t saved_count = c->binding_count;
    if (!function_body) c->scope_base = saved_count;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        if (c->block == NO_BLOCK)
            cf_die((int)cur_line(), "unreachable statement is outside the --checked C subset");
        uint16_t kind = peek_kind();
        if (kind == TOK_KW_BOOL || kind == TOK_KW_LONG || kind == TOK_KW_SIGNED ||
            kind == TOK_KW_CONST || checked_declaration()) {
            parse_local(c);
        } else {
            parse_statement(c);
        }
    }
    CfCheckedSpan end = span(cur_tok());
    expect_tok(TOK_RBRACE, "'}' in --checked C");
    if (c->block != NO_BLOCK && c->fn.loan_count) end_loans(c, saved_count, end);
    c->scope_base = saved_base;
    c->binding_count = saved_count;
    c->depth--;
}

static void branch_join(CheckedC *c, uint16_t from, uint16_t to, CfCheckedSpan location) {
    if (from != NO_BLOCK)
        c->blocks[from].term = (CfCheckedTerm){.span = location, .kind = CF_CHECKED_GOTO, .target = to};
}

static uint16_t parse_condition_place(CheckedC *c, const char *statement) {
    const Token *name = parse_name();
    uint16_t place = find_place(c, name);
    if (c->places[place].type != CF_CHECKED_BOOL)
        cf_die((int)name->line, "--checked C %s requires a _Bool local or parameter", statement);
    return place;
}

static uint16_t parse_thread_worker(void) {
    const Token *token = parse_name();
    CfStr name = tok_name(token);
    for (uint32_t core = 0; core < g_cf.core_count; core++) {
        const IPCore *candidate = &g_cf.cores[core];
        if (candidate->checked_thread_worker && cf_str_eq(name, cf_str_cstr(candidate->name)))
            return (uint16_t)core;
    }
    cf_die((int)token->line, "spawn requires a previously defined checked thread worker '%.*s'", CF_STR_FMT(name));
}

static void parse_if(CheckedC *c, CfCheckedSpan location) {
    expect_tok(TOK_LPAREN, "'(' after if");
    CfCheckedTerm condition = {.span = span(cur_tok()), .kind = CF_CHECKED_BRANCH};
    if (take_word(CF_STR_LIT("__checked_alloc_slice"))) condition.kind = CF_CHECKED_ALLOC_SLICE;
    else if (take_word(CF_STR_LIT("__checked_alloc_ref"))) condition.kind = CF_CHECKED_ALLOC_STRONG;
    else if (take_word(CF_STR_LIT("__checked_resize_slice"))) condition.kind = CF_CHECKED_RESIZE_SLICE;
    else if (take_word(CF_STR_LIT("__checked_spawn_thread"))) condition.kind = CF_CHECKED_SPAWN_THREAD;
    if (condition.kind == CF_CHECKED_BRANCH) {
        condition.value = parse_condition_place(c, "if");
    } else {
        expect_tok(TOK_LPAREN, "'(' after the checked operation");
        condition.value = find_place(c, parse_name());
        expect_tok(TOK_COMMA, "',' between checked operands");
        if (condition.kind == CF_CHECKED_SPAWN_THREAD) {
            condition.length = find_place(c, parse_name());
            expect_tok(TOK_COMMA, "',' before the checked thread worker");
            uint16_t worker = parse_thread_worker();
            if (c->fn.thread_worker_core != WIRE_NONE && worker != c->fn.thread_worker_core)
                cf_die((int)location.line, "a checked function can spawn one worker definition");
            c->fn.thread_worker_core = worker;
        } else {
            condition.length = materialize(c, CF_CHECKED_I64, parse_value(c, CF_CHECKED_I64, true));
        }
        expect_tok(TOK_RPAREN, "')' after the checked operands");
    }
    expect_tok(TOK_RPAREN, "')' after the checked condition");

    CfCheckedTerm *branch = &c->blocks[c->block].term;
    condition.target = new_block(c);
    *branch = condition;
    c->block = branch->target;
    parse_statement(c);
    uint16_t then_end = c->block;

    if (!take(TOK_KW_ELSE)) {
        c->block = new_block(c);
        branch->otherwise = c->block;
        branch_join(c, then_end, c->block, location);
        return;
    }
    branch->otherwise = new_block(c);
    c->block = branch->otherwise;
    parse_statement(c);
    uint16_t else_end = c->block;
    if (then_end != NO_BLOCK || else_end != NO_BLOCK) {
        c->block = new_block(c);
        branch_join(c, then_end, c->block, location);
        branch_join(c, else_end, c->block, location);
    }
}

static void parse_while(CheckedC *c, CfCheckedSpan location) {
    expect_tok(TOK_LPAREN, "'(' after while");
    uint16_t condition = parse_condition_place(c, "while");
    expect_tok(TOK_RPAREN, "')' after the checked loop condition");

    uint16_t head = new_block(c);
    branch_join(c, c->block, head, location);
    uint16_t body = new_block(c);
    c->block = body;
    parse_statement(c);
    uint16_t exit = new_block(c);
    branch_join(c, c->block, head, location);
    c->blocks[head].term = (CfCheckedTerm){
        .span = location, .kind = CF_CHECKED_BRANCH, .value = condition, .target = body, .otherwise = exit,
    };
    c->block = exit;
}

static void checked_return(CheckedC *c, CfCheckedOp value) {
    uint16_t place;
    if (value.opcode == CF_CHECKED_COPY && !c->fn.loan_count) {
        place = value.value.source;
    } else {
        place = add_place(c, c->fn.result, (CfStr){0}, value.span.line);
        write_place(c, place, value);
    }
    if (c->fn.loan_count) end_loans(c, 0, value.span);
    c->blocks[c->block].term = (CfCheckedTerm){
        .span = value.span, .kind = CF_CHECKED_RETURN, .value = place,
    };
    c->block = NO_BLOCK;
}

static void parse_statement(CheckedC *c) {
    const Token *token = cur_tok();
    if (peek_kind() == TOK_LBRACE) {
        parse_compound(c, false);
    } else if (take(TOK_KW_IF)) {
        parse_if(c, span(token));
    } else if (take(TOK_KW_WHILE)) {
        parse_while(c, span(token));
    } else if (take_word(CF_STR_LIT("__checked_yield"))) {
        if (!c->fn.task_entry) cf_die((int)token->line, "__checked_yield requires a checked coroutine");
        expect_tok(TOK_LPAREN, "'(' after __checked_yield");
        expect_tok(TOK_RPAREN, "')' after __checked_yield");
        expect_tok(TOK_SEMI, "';' after __checked_yield");
        uint16_t before = c->block;
        c->block = new_block(c);
        c->blocks[before].term = (CfCheckedTerm){.span = span(token), .kind = CF_CHECKED_YIELD, .target = c->block};
    } else if (take(TOK_KW_RETURN)) {
        CfCheckedOp value = c->fn.thread_entry ? (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_CONST} :
                                               parse_value(c, c->fn.result, true);
        expect_tok(TOK_SEMI, "';' after the checked return value");
        checked_return(c, value);
    } else if (take_word(CF_STR_LIT("__checked_release_slice")) || take_word(CF_STR_LIT("__checked_release_ref"))) {
        bool strong = cf_str_eq(tok_name(token), CF_STR_LIT("__checked_release_ref"));
        expect_tok(TOK_LPAREN, "'(' after the release operation");
        const Token *name = parse_name();
        uint16_t dest = find_place(c, name);
        if (strong ? c->places[dest].type != CF_CHECKED_STRONG_I64 : !slice_owner(c->places[dest].type))
            cf_die((int)name->line, "release requires a matching checked owner");
        expect_tok(TOK_RPAREN, "')' after the checked owner");
        expect_tok(TOK_SEMI, "';' after release");
        write_place(c, dest, (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_RELEASE});
    } else if (take_word(CF_STR_LIT("__checked_join_thread"))) {
        expect_tok(TOK_LPAREN, "'(' after __checked_join_thread");
        uint16_t handle = find_place(c, parse_name());
        uint16_t dest = WIRE_NONE;
        if (c->places[handle].type != CF_CHECKED_SHARED_THREAD_I64) {
            expect_tok(TOK_COMMA, "',' before the joined slice destination");
            dest = find_place(c, parse_name());
        }
        expect_tok(TOK_RPAREN, "')' after checked join operands");
        expect_tok(TOK_SEMI, "';' after checked join");
        write_place(c, dest, (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_JOIN_THREAD,
                                          .value.source = handle});
    } else if (take(TOK_STAR)) {
        const Token *name = parse_name();
        uint16_t dest = find_place(c, name);
        CfCheckedType ref = c->places[dest].type;
        if (!local_reference(ref))
            cf_die((int)name->line, "--checked C indirect assignment requires a local borrow");
        expect_tok(TOK_ASSIGN, "'=' after the checked dereference");
        uint16_t source = materialize(c, pointee(ref), parse_value(c, pointee(ref), true));
        write_place(c, dest, (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_STORE, .value.source = source});
        expect_tok(TOK_SEMI, "';' after the checked assignment value");
    } else if (take(TOK_IDENT)) {
        uint16_t dest = find_place(c, token);
        CfCheckedType type = c->places[dest].type;
        if (take(TOK_LBRACK)) {
            if (!slice_reference(type)) cf_die((int)token->line, "--checked C indexing requires a slice view");
            uint16_t index = materialize(c, CF_CHECKED_I64, parse_value(c, CF_CHECKED_I64, false));
            expect_tok(TOK_RBRACK, "']' after the checked index");
            expect_tok(TOK_ASSIGN, "'=' after the checked index");
            uint16_t source = materialize(c, CF_CHECKED_I64, parse_value(c, CF_CHECKED_I64, true));
            write_place(c, dest, (CfCheckedOp){.span = span(token), .opcode = CF_CHECKED_STORE_INDEX,
                                              .value.indexed = {.place = source, .index = index}});
        } else if (type == CF_CHECKED_STRONG_I64) {
            expect_tok(TOK_ASSIGN, "'=' before a strong handle initializer");
            parse_strong_initializer(c, dest);
        } else {
            if (local_reference(type) || slice_reference(type) || slice_owner(type) ||
                type == CF_CHECKED_THREAD_I64 || type == CF_CHECKED_SHARED_THREAD_I64)
                cf_die((int)token->line, "--checked C borrow and owner bindings cannot be reassigned");
            expect_tok(TOK_ASSIGN, "a simple assignment in --checked C");
            write_place(c, dest, parse_value(c, type, true));
        }
        expect_tok(TOK_SEMI, "';' after the checked assignment value");
    } else if (!take(TOK_SEMI)) {
        cf_die((int)token->line, "unsupported statement in --checked C");
    }
}

static uint16_t libc_function(const char *name, CType result, const CType *params, uint8_t count) {
    uint16_t index = (uint16_t)g_cf.extern_count++;
    ExternFn *external = &g_cf.externs[index];
    *external = (ExternFn){.ret_type = result, .param_offset = cf_reserve_param_types(count), .num_params = count};
    strcpy(external->name, name);
    memcpy(g_cf.param_types + external->param_offset, params, count * sizeof(*params));
    return index;
}

static void native_argument(uint8_t index, uint16_t wire, int bytes) {
    uint16_t arg = cf_ir_append(OP_ARG, 0, index, wire, WIRE_NONE, WIRE_NONE, bytes);
    g_cf.nodes[arg].next = WIRE_NONE;
}

static uint16_t resize_slice(IPCore *core, uint16_t address, uint16_t old_bytes, uint16_t bytes, void *context) {
    const CheckedC *c = context;
    native_argument(0, address, 8);
    native_argument(1, old_bytes, 8);
    native_argument(2, bytes, 8);
    core->has_calls = true;
    return cf_ir_append(OP_CORE_CALL, 0, 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, c->resize_core);
}

static void release_heap(IPCore *core, uint16_t place, uint16_t address, void *context) {
    const CheckedC *c = context;
    (void)place;
    native_argument(0, address, 8);
    cf_ir_append(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, c->free_external);
    core->has_calls = true;
}

static uint16_t allocate_heap(IPCore *core, uint32_t bytes, void *context) {
    const CheckedC *c = context;
    uint16_t size = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(bytes));
    native_argument(0, size, 8);
    core->has_calls = true;
    return cf_ir_append(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, c->malloc_external);
}

static bool slice_libc_name(const char *name) {
    return !strcmp(name, "realloc") || !strcmp(name, "memset") || !strcmp(name, "free");
}

static bool thread_libc_name(const char *name) {
    return !strcmp(name, "pthread_create") || !strcmp(name, "pthread_join");
}

static bool strong_libc_name(const char *name) {
    return !strcmp(name, "malloc") || !strcmp(name, "free");
}

static void prepare_strong_runtime(CheckedC *c) {
    if (c->malloc_external != WIRE_NONE) return;
    for (uint32_t core = 0; core < g_cf.core_count; core++)
        if (strong_libc_name(g_cf.cores[core].name))
            cf_die(0, "cannot redefine '%s' in a checked C strong handle unit", g_cf.cores[core].name);
    if (g_cf.extern_count > MAX_EXTERNS - 2)
        cf_die(0, "--checked C strong handle runtime exceeds netlist capacity");
    CType pointer = {.base = TY_VOID, .ptr_depth = 1}, size = {.base = TY_U64};
    c->malloc_external = libc_function("malloc", pointer, &size, 1);
    if (c->free_external == WIRE_NONE)
        c->free_external = libc_function("free", (CType){.base = TY_VOID}, &pointer, 1);
}

static void prepare_thread_runtime(CheckedC *c) {
    if (c->create_thread_external != WIRE_NONE) return;
    for (uint32_t core = 0; core < g_cf.core_count; core++)
        if (thread_libc_name(g_cf.cores[core].name))
            cf_die(0, "cannot redefine '%s' in a checked C thread unit", g_cf.cores[core].name);
    if (g_cf.extern_count > MAX_EXTERNS - 2)
        cf_die(0, "--checked C thread runtime exceeds extern capacity");
    CType pointer = {.base = TY_VOID, .ptr_depth = 1}, status = {.base = TY_I32};
    c->create_thread_external = libc_function("pthread_create", status,
                                              (CType[]){pointer, pointer, pointer, pointer}, 4);
    c->join_thread_external = libc_function("pthread_join", status, (CType[]){pointer, pointer}, 2);
}

static uint16_t spawn_thread(IPCore *core, uint16_t worker, uint16_t record, void *context) {
    const CheckedC *c = context;
    uint16_t null = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    uint16_t entry = cf_ir_append(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, worker);
    native_argument(0, record, 8);
    native_argument(1, null, 8);
    native_argument(2, entry, 8);
    native_argument(3, record, 8);
    core->has_calls = true;
    uint16_t status = cf_ir_append(OP_EXTERN_CALL, 0, 4, WIRE_NONE, WIRE_NONE, WIRE_NONE, c->create_thread_external);
    return cf_ir_append(OP_UXTW, FLAG_PURE, 0, status, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t join_thread(IPCore *core, uint16_t thread, void *context) {
    const CheckedC *c = context;
    uint16_t null = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    native_argument(0, thread, 8);
    native_argument(1, null, 8);
    core->has_calls = true;
    uint16_t status = cf_ir_append(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, c->join_thread_external);
    return cf_ir_append(OP_UXTW, FLAG_PURE, 0, status, WIRE_NONE, WIRE_NONE, 0);
}

static void prepare_slice_runtime(CheckedC *c) {
    if (c->resize_core != WIRE_NONE) return;
    for (uint32_t core = 0; core < g_cf.core_count; core++)
        if (slice_libc_name(g_cf.cores[core].name))
            cf_die(0, "cannot redefine '%s' in a checked C slice unit", g_cf.cores[core].name);
    if (g_cf.core_count == MAX_CORES || g_cf.extern_count > MAX_EXTERNS - 3 ||
        g_cf.node_count > MAX_NODES - 19 || g_cf.label_count >= cf_label_limit())
        cf_die(0, "--checked C slice runtime exceeds netlist capacity");

    CType pointer = {.base = TY_VOID, .ptr_depth = 1}, size = {.base = TY_U64};
    uint16_t realloc_id = libc_function("realloc", pointer, (CType[]){pointer, size}, 2);
    uint16_t memset_id = libc_function("memset", pointer, (CType[]){pointer, {.base = TY_I32}, size}, 3);
    if (c->free_external == WIRE_NONE)
        c->free_external = libc_function("free", (CType){.base = TY_VOID}, &pointer, 1);
    c->resize_core = (uint16_t)g_cf.core_count++;
    IPCore *core = &g_cf.cores[c->resize_core];
    cf_reset_core(core);
    strcpy(core->name, "__cf_checked_resize_slice");
    core->is_static = core->is_defined = core->has_calls = true;
    core->has_checked_memory = core->no_inline = true;
    core->ret_type = pointer;
    core->num_params = 3;
    core->param_offset = cf_reserve_param_types(core->num_params);
    CType params[] = {pointer, size, size};
    memcpy(g_cf.param_types + core->param_offset, params, sizeof(params));
    core->start_node = g_cf.node_count;
    uint16_t values[3];
    for (uint16_t i = 0; i < core->num_params; i++) {
        cf_add_core_slot(core, (FlopSlot){0});
        cf_flop_count(core, false);
        values[i] = cf_ir_append(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, i);
    }

    native_argument(0, values[0], 8);
    native_argument(1, values[2], 8);
    uint16_t address = cf_ir_append(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, realloc_id);
    uint32_t done = cf_new_label(0);
    cf_ir_append(OP_BRZ, 0, 0, address, WIRE_NONE, WIRE_NONE, done);
    cf_ir_append(OP_BR_CMP, 0, CC_LS, values[2], values[1], WIRE_NONE, done);
    uint16_t tail = cf_ir_append(OP_ADD, FLAG_PURE, 0, address, values[1], WIRE_NONE, 0);
    uint16_t bytes = cf_ir_append(OP_SUB, FLAG_PURE, 0, values[2], values[1], WIRE_NONE, 0);
    uint16_t zero = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    native_argument(0, tail, 8);
    native_argument(1, zero, 4);
    native_argument(2, bytes, 8);
    cf_ir_append(OP_EXTERN_CALL, 0, 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, memset_id);
    cf_ir_append(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    cf_ir_append(OP_RET, 0, 0, address, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
}

static bool lower_function(CheckedC *c, CfCheckedScratch *scratch, CfCheckedError *error) {
    if (!c->fn.drop_count) return cf_checked_lower(&c->fn, scratch, error);
    bool slices = false, strong = false;
    for (uint16_t i = 0; i < c->fn.drop_count; i++) {
        CfCheckedType type = c->places[c->owners[i]].type;
        slices |= slice_owner(type);
        strong |= type == CF_CHECKED_STRONG_I64;
    }
    if (slices && slice_libc_name(c->fn.name))
        cf_die(0, "cannot redefine '%s' in a checked C slice unit", c->fn.name);
    if ((strong || c->fn.task_entry) && strong_libc_name(c->fn.name))
        cf_die(0, "cannot redefine '%s' in a checked C strong handle unit", c->fn.name);
    c->fn.drop_order = c->owners;
    for (uint16_t i = 0, j = c->fn.drop_count - 1; i < j; i++, j--) {
        uint16_t owner = c->owners[i];
        c->owners[i] = c->owners[j];
        c->owners[j] = owner;
    }
    if (!cf_checked_verify(&c->fn, scratch, error)) return false;
    if (g_cf.target_arch != ARCH_ARM64 || g_cf.target_os == CF_OS_WINDOWS ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)))
        cf_die(0, strong ? "--checked C strong handles require hosted ARM64 lowering" :
                           "--checked C heap slices require hosted ARM64 lowering");
    if (slices) prepare_slice_runtime(c);
    if (strong || c->fn.task_entry) prepare_strong_runtime(c);
    if (c->fn.thread_worker_core != WIRE_NONE) prepare_thread_runtime(c);
    const CfCheckedDropHook hook = {
        .emit = release_heap, .max_nodes = 2, .allocate = allocate_heap, .max_alloc_nodes = 3,
        .resize = resize_slice, .max_resize_nodes = 4,
        .spawn = spawn_thread, .join = join_thread, .max_spawn_nodes = 8, .max_join_nodes = 5,
        .context = c,
    };
    return cf_checked_lower_with_cleanup(&c->fn, scratch, &hook, error);
}

static void parse_function(CheckedC *c, CfCheckedScratch *scratch) {
    bool worker = take_word(CF_STR_LIT("__checked_worker"));
    bool task = !worker && take_word(CF_STR_LIT("__checked_coroutine"));
    CfCheckedType result = CF_CHECKED_I64;
    if (worker) expect_tok(TOK_KW_VOID, "'void' after __checked_worker");
    else result = parse_scalar_type();
    const Token *name_token = parse_name();
    char name[CF_IDENT_SIZE];
    cf_str_terminate(name, tok_name(name_token));
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (!strcmp(name, g_cf.cores[i].name))
            cf_die((int)name_token->line, "redefinition of function '%s'", name);
    }
    if (!strcmp(name, "main") || !strcmp(name, "__cf_init_globals") || !strcmp(name, "__cf_checked_resize_slice"))
        cf_die((int)name_token->line, "unsupported function name '%s' in --checked C", name);
    if (c->resize_core != WIRE_NONE && slice_libc_name(name))
        cf_die((int)name_token->line, "cannot redefine '%s' in a checked C slice unit", name);
    if (c->malloc_external != WIRE_NONE && strong_libc_name(name))
        cf_die((int)name_token->line, "cannot redefine '%s' in a checked C strong handle unit", name);
    if (c->create_thread_external != WIRE_NONE && thread_libc_name(name))
        cf_die((int)name_token->line, "cannot redefine '%s' in a checked C thread unit", name);

    c->fn = (CfCheckedFunction){
        .name = name, .places = c->places, .blocks = c->blocks, .ops = c->ops, .result = result,
        .infer_loan_ends = true, .thread_entry = worker, .task_entry = task, .thread_worker_core = WIRE_NONE,
    };
    c->binding_count = c->scope_base = c->depth = 0;
    c->block = new_block(c);
    expect_tok(TOK_LPAREN, "'(' after a checked function name");
    if (!take(TOK_KW_VOID) && peek_kind() != TOK_RPAREN) {
        do {
            if (c->fn.param_count == MAX_CALL_ARGS)
                cf_die((int)cur_line(), "--checked C parameter capacity exceeded");
            CfCheckedType type;
            if (worker && c->fn.param_count == 0 && take_word(CF_STR_LIT("__checked_mut_view")))
                type = CF_CHECKED_EXCLUSIVE_SLICE_I64;
            else if (worker && c->fn.param_count == 0 && take_word(CF_STR_LIT("__checked_view")))
                type = CF_CHECKED_SHARED_SLICE_I64;
            else if (worker && c->fn.param_count == 0 && take_word(CF_STR_LIT("__checked_atomic_view")))
                type = CF_CHECKED_ATOMIC_SLICE_I64;
            else
                type = parse_scalar_type();
            bind_place(c, type, parse_name());
            c->fn.param_count++;
        } while (take(TOK_COMMA));
    }
    expect_tok(TOK_RPAREN, "')' after the checked parameters");
    parse_compound(c, true);
    if (c->block != NO_BLOCK && worker)
        checked_return(c, (CfCheckedOp){.span = span(&g_cf.tokens[cf_token_pos - 1]), .opcode = CF_CHECKED_CONST});
    if (c->block != NO_BLOCK)
        cf_die((int)g_cf.tokens[cf_token_pos - 1].line, "checked function '%s' can reach its end without returning", name);

    CfCheckedError error;
    if (!lower_function(c, scratch, &error)) {
        if (error.loan_span.line)
            cf_die((int)error.span.line, "%s '%.*s' in '%s' (borrow starts at line %u)",
                   error.message, CF_STR_FMT(error.place), name, error.loan_span.line);
        if (error.place.len)
            cf_die((int)error.span.line, "%s '%.*s' in '%s'", error.message, CF_STR_FMT(error.place), name);
        cf_die((int)(error.span.line ? error.span.line : name_token->line), "%s in '%s'", error.message, name);
    }
}

void cf_synth_checked_c(void) {
    cf_reset_ir();
    cf_token_pos = 0;
    CheckedC builder;
    builder.resize_core = WIRE_NONE;
    builder.malloc_external = builder.free_external = WIRE_NONE;
    builder.create_thread_external = WIRE_NONE;
    CfCheckedScratch scratch;
    if (peek_kind() == TOK_EOF) cf_die((int)cur_line(), "--checked C requires a function definition");
    while (peek_kind() != TOK_EOF) parse_function(&builder, &scratch);
}
