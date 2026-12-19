#ifndef CF_MICRO_RUST_INTERNAL_H
#define CF_MICRO_RUST_INTERNAL_H

#include <stdio.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int line;
    int col;
    size_t pos;
    size_t len;
} RsSpan;

typedef enum {
    RS_TOK_EOF = 0,
    RS_TOK_ID,
    RS_TOK_INT,
    RS_TOK_FLOAT,
    RS_TOK_STR,
    RS_TOK_BSTR,
    /* Keywords */
    RS_TOK_FN,
    RS_TOK_LET,
    RS_TOK_MUT,
    RS_TOK_IF,
    RS_TOK_ELSE,
    RS_TOK_WHILE,
    RS_TOK_FOR,
    RS_TOK_IN,
    RS_TOK_LOOP,
    RS_TOK_BREAK,
    RS_TOK_CONTINUE,
    RS_TOK_RETURN,
    RS_TOK_TRUE,
    RS_TOK_FALSE,
    RS_TOK_AS,
    RS_TOK_STRUCT,
    RS_TOK_ENUM,
    RS_TOK_MATCH,
    RS_TOK_IMPL,
    RS_TOK_CONST,
    RS_TOK_TRAIT,
    RS_TOK_PUB,
    RS_TOK_MOD,
    RS_TOK_USE,
    /* Punctuation & delimiters */
    RS_TOK_LPAREN,
    RS_TOK_RPAREN,
    RS_TOK_LBRACE,
    RS_TOK_RBRACE,
    RS_TOK_LBRACKET,
    RS_TOK_RBRACKET,
    RS_TOK_COMMA,
    RS_TOK_COLON,
    RS_TOK_COLONCOLON,
    RS_TOK_SEMI,
    RS_TOK_DOT,
    RS_TOK_ARROW,
    RS_TOK_FATARROW,
    RS_TOK_DOTDOT,
    RS_TOK_DOTDOTEQ,
    RS_TOK_HASH,
    RS_TOK_BANG,
    RS_TOK_QUESTION,
    RS_TOK_LABEL,
    /* Operators */
    RS_TOK_EQ,
    RS_TOK_PLUSEQ,
    RS_TOK_MINUSEQ,
    RS_TOK_STAREQ,
    RS_TOK_SLASHEQ,
    RS_TOK_PERCENTEQ,
    RS_TOK_AMPEQ,
    RS_TOK_PIPEEQ,
    RS_TOK_CARETEQ,
    RS_TOK_SHLEQ,
    RS_TOK_SHREQ,
    RS_TOK_EQEQ,
    RS_TOK_NEQ,
    RS_TOK_LT,
    RS_TOK_LE,
    RS_TOK_GT,
    RS_TOK_GE,
    RS_TOK_PLUS,
    RS_TOK_MINUS,
    RS_TOK_STAR,
    RS_TOK_SLASH,
    RS_TOK_PERCENT,
    RS_TOK_AMP,
    RS_TOK_PIPE,
    RS_TOK_CARET,
    RS_TOK_SHL,
    RS_TOK_SHR,
    RS_TOK_ANDAND,
    RS_TOK_OROR,
    RS_TOK_TILDE
} RsTokKind;

typedef enum {
    RS_TY_INFER = 0,
    RS_TY_VOID,
    RS_TY_BOOL,
    RS_TY_I8,
    RS_TY_I16,
    RS_TY_I32,
    RS_TY_I64,
    RS_TY_ISIZE,
    RS_TY_U8,
    RS_TY_U16,
    RS_TY_U32,
    RS_TY_U64,
    RS_TY_USIZE,
    RS_TY_I128,
    RS_TY_U128,
    RS_TY_F32,
    RS_TY_F64,
    RS_TY_STRUCT,
    RS_TY_ENUM,
    RS_TY_ARRAY,
    RS_TY_TUPLE,
    RS_TY_SLICE,
    RS_TY_PTR
} RsTypeKind;

typedef struct {
    RsTokKind kind;
    RsSpan span;
    const char *text;
    size_t text_len;
    uint64_t int_val;
    double float_val;
    RsTypeKind suffix_type;
} RsTok;

typedef struct {
    const char *src;
    size_t pos;
    int line;
    int col;
    RsTok cur;
} RsLexer;

typedef enum {
    RS_ATTR_HW = 1,
    RS_ATTR_PIPELINE,
    RS_ATTR_UNROLL,
    RS_ATTR_STREAM
} RsAttrKind;

typedef struct RsAttr {
    RsAttrKind kind;
    bool has_arg;
    int arg;
    struct RsAttr *next;
} RsAttr;

