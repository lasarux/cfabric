#include "internal.h"
#include <stdlib.h>
#include <string.h>

#define RS_ARENA_CHUNK_SIZE 16384

void *rs_alloc(RsArena *arena, size_t size) {
    size = (size + 7u) & ~(size_t)7u;
    RsArenaChunk *chunk = arena->head;
    if (!chunk || chunk->used + size > chunk->cap) {
        size_t cap = size > RS_ARENA_CHUNK_SIZE ? size : RS_ARENA_CHUNK_SIZE;
        chunk = (RsArenaChunk *)malloc(sizeof(RsArenaChunk) + cap);
        chunk->next = arena->head;
        chunk->used = 0;
        chunk->cap = cap;
        arena->head = chunk;
    }
    void *ptr = chunk->data + chunk->used;
    chunk->used += size;
    memset(ptr, 0, size);
    return ptr;
}

RsExpr *rs_new_expr(RsArena *arena, RsExprKind kind, RsSpan span) {
    RsExpr *e = (RsExpr *)rs_alloc(arena, sizeof(RsExpr));
    e->kind = kind;
    e->span = span;
    return e;
}

RsStmt *rs_new_stmt(RsArena *arena, RsStmtKind kind, RsSpan span) {
    RsStmt *s = (RsStmt *)rs_alloc(arena, sizeof(RsStmt));
    s->kind = kind;
    s->span = span;
    return s;
}

void rs_expr_list_push(RsArena *arena, RsExprList *list, RsExpr *expr) {
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 4;
        RsExpr **nitems = (RsExpr **)rs_alloc(arena, ncap * sizeof(RsExpr *));
        if (list->items) memcpy(nitems, list->items, list->count * sizeof(RsExpr *));
        list->items = nitems;
        list->cap = ncap;
    }
    list->items[list->count++] = expr;
}

void rs_block_push(RsArena *arena, RsBlock *blk, RsStmt *stmt) {
    if (blk->count == blk->cap) {
        size_t ncap = blk->cap ? blk->cap * 2 : 8;
        RsStmt **nitems = (RsStmt **)rs_alloc(arena, ncap * sizeof(RsStmt *));
        if (blk->items) memcpy(nitems, blk->items, blk->count * sizeof(RsStmt *));
        blk->items = nitems;
        blk->cap = ncap;
    }
    blk->items[blk->count++] = stmt;
}

void rs_module_init(RsModule *mod) {
    memset(mod, 0, sizeof(*mod));
}

void rs_module_free(RsModule *mod) {
    RsArenaChunk *c = mod->arena.head;
    while (c) {
        RsArenaChunk *next = c->next;
        free(c);
        c = next;
    }
    free(mod->consts);
    free(mod->structs);
    free(mod->enums);
    free(mod->tuples);
    free(mod->slices);
    free(mod->ptrs);
    free(mod->traits);
    free(mod->trait_impls);
    free(mod->fns);
    memset(mod, 0, sizeof(*mod));
}

int rs_find_trait(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->trait_count; i++) {
        const RsTraitDef *td = &mod->traits[i];
        if (td->name_len == len && memcmp(td->name, name, len) == 0) return (int)i;
    }
    return -1;
}

int rs_intern_slice(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut) {
    if (elem_type < RS_TY_STRUCT) elem_struct_id = -1;
    for (size_t i = 0; i < mod->slice_count; i++) {
        if (mod->slices[i].elem_type == elem_type &&
            mod->slices[i].elem_struct_id == elem_struct_id && mod->slices[i].is_mut == is_mut) {
            return (int)i;
        }
    }
    if (mod->slice_count == mod->slice_cap) {
        size_t ncap = mod->slice_cap ? mod->slice_cap * 2 : 8;
        mod->slices = (RsSliceDef *)realloc(mod->slices, ncap * sizeof(RsSliceDef));
        mod->slice_cap = ncap;
    }
    int id = (int)mod->slice_count;
    mod->slices[mod->slice_count++] = (RsSliceDef){ elem_type, elem_struct_id, is_mut };
    return id;
}