typedef enum {
    RS_EXPR_INT,
    RS_EXPR_FLOAT,
    RS_EXPR_BOOL,
    RS_EXPR_STR,
    RS_EXPR_VAR,
    RS_EXPR_UNARY,
    RS_EXPR_BINARY,
    RS_EXPR_CAST,
    RS_EXPR_CALL,
    RS_EXPR_PRINTLN,
    RS_EXPR_IF,
    RS_EXPR_STRUCT_LIT,
    RS_EXPR_FIELD,
    RS_EXPR_ARRAY_LIT,
    RS_EXPR_ARRAY_REPEAT,
    RS_EXPR_INDEX,
    RS_EXPR_PATH,
    RS_EXPR_MATCH,
    RS_EXPR_METHOD_CALL,
    RS_EXPR_TUPLE_LIT,
    RS_EXPR_TUPLE_INDEX,
    RS_EXPR_BORROW,
    RS_EXPR_BSTR,
    RS_EXPR_TRY,
    RS_EXPR_ASSERT,
    RS_EXPR_SIZEOF
} RsExprKind;

typedef enum {
    RS_UN_NEG,
    RS_UN_NOT,
    RS_UN_BITNOT,
    RS_UN_DEREF
} RsUnaryOp;

typedef enum {
    RS_BIN_ADD,
    RS_BIN_SUB,
    RS_BIN_MUL,
    RS_BIN_DIV,
    RS_BIN_MOD,
    RS_BIN_BITAND,
    RS_BIN_BITOR,
    RS_BIN_BITXOR,
    RS_BIN_SHL,
    RS_BIN_SHR,
    RS_BIN_EQ,
    RS_BIN_NEQ,
    RS_BIN_LT,
    RS_BIN_LE,
    RS_BIN_GT,
    RS_BIN_GE,
    RS_BIN_AND,
    RS_BIN_OR
} RsBinaryOp;

typedef struct RsExpr RsExpr;
typedef struct RsStmt RsStmt;

typedef struct {
    RsExpr **items;
    size_t count;
    size_t cap;
} RsExprList;

typedef struct {
    RsStmt **items;
    size_t count;
    size_t cap;
    RsExpr *tail;
} RsBlock;

typedef struct {
    const char *name;
    size_t name_len;
    RsExpr *value;
    RsSpan span;
    unsigned index;
} RsFieldInit;

typedef struct {
    bool is_wildcard;
    bool is_range;
    RsExpr *lo;
    RsExpr *hi;
    const char *bind_name;
    size_t bind_len;
} RsMatchPat;

typedef struct {
    RsMatchPat *pats;
    size_t pat_count;
    RsExpr *guard;
    RsExpr *body;
    RsSpan span;
} RsMatchArm;

struct RsExpr {
    /* Resolved after monomorphization. Bindings index the lexical scope. */
    const struct RsFn *callee;
    unsigned binding;
    unsigned constant; /* module index + 1, zero for non-constants */
    bool moves;
    RsExprKind kind;
    RsSpan span;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    union {
        struct { uint64_t val; RsTypeKind suffix; } int_lit;
        struct { double val; RsTypeKind suffix; } float_lit;
        bool bool_val;
        RsTypeKind sizeof_elem;
        struct { const char *ptr; size_t len; } str_lit;
        struct {
            const char *ptr;
            size_t len;
            size_t byte_len;
        } bstr_lit;
        struct { const char *name; size_t len; } var;
        struct { RsUnaryOp op; RsExpr *operand; } unary;
        struct { RsBinaryOp op; RsExpr *lhs; RsExpr *rhs; } binary;
        struct { RsExpr *expr; RsTypeKind target; int target_struct_id; } cast;
        struct { const char *name; size_t name_len; RsExprList args; } call;
        struct { const char *fmt; size_t fmt_len; RsExprList args; bool no_newline; } println;
        struct { RsExpr *cond; RsBlock then_blk; RsBlock else_blk; bool has_else; } if_expr;
        struct {
            const char *name;
            size_t name_len;
            int struct_id;
            RsFieldInit *fields;
            size_t field_count;
        } struct_lit;
        struct {
            RsExpr *base;
            unsigned index;
            const char *name;
            size_t name_len;
        } field;
        struct {
            RsExprList elems;
        } array_lit;
        struct {
            RsExpr *val;
            size_t count;
        } array_repeat;
        struct {
            RsExpr *base;
            RsExpr *index;
            RsExpr *hi;
            bool is_range;
        } index;
        struct {
            const char *type_name;
            size_t type_len;
            const char *member;
            size_t member_len;
            RsExprList args;
            bool is_call;
        } path;
        struct {
            RsExpr *subject;
            RsMatchArm *arms;
            size_t arm_count;
        } match_expr;
        struct {
            RsExpr *receiver;
            const char *name;
            size_t name_len;
            RsExprList args;
            int recv_struct_id;
            bool recv_is_ref;
        } method_call;
        struct {
            RsExprList elems;
        } tuple_lit;
        struct {
            RsExpr *base;
            size_t index;
        } tuple_index;
        struct {
            RsExpr *expr;
            bool is_mut;
        } borrow;
        struct {
            RsExpr *expr;
            int ok_variant;
        } try_expr;
        struct {
            RsExpr *cond;
        } assert_expr;
    } u;
};