int rs_intern_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut) {
    for (size_t i = 0; i < mod->ptr_count; i++) {
        if (mod->ptrs[i].elem_type == elem_type &&
            mod->ptrs[i].elem_struct_id == elem_struct_id &&
            mod->ptrs[i].is_mut == is_mut) {
            return (int)i;
        }
    }
    if (mod->ptr_count == mod->ptr_cap) {
        size_t ncap = mod->ptr_cap ? mod->ptr_cap * 2 : 8;
        mod->ptrs = (RsPtrDef *)realloc(mod->ptrs, ncap * sizeof(RsPtrDef));
        mod->ptr_cap = ncap;
    }
    int id = (int)mod->ptr_count;
    mod->ptrs[mod->ptr_count++] = (RsPtrDef){ elem_type, elem_struct_id, is_mut };
    return id;
}

int rs_intern_tuple(RsModule *mod, const RsTypeKind *types, const int *struct_ids, size_t count) {
    for (size_t i = 0; i < mod->tuple_count; i++) {
        const RsTupleDef *td = &mod->tuples[i];
        if (td->count != count) continue;
        bool same = true;
        for (size_t j = 0; j < count; j++) {
            if (td->types[j] != types[j] || td->struct_ids[j] != struct_ids[j]) {
                same = false;
                break;
            }
        }
        if (same) return (int)i;
    }
    if (mod->tuple_count == mod->tuple_cap) {
        size_t ncap = mod->tuple_cap ? mod->tuple_cap * 2 : 8;
        mod->tuples = (RsTupleDef *)realloc(mod->tuples, ncap * sizeof(RsTupleDef));
        mod->tuple_cap = ncap;
    }
    RsTupleDef td;
    memset(&td, 0, sizeof(td));
    td.count = count;
    for (size_t j = 0; j < count; j++) {
        td.types[j] = types[j];
        td.struct_ids[j] = struct_ids[j];
    }
    int id = (int)mod->tuple_count;
    mod->tuples[mod->tuple_count++] = td;
    return id;
}