typedef enum {
    RS_STMT_LET,
    RS_STMT_ASSIGN,
    RS_STMT_EXPR,
    RS_STMT_RETURN,
    RS_STMT_IF,
    RS_STMT_WHILE,
    RS_STMT_FOR,
    RS_STMT_LOOP,
    RS_STMT_BREAK,
    RS_STMT_CONTINUE,
    RS_STMT_BLOCK
} RsStmtKind;

typedef enum {
    RS_ASSIGN_EQ,
    RS_ASSIGN_ADD,
    RS_ASSIGN_SUB,
    RS_ASSIGN_MUL,
    RS_ASSIGN_DIV,
    RS_ASSIGN_MOD,
    RS_ASSIGN_BITAND,
    RS_ASSIGN_BITOR,
    RS_ASSIGN_BITXOR,
    RS_ASSIGN_SHL,
    RS_ASSIGN_SHR
} RsAssignOp;

struct RsStmt {
    unsigned binding; /* assignment target */
    RsStmtKind kind;
    RsSpan span;
    const char *label;
    size_t label_len;
    union {
        struct {
            const char *name;
            size_t name_len;
            bool is_mut;
            RsTypeKind type;
            int struct_id;
            RsTypeKind elem_type;
            int elem_struct_id;
            size_t array_len;
            RsExpr *init;
        } let_s;
        struct {
            const char *name;
            size_t name_len;
            const char *field;
            size_t field_len;
            unsigned field_index;
            RsExpr *index;
            RsExpr *deref_target;
            bool is_deref;
            RsAssignOp op;
            RsExpr *value;
        } assign_s;
        RsExpr *expr;
        RsExpr *ret_expr;
        struct {
            RsExpr *cond;
            RsBlock then_blk;
            RsBlock else_blk;
            bool has_else;
        } if_s;
        struct {
            RsExpr *cond;
            RsBlock body;
        } while_s;
        struct {
            const char *var;
            size_t var_len;
            RsExpr *start;
            RsExpr *end;
            bool inclusive;
            RsBlock body;
        } for_s;
        struct {
            RsBlock body;
        } loop_s;
        RsBlock block_s;
    } u;
};

typedef struct {
    const char *name;
    size_t name_len;
    bool is_mut;
    bool is_ref;
    RsTypeKind type;
    int struct_id;
    const char *type_param;
    size_t type_param_len;
    RsSpan span;
} RsParam;

typedef struct {
    const char *name;
    size_t len;
    const char *trait_bound;
    size_t trait_bound_len;
    bool is_const;
} RsTypeParam;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeKind type;
    int struct_id;
    RsExpr *value;
    RsSpan span;
} RsConstDef;

typedef struct RsFn {
    const char *name;
    size_t name_len;
    RsTypeParam type_params[4];
    size_t type_param_count;
    RsParam *params;
    size_t param_count;
    RsTypeKind ret_type;
    int ret_struct_id;
    const char *ret_type_param;
    size_t ret_type_param_len;
    bool is_public;
    RsAttr *attrs;
    RsBlock body;
    RsSpan span;
} RsFn;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    const char *array_len_param;
    size_t array_len_param_len;
    const char *elem_type_param;
    size_t elem_type_param_len;
    const char *type_param;
    size_t type_param_len;
    RsSpan span;
} RsStructField;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeParam type_params[4];
    size_t type_param_count;
    RsStructField *fields;
    size_t field_count;
    RsSpan span;
} RsStructDef;

typedef struct RsArenaChunk {
    struct RsArenaChunk *next;
    size_t used;
    size_t cap;
    unsigned char data[];
} RsArenaChunk;

typedef struct {
    RsArenaChunk *head;
} RsArena;