int rs_find_const(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->const_count; i++) {
        const RsConstDef *cd = &mod->consts[i];
        if (cd->name_len == len && memcmp(cd->name, name, len) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int rs_find_enum(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->enum_count; i++) {
        const RsEnumDef *ed = &mod->enums[i];
        if (ed->name_len == len && memcmp(ed->name, name, len) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int rs_find_enum_variant(const RsEnumDef *ed, const char *name, size_t len) {
    if (!ed) return -1;
    for (size_t i = 0; i < ed->variant_count; i++) {
        if (ed->variants[i].name_len == len &&
            memcmp(ed->variants[i].name, name, len) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int rs_find_struct(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->struct_count; i++) {
        const RsStructDef *sd = &mod->structs[i];
        if (sd->name_len == len && memcmp(sd->name, name, len) == 0) {
            return (int)i;
        }
    }
    return -1;
}

RsTypeKind rs_parse_type_name(const char *s, size_t len) {
    if (len == 2 && memcmp(s, "i8", 2) == 0) return RS_TY_I8;
    if (len == 2 && memcmp(s, "u8", 2) == 0) return RS_TY_U8;
    if (len == 3 && memcmp(s, "i16", 3) == 0) return RS_TY_I16;
    if (len == 3 && memcmp(s, "u16", 3) == 0) return RS_TY_U16;
    if (len == 3 && memcmp(s, "i32", 3) == 0) return RS_TY_I32;
    if (len == 3 && memcmp(s, "u32", 3) == 0) return RS_TY_U32;
    if (len == 3 && memcmp(s, "i64", 3) == 0) return RS_TY_I64;
    if (len == 3 && memcmp(s, "u64", 3) == 0) return RS_TY_U64;
    if (len == 3 && memcmp(s, "f32", 3) == 0) return RS_TY_F32;
    if (len == 3 && memcmp(s, "f64", 3) == 0) return RS_TY_F64;
    if (len == 4 && memcmp(s, "i128", 4) == 0) return RS_TY_I128;
    if (len == 4 && memcmp(s, "u128", 4) == 0) return RS_TY_U128;
    if (len == 4 && memcmp(s, "bool", 4) == 0) return RS_TY_BOOL;
    if (len == 5 && memcmp(s, "isize", 5) == 0) return RS_TY_ISIZE;
    if (len == 5 && memcmp(s, "usize", 5) == 0) return RS_TY_USIZE;
    return RS_TY_INFER;
}

const char *rs_type_name(RsTypeKind kind) {
    switch (kind) {
    case RS_TY_VOID:  return "()";
    case RS_TY_BOOL:  return "bool";
    case RS_TY_I8:    return "i8";
    case RS_TY_I16:   return "i16";
    case RS_TY_I32:   return "i32";
    case RS_TY_I64:   return "i64";
    case RS_TY_ISIZE: return "isize";
    case RS_TY_U8:    return "u8";
    case RS_TY_U16:   return "u16";
    case RS_TY_U32:   return "u32";
    case RS_TY_U64:   return "u64";
    case RS_TY_USIZE: return "usize";
    case RS_TY_I128:  return "i128";
    case RS_TY_U128:  return "u128";
    case RS_TY_F32:   return "f32";
    case RS_TY_F64:   return "f64";
    case RS_TY_STRUCT:return "struct";
    case RS_TY_ENUM:  return "enum";
    case RS_TY_ARRAY: return "array";
    case RS_TY_TUPLE: return "tuple";
    case RS_TY_SLICE: return "slice";
    case RS_TY_INFER:
    default:          return "_";
    }
}

static void dump_indent(FILE *out, int depth) {
    for (int i = 0; i < depth; i++) fputs("    ", out);
}

static const char *bin_op_str(RsBinaryOp op) {
    switch (op) {
    case RS_BIN_ADD: return "+"; case RS_BIN_SUB: return "-";
    case RS_BIN_MUL: return "*"; case RS_BIN_DIV: return "/";
    case RS_BIN_MOD: return "%"; case RS_BIN_BITAND: return "&";
    case RS_BIN_BITOR: return "|"; case RS_BIN_BITXOR: return "^";
    case RS_BIN_SHL: return "<<"; case RS_BIN_SHR: return ">>";
    case RS_BIN_EQ: return "=="; case RS_BIN_NEQ: return "!=";
    case RS_BIN_LT: return "<"; case RS_BIN_LE: return "<=";
    case RS_BIN_GT: return ">"; case RS_BIN_GE: return ">=";
    case RS_BIN_AND: return "&&"; case RS_BIN_OR: return "||";
    }
    return "?";
}

static void dump_block(const RsBlock *blk, FILE *out, int depth);

static void dump_expr(const RsExpr *e, FILE *out, int depth) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_INT:
        fprintf(out, "%llu", (unsigned long long)e->u.int_lit.val);
        break;
    case RS_EXPR_FLOAT:
        fprintf(out, "%g", e->u.float_lit.val);
        break;
    case RS_EXPR_BOOL:
        fputs(e->u.bool_val ? "true" : "false", out);
        break;
    case RS_EXPR_STR:
        fprintf(out, "\"%.*s\"", (int)e->u.str_lit.len, e->u.str_lit.ptr);
        break;
    case RS_EXPR_VAR:
        fwrite(e->u.var.name, 1, e->u.var.len, out);
        break;
    case RS_EXPR_UNARY:
        fputs(e->u.unary.op == RS_UN_NEG ? "-" :
                     e->u.unary.op == RS_UN_NOT ? "!" : "~", out);
        dump_expr(e->u.unary.operand, out, depth);
        break;
    case RS_EXPR_BINARY:
        fputc('(', out);
        dump_expr(e->u.binary.lhs, out, depth);
        fprintf(out, " %s ", bin_op_str(e->u.binary.op));
        dump_expr(e->u.binary.rhs, out, depth);
        fputc(')', out);
        break;
    case RS_EXPR_CAST:
        fputc('(', out);
        dump_expr(e->u.cast.expr, out, depth);
        fprintf(out, " as %s)", rs_type_name(e->u.cast.target));
        break;
    case RS_EXPR_CALL:
        fwrite(e->u.call.name, 1, e->u.call.name_len, out);
        fputc('(', out);
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.call.args.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_PRINTLN:
        fprintf(out, "println!(\"%.*s\"", (int)e->u.println.fmt_len, e->u.println.fmt);
        for (size_t i = 0; i < e->u.println.args.count; i++) {
            fputs(", ", out);
            dump_expr(e->u.println.args.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_IF:
        fputs("if ", out);
        dump_expr(e->u.if_expr.cond, out, depth);
        fputs(" ", out);
        dump_block(&e->u.if_expr.then_blk, out, depth);
        if (e->u.if_expr.has_else) {
            fputs(" else ", out);
            dump_block(&e->u.if_expr.else_blk, out, depth);
        }
        break;
    case RS_EXPR_SIZEOF:
        fputs("size_of::<", out);
        fputs(rs_type_name(e->elem_type), out);
        fputs(">()", out);
        break;
    case RS_EXPR_STRUCT_LIT:
        fwrite(e->u.struct_lit.name, 1, e->u.struct_lit.name_len, out);
        fputs(" { ", out);
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            if (i) fputs(", ", out);
            fwrite(e->u.struct_lit.fields[i].name, 1, e->u.struct_lit.fields[i].name_len, out);
            fputs(": ", out);
            dump_expr(e->u.struct_lit.fields[i].value, out, depth);
        }
        fputs(" }", out);
        break;
    case RS_EXPR_FIELD:
        dump_expr(e->u.field.base, out, depth);
        fputc('.', out);
        fwrite(e->u.field.name, 1, e->u.field.name_len, out);
        break;
    case RS_EXPR_ARRAY_LIT:
        fputc('[', out);
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.array_lit.elems.items[i], out, depth);
        }
        fputc(']', out);
        break;
    case RS_EXPR_ARRAY_REPEAT:
        fputc('[', out);
        dump_expr(e->u.array_repeat.val, out, depth);
        fprintf(out, "; %zu]", e->u.array_repeat.count);
        break;
    case RS_EXPR_INDEX:
        dump_expr(e->u.index.base, out, depth);
        fputc('[', out);
        dump_expr(e->u.index.index, out, depth);
        fputc(']', out);
        break;
    case RS_EXPR_PATH:
        fwrite(e->u.path.type_name, 1, e->u.path.type_len, out);
        fputs("::", out);
        fwrite(e->u.path.member, 1, e->u.path.member_len, out);
        if (e->u.path.is_call) {
            fputc('(', out);
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                if (i) fputs(", ", out);
                dump_expr(e->u.path.args.items[i], out, depth);
            }
            fputc(')', out);
        }
        break;
    case RS_EXPR_MATCH:
        fputs("match ", out);
        dump_expr(e->u.match_expr.subject, out, depth);
        fputs(" { ... }", out);
        break;
    case RS_EXPR_METHOD_CALL:
        dump_expr(e->u.method_call.receiver, out, depth);
        fputc('.', out);
        fwrite(e->u.method_call.name, 1, e->u.method_call.name_len, out);
        fputc('(', out);
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.method_call.args.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_TUPLE_LIT:
        fputc('(', out);
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.tuple_lit.elems.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_TUPLE_INDEX:
        dump_expr(e->u.tuple_index.base, out, depth);
        fprintf(out, ".%zu", e->u.tuple_index.index);
        break;
    case RS_EXPR_BORROW:
        fputc('&', out);
        dump_expr(e->u.borrow.expr, out, depth);
        break;
    case RS_EXPR_BSTR:
        fprintf(out, "b\"%.*s\"", (int)e->u.bstr_lit.len, e->u.bstr_lit.ptr);
        break;
    case RS_EXPR_TRY:
        dump_expr(e->u.try_expr.expr, out, depth);
        fputc('?', out);
        break;
    case RS_EXPR_ASSERT:
        fputs("assert!(", out);
        dump_expr(e->u.assert_expr.cond, out, depth);
        fputc(')', out);
        break;
    }
}

static void dump_stmt(const RsStmt *s, FILE *out, int depth) {
    dump_indent(out, depth);
    switch (s->kind) {
    case RS_STMT_LET:
        fputs(s->u.let_s.is_mut ? "let mut " : "let ", out);
        fwrite(s->u.let_s.name, 1, s->u.let_s.name_len, out);
        if (s->u.let_s.type != RS_TY_INFER)
            fprintf(out, ": %s", rs_type_name(s->u.let_s.type));
        if (s->u.let_s.init) {
            fputs(" = ", out);
            dump_expr(s->u.let_s.init, out, depth);
        }
        fputs(";\n", out);
        break;
    case RS_STMT_ASSIGN:
        fwrite(s->u.assign_s.name, 1, s->u.assign_s.name_len, out);
        if (s->u.assign_s.field) {
            fputc('.', out);
            fwrite(s->u.assign_s.field, 1, s->u.assign_s.field_len, out);
        }
        fputs(" = ", out);
        dump_expr(s->u.assign_s.value, out, depth);
        fputs(";\n", out);
        break;
    case RS_STMT_EXPR:
        dump_expr(s->u.expr, out, depth);
        fputs(";\n", out);
        break;
    case RS_STMT_RETURN:
        fputs("return", out);
        if (s->u.ret_expr) { fputc(' ', out); dump_expr(s->u.ret_expr, out, depth); }
        fputs(";\n", out);
        break;
    case RS_STMT_IF:
        fputs("if ", out);
        dump_expr(s->u.if_s.cond, out, depth);
        fputc(' ', out);
        dump_block(&s->u.if_s.then_blk, out, depth);
        if (s->u.if_s.has_else) {
            fputs(" else ", out);
            dump_block(&s->u.if_s.else_blk, out, depth);
        }
        fputc('\n', out);
        break;
    case RS_STMT_WHILE:
        fputs("while ", out);
        dump_expr(s->u.while_s.cond, out, depth);
        fputc(' ', out);
        dump_block(&s->u.while_s.body, out, depth);
        fputc('\n', out);
        break;
    case RS_STMT_FOR:
        fputs("for ", out);
        fwrite(s->u.for_s.var, 1, s->u.for_s.var_len, out);
        fputs(" in ", out);
        dump_expr(s->u.for_s.start, out, depth);
        fputs(s->u.for_s.inclusive ? "..=" : "..", out);
        dump_expr(s->u.for_s.end, out, depth);
        fputc(' ', out);
        dump_block(&s->u.for_s.body, out, depth);
        fputc('\n', out);
        break;
    case RS_STMT_LOOP:
        fputs("loop ", out);
        dump_block(&s->u.loop_s.body, out, depth);
        fputc('\n', out);
        break;
    case RS_STMT_BREAK: fputs("break;\n", out); break;
    case RS_STMT_CONTINUE: fputs("continue;\n", out); break;
    case RS_STMT_BLOCK:
        dump_block(&s->u.block_s, out, depth);
        fputc('\n', out);
        break;
    }
}

static void dump_block(const RsBlock *blk, FILE *out, int depth) {
    fputs("{\n", out);
    for (size_t i = 0; i < blk->count; i++) dump_stmt(blk->items[i], out, depth + 1);
    if (blk->tail) {
        dump_indent(out, depth + 1);
        dump_expr(blk->tail, out, depth + 1);
        fputc('\n', out);
    }
    dump_indent(out, depth);
    fputc('}', out);
}

void rs_ast_dump(const RsModule *mod, FILE *out) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        fputs("fn ", out);
        fwrite(fn->name, 1, fn->name_len, out);
        fputc('(', out);
        for (size_t j = 0; j < fn->param_count; j++) {
            if (j) fputs(", ", out);
            fwrite(fn->params[j].name, 1, fn->params[j].name_len, out);
            fprintf(out, ": %s", rs_type_name(fn->params[j].type));
        }
        fputc(')', out);
        if (fn->ret_type != RS_TY_VOID)
            fprintf(out, " -> %s", rs_type_name(fn->ret_type));
        fputc(' ', out);
        dump_block(&fn->body, out, 0);
        fputc('\n', out);
    }
}