typedef struct {
    const char *name;
    size_t name_len;
    bool has_payload;
    RsTypeKind payload_type;
    int payload_struct_id;
    const char *payload_type_param;
    size_t payload_type_param_len;
    RsSpan span;
} RsEnumVariant;

typedef struct {
    const char *name;
    size_t name_len;
    RsTypeParam type_params[4];
    size_t type_param_count;
    RsEnumVariant *variants;
    size_t variant_count;
    bool has_any_payload;
    RsSpan span;
} RsEnumDef;

typedef struct {
    RsTypeKind types[8];
    int struct_ids[8];
    size_t count;
} RsTupleDef;

typedef struct {
    RsTypeKind elem_type;
    int elem_struct_id;
    bool is_mut;
} RsSliceDef;

typedef struct {
    RsTypeKind elem_type;
    int elem_struct_id;
    bool is_mut;
} RsPtrDef;

typedef struct {
    const char *name;
    size_t name_len;
    size_t param_count;
    RsSpan span;
} RsTraitMethodSig;

typedef struct {
    const char *name;
    size_t name_len;
    RsTraitMethodSig *methods;
    size_t method_count;
    RsSpan span;
} RsTraitDef;

typedef struct {
    const char *trait_name;
    size_t trait_len;
    const char *type_name;
    size_t type_len;
    RsSpan span;
} RsTraitImpl;

typedef struct {
    RsArena arena;
    RsConstDef *consts;
    size_t const_count;
    size_t const_cap;
    RsStructDef *structs;
    size_t struct_count;
    size_t struct_cap;
    RsEnumDef *enums;
    size_t enum_count;
    size_t enum_cap;
    RsTupleDef *tuples;
    size_t tuple_count;
    size_t tuple_cap;
    RsSliceDef *slices;
    size_t slice_count;
    size_t slice_cap;
    RsPtrDef *ptrs;
    size_t ptr_count;
    size_t ptr_cap;
    RsTraitDef *traits;
    size_t trait_count;
    size_t trait_cap;
    RsTraitImpl *trait_impls;
    size_t trait_impl_count;
    size_t trait_impl_cap;
    RsFn *fns;
    size_t fn_count;
    size_t fn_cap;
} RsModule;

typedef struct {
    RsLexer lex;
    RsModule *mod;
} RsParser;

/* Arena & AST helpers (ast.c) */
void *rs_alloc(RsArena *arena, size_t size);
RsExpr *rs_new_expr(RsArena *arena, RsExprKind kind, RsSpan span);
RsStmt *rs_new_stmt(RsArena *arena, RsStmtKind kind, RsSpan span);
void rs_expr_list_push(RsArena *arena, RsExprList *list, RsExpr *expr);
void rs_block_push(RsArena *arena, RsBlock *blk, RsStmt *stmt);
void rs_module_init(RsModule *mod);
void rs_module_free(RsModule *mod);
const char *rs_type_name(RsTypeKind kind);
RsTypeKind rs_parse_type_name(const char *s, size_t len);
int rs_find_struct(const RsModule *mod, const char *name, size_t len);
int rs_find_enum(const RsModule *mod, const char *name, size_t len);
int rs_find_enum_variant(const RsEnumDef *ed, const char *name, size_t len);
int rs_find_const(const RsModule *mod, const char *name, size_t len);
int rs_find_trait(const RsModule *mod, const char *name, size_t len);
int rs_intern_tuple(RsModule *mod, const RsTypeKind *types, const int *struct_ids, size_t count);
int rs_intern_slice(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut);
int rs_intern_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut);
void rs_ast_dump(const RsModule *mod, FILE *out);

/* Lexer (lex.c) */
int rs_hex_val(char c);
void rs_lex_init(RsLexer *lex, const char *src);
void rs_lex_next(RsLexer *lex);
const char *rs_tok_name(RsTokKind kind);

/* Parser (parse.c) */
void rs_set_parse_path(const char *path);
void rs_parse_module(const char *src, RsModule *mod);

/* Generic function monomorphization (mono.c) */
void rs_mono_module(RsModule *mod);

/* Semantic check: scopes, mutability, types, arity, struct fields (check.c) */
void rs_check_module(RsModule *mod);

/* Init, move, and subset mutable-borrow analysis (borrow.c) */
void rs_borrow_check_module(RsModule *mod);

/* Constant folding pass (fold.c) */
void rs_fold_module(RsModule *mod);

/* Direct netlist lowering (lower.c) */
void rs_lower_module(RsModule *mod, const char *path);

#endif /* CF_MICRO_RUST_INTERNAL_H */
