#include "cfabric_ir.h"
#include "frontend.h"
#include "direct.h"
#include "borrow.h"

#include <ctype.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <strings.h>
#include <unistd.h>

#define FORTH_MAX_INPUTS 16
#define FORTH_MAX_STACK 128
#define FORTH_MAX_NESTING 32
#define FORTH_ORIGIN_WORDS ((MAX_LOCALS + 64) / 64)

typedef struct {
    CfStr text;
    int line;
    CfStr quoted;
} ForthToken;

typedef struct ForthSource ForthSource;

typedef struct {
    const char *cursor;
    int line;
    unsigned radix;
    ForthSource *source;
} ForthLexer;

struct ForthSource {
    char *text;
    char *path;
    const char *diagnostic;
    ForthLexer resume;
    ForthSource *next;
};

typedef enum {
    FORTH_VOID,
    FORTH_I32,
    FORTH_I64,
    FORTH_BOOL,
    FORTH_CSTR,
    FORTH_CADDR,
    FORTH_SLICE,
    FORTH_OWNED_SLICE,
    FORTH_OWNED_BYTES,
    FORTH_STR,
    FORTH_MUT_CADDR,
    FORTH_MUT_SLICE,
    FORTH_STRING,
    FORTH_FILE,
    FORTH_FILE_MODE,
    FORTH_THREAD,
    FORTH_TASK,
    FORTH_BASE_CELL,
    FORTH_CELL_I32,
    FORTH_CELL_I64,
    FORTH_CELL_BOOL,
    FORTH_CELL_PAIR_I32,
    FORTH_CELL_PAIR_I64,
    FORTH_CELL_PAIR_BOOL
} ForthType;

typedef enum {
    FORTH_NO_DECLARATION,
    FORTH_DEFINITION,
    FORTH_EXTERNAL,
    FORTH_CONSTANT,
    FORTH_VARIABLE,
    FORTH_PAIR_VARIABLE,
    FORTH_RADIX_DIRECTIVE,
    FORTH_SOURCE_DIRECTIVE
} ForthWordKind;

typedef struct {
    ForthToken name;
    const char *declaration_start;
    ForthLexer body, after_declaration;
    ForthType inputs[FORTH_MAX_INPUTS];
    unsigned input_count, result_source;
    ForthType result;
    ForthWordKind kind;
    bool unsafe, worker, task;
    uint16_t core;
    int64_t literal;
} ForthWord;

typedef struct {
    ForthType type;
    unsigned id;
    unsigned extent; /* Second value ID for a direct slice descriptor. */
    unsigned owner; /* Local allocation or declared input origin, zero when untracked. */
    unsigned exclusive; /* Identity of a mutable slice or of the parent of a shared reborrow. */
    unsigned origins; /* One-based origin set for a merged shared view. */
    bool literal;
    int64_t integer;
} ForthValue;

typedef struct {
    ForthValue values[FORTH_MAX_STACK];
    unsigned count;
} ForthStack;

typedef struct {
    ForthStack stack;
    ForthStack returns;
    unsigned label;
    unsigned loop_depth;
    bool reached;
} ForthJoin;

typedef struct ForthDoLoop {
    struct ForthDoLoop *outer;
    ForthJoin exit;
    ForthValue index;
    unsigned depth;
} ForthDoLoop;

typedef struct {
    ForthToken name;
    ForthValue value;
} ForthLocal;

typedef struct {
    ForthLexer lexer;
    const ForthWord *word;
    ForthDoLoop *do_loop;
    unsigned next_value, locals, next_label, next_exclusive;
    unsigned next_declaration, result_origin;
    unsigned resume_labels[MAX_LOCALS], resume_count, frame_slots;
    unsigned loop_depth;
    ForthStack stack;
    ForthStack returns;
    ForthLocal bindings[FORTH_MAX_INPUTS];
    unsigned binding_count;
    bool reachable, direct;
} ForthBody;

typedef enum {
    FORTH_DUP, FORTH_OVER, FORTH_PAIR_DUP, FORTH_PAIR_OVER, FORTH_SWAP, FORTH_ROT, FORTH_NROT, FORTH_PAIR_SWAP,
    FORTH_DROP, FORTH_PAIR_DROP, FORTH_NIP, FORTH_TUCK, FORTH_PICK, FORTH_ROLL, FORTH_QDUP,
    FORTH_TO_R, FORTH_FROM_R, FORTH_COPY_R, FORTH_PAIR_TO_R, FORTH_PAIR_FROM_R, FORTH_PAIR_COPY_R,
    FORTH_ADD, FORTH_SUB, FORTH_MUL, FORTH_DIV, FORTH_MOD,
    FORTH_EQ, FORTH_NE, FORTH_LT, FORTH_LE, FORTH_GT, FORTH_GE,
    FORTH_AND, FORTH_OR, FORTH_XOR, FORTH_NOT, FORTH_TO_FLAG, FORTH_FROM_FLAG,
    FORTH_INC, FORTH_DEC, FORTH_ZERO_EQ, FORTH_ZERO_LT,
    FORTH_NEGATE, FORTH_ABS, FORTH_MIN, FORTH_MAX, FORTH_DIVMOD, FORTH_LSHIFT, FORTH_RSHIFT,
    FORTH_UNSIGNED_LT, FORTH_PRINT_UNSIGNED,
    FORTH_TRUE, FORTH_FALSE,
    FORTH_PRINT_INT, FORTH_TYPE, FORTH_CR, FORTH_EMIT, FORTH_SPACE, FORTH_NARROW, FORTH_WIDEN,
    FORTH_CHAR_GET, FORTH_CHAR_STORE, FORTH_CHAR_NEXT, FORTH_CHARS,
    FORTH_FETCH, FORTH_STORE, FORTH_PAIR_FETCH, FORTH_PAIR_STORE,
    FORTH_WRAP_ADD, FORTH_WRAP_SUB, FORTH_WRAP_MUL,
    FORTH_NEW, FORTH_BYTES_NEW, FORTH_BORROW, FORTH_BORROW_MUT, FORTH_LEN, FORTH_BYTES_LEN,
    FORTH_GET, FORTH_SET, FORTH_SLICE_SUB, FORTH_SPLIT_MUT, FORTH_REBORROW,
    FORTH_STRING_SKIP, FORTH_COMPARE, FORTH_SEARCH,
    FORTH_UTF8, FORTH_IS_UTF8, FORTH_STR_SLICE, FORTH_STR_LEN, FORTH_STR_BYTES,
    FORTH_STRING_NEW, FORTH_STRING_APPEND,
    FORTH_KEY, FORTH_ACCEPT, FORTH_SPACES, FORTH_CHAR_LITERAL,
    FORTH_READ_ONLY, FORTH_WRITE_ONLY, FORTH_READ_WRITE, FORTH_BIN,
    FORTH_OPEN_FILE, FORTH_CREATE_FILE, FORTH_CLOSE_FILE, FORTH_READ_FILE, FORTH_WRITE_FILE,
    FORTH_READ_LINE, FORTH_WRITE_LINE, FORTH_FLUSH_FILE, FORTH_FILE_POSITION, FORTH_FILE_SIZE,
    FORTH_REPOSITION_FILE, FORTH_RESIZE_FILE, FORTH_FILE_STATUS, FORTH_DELETE_FILE, FORTH_RENAME_FILE,
    FORTH_DECIMAL, FORTH_HEX, FORTH_PICTURE_START, FORTH_PICTURE_DIGIT, FORTH_PICTURE_DIGITS,
    FORTH_PICTURE_END, FORTH_HOLD, FORTH_SIGN,
    FORTH_INVERT, FORTH_RECURSE, FORTH_TO, FORTH_JOIN_THREAD, FORTH_TASK_START, FORTH_TASK_CANCEL, FORTH_TASK_YIELD,
    FORTH_USER_WORD
} ForthPrimitive;

static const char *const primitive_names[] = {
    [FORTH_DUP] = "dup", [FORTH_OVER] = "over", [FORTH_SWAP] = "swap", [FORTH_ROT] = "rot",
    [FORTH_NROT] = "-rot", [FORTH_PAIR_SWAP] = "2swap", [FORTH_DROP] = "drop",
    [FORTH_PAIR_DUP] = "2dup", [FORTH_PAIR_DROP] = "2drop", [FORTH_PAIR_OVER] = "2over",
    [FORTH_NIP] = "nip", [FORTH_TUCK] = "tuck",
    [FORTH_PICK] = "pick", [FORTH_ROLL] = "roll", [FORTH_QDUP] = "?dup",
    [FORTH_TO_R] = ">r", [FORTH_FROM_R] = "r>", [FORTH_COPY_R] = "r@",
    [FORTH_PAIR_TO_R] = "2>r", [FORTH_PAIR_FROM_R] = "2r>", [FORTH_PAIR_COPY_R] = "2r@",
    [FORTH_ADD] = "+", [FORTH_SUB] = "-", [FORTH_MUL] = "*", [FORTH_DIV] = "/",
    [FORTH_MOD] = "mod", [FORTH_EQ] = "=", [FORTH_NE] = "<>", [FORTH_LT] = "<",
    [FORTH_LE] = "<=", [FORTH_GT] = ">", [FORTH_GE] = ">=",
    [FORTH_AND] = "and", [FORTH_OR] = "or", [FORTH_XOR] = "xor", [FORTH_NOT] = "not",
    [FORTH_TO_FLAG] = "bool>flag", [FORTH_FROM_FLAG] = "flag>bool",
    [FORTH_INC] = "1+", [FORTH_DEC] = "1-", [FORTH_ZERO_EQ] = "0=", [FORTH_ZERO_LT] = "0<",
    [FORTH_NEGATE] = "negate", [FORTH_ABS] = "abs", [FORTH_MIN] = "min", [FORTH_MAX] = "max",
    [FORTH_DIVMOD] = "/mod", [FORTH_LSHIFT] = "lshift", [FORTH_RSHIFT] = "rshift",
    [FORTH_UNSIGNED_LT] = "u<", [FORTH_PRINT_UNSIGNED] = "u.",
    [FORTH_TRUE] = "true", [FORTH_FALSE] = "false",
    [FORTH_PRINT_INT] = ".", [FORTH_TYPE] = "type", [FORTH_CR] = "cr",
    [FORTH_EMIT] = "emit", [FORTH_SPACE] = "space",
    [FORTH_CHAR_GET] = "c@", [FORTH_CHAR_STORE] = "c!", [FORTH_CHAR_NEXT] = "char+", [FORTH_CHARS] = "chars",
    [FORTH_FETCH] = "@", [FORTH_STORE] = "!", [FORTH_PAIR_FETCH] = "2@", [FORTH_PAIR_STORE] = "2!",
    [FORTH_NARROW] = "i64>i32", [FORTH_WIDEN] = "i32>i64",
    [FORTH_WRAP_ADD] = "wrap+", [FORTH_WRAP_SUB] = "wrap-", [FORTH_WRAP_MUL] = "wrap*",
    [FORTH_NEW] = "slice-new", [FORTH_BORROW] = "borrow", [FORTH_LEN] = "slice-len",
    [FORTH_BYTES_NEW] = "bytes-new", [FORTH_BORROW_MUT] = "borrow-mut", [FORTH_BYTES_LEN] = "bytes-len",
    [FORTH_GET] = "slice@", [FORTH_SET] = "slice!", [FORTH_SLICE_SUB] = "slice-sub",
    [FORTH_SPLIT_MUT] = "split-mut", [FORTH_REBORROW] = "reborrow",
    [FORTH_STRING_SKIP] = "/string", [FORTH_COMPARE] = "compare", [FORTH_SEARCH] = "search",
    [FORTH_UTF8] = "utf8", [FORTH_IS_UTF8] = "utf8?", [FORTH_STR_SLICE] = "str-slice",
    [FORTH_STR_LEN] = "str-len", [FORTH_STR_BYTES] = "str>bytes",
    [FORTH_STRING_NEW] = "string-new", [FORTH_STRING_APPEND] = "string-append",
    [FORTH_KEY] = "key", [FORTH_ACCEPT] = "accept", [FORTH_SPACES] = "spaces",
    [FORTH_CHAR_LITERAL] = "[char]",
    [FORTH_READ_ONLY] = "r/o", [FORTH_WRITE_ONLY] = "w/o", [FORTH_READ_WRITE] = "r/w", [FORTH_BIN] = "bin",
    [FORTH_OPEN_FILE] = "open-file", [FORTH_CREATE_FILE] = "create-file", [FORTH_CLOSE_FILE] = "close-file",
    [FORTH_READ_FILE] = "read-file", [FORTH_WRITE_FILE] = "write-file",
    [FORTH_READ_LINE] = "read-line", [FORTH_WRITE_LINE] = "write-line", [FORTH_FLUSH_FILE] = "flush-file",
    [FORTH_FILE_POSITION] = "file-position", [FORTH_REPOSITION_FILE] = "reposition-file",
    [FORTH_FILE_SIZE] = "file-size",
    [FORTH_RESIZE_FILE] = "resize-file", [FORTH_FILE_STATUS] = "file-status",
    [FORTH_DELETE_FILE] = "delete-file", [FORTH_RENAME_FILE] = "rename-file",
    [FORTH_DECIMAL] = "decimal", [FORTH_HEX] = "hex", [FORTH_PICTURE_START] = "<#",
    [FORTH_PICTURE_DIGIT] = "#", [FORTH_PICTURE_DIGITS] = "#s", [FORTH_PICTURE_END] = "#>",
    [FORTH_HOLD] = "hold", [FORTH_SIGN] = "sign",
    [FORTH_INVERT] = "invert", [FORTH_RECURSE] = "recurse", [FORTH_TO] = "to",
    [FORTH_JOIN_THREAD] = "join-thread", [FORTH_TASK_START] = "task-start",
    [FORTH_TASK_CANCEL] = "task-cancel", [FORTH_TASK_YIELD] = "task-yield",
};

static const char *const type_names[] = {
    [FORTH_VOID] = "void", [FORTH_I32] = "i32", [FORTH_I64] = "i64", [FORTH_BOOL] = "bool",
    [FORTH_CSTR] = "cstr", [FORTH_CADDR] = "c-addr",
    [FORTH_SLICE] = "slice", [FORTH_OWNED_SLICE] = "owned-slice",
    [FORTH_OWNED_BYTES] = "owned-bytes", [FORTH_MUT_CADDR] = "mut-c-addr",
    [FORTH_MUT_SLICE] = "mut-slice",
    [FORTH_STR] = "str", [FORTH_STRING] = "string",
    [FORTH_FILE] = "file", [FORTH_FILE_MODE] = "file mode",
    [FORTH_BASE_CELL] = "base cell", [FORTH_THREAD] = "thread handle", [FORTH_TASK] = "task handle",
    [FORTH_CELL_I32] = "i32 cell", [FORTH_CELL_I64] = "i64 cell", [FORTH_CELL_BOOL] = "bool cell",
    [FORTH_CELL_PAIR_I32] = "i32 cell pair", [FORTH_CELL_PAIR_I64] = "i64 cell pair",
    [FORTH_CELL_PAIR_BOOL] = "bool cell pair",
};

/* Frontend calls are serialized. Keep the output buffer reachable across
 * cf_die's longjmp so a failed library compilation can reuse it. */
static char *forth_output;
static size_t forth_length, forth_capacity;
static ForthWord forth_words[MAX_CORES];
static unsigned forth_word_count;
static ForthSource *forth_sources;
static uint64_t forth_origins[MAX_LOCALS][FORTH_ORIGIN_WORDS];
static unsigned forth_origin_count;
static bool forth_utf8_used, forth_byte_compare_used, forth_byte_copy_used;
static bool forth_input_used, forth_file_used, forth_file_management_used;
static bool forth_base_used, forth_picture_used;
static bool forth_print_used, forth_threads_used, forth_tasks_used;

static void emit(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void emit(const char *format, ...) {
    va_list args;
    va_start(args, format);
    va_list measure;
    va_copy(measure, args);
    int length = vsnprintf(forth_output ? forth_output + forth_length : NULL,
                           forth_capacity - forth_length, format, measure);
    va_end(measure);
    if (length < 0 || (size_t)length >= SIZE_MAX - forth_length)
        cf_die(0, "tforth: generated C is too large");
    size_t needed = forth_length + (size_t)length + 1;
    if (needed > forth_capacity) {
        size_t capacity = forth_capacity ? forth_capacity : 4096;
        while (capacity < needed && capacity <= SIZE_MAX / 2) capacity *= 2;
        if (capacity < needed) capacity = needed;
        char *grown = realloc(forth_output, capacity);
        if (!grown) cf_die(0, "tforth: cannot allocate generated C");
        forth_output = grown;
        forth_capacity = capacity;
        vsnprintf(forth_output + forth_length, forth_capacity - forth_length, format, args);
    }
    va_end(args);
    forth_length += (size_t)length;
}

static void scan_string(ForthLexer *lexer) {
    lexer->cursor++;
    while (*lexer->cursor && *lexer->cursor != '"') {
        unsigned char c = (unsigned char)*lexer->cursor++;
        if (c < ' ' || c == 127)
            cf_die(lexer->line, "tforth: unescaped control character in string literal");
        if (c == '\\') {
            if (!*lexer->cursor) break;
            if (!strchr("nrt\\\"", *lexer->cursor))
                cf_die(lexer->line, "tforth: unsupported string escape");
            lexer->cursor++;
        }
    }
    if (*lexer->cursor != '"') cf_die(lexer->line, "tforth: unterminated string literal");
    lexer->cursor++;
}

static size_t quote_prefix(const char *text) {
    char first = *text;
    if ((first == 's' || first == 'S') && text[1] == '\\' && text[2] == '"' &&
        (!text[3] || isspace((unsigned char)text[3]))) return 3;
    if ((first == 's' || first == 'S' || first == 'c' || first == 'C' || first == '.') &&
        text[1] == '"' && (!text[2] || isspace((unsigned char)text[2]))) return 2;
    return 0;
}

static ForthToken next_token(ForthLexer *lexer) {
    g_cf.diagnostic_file = lexer->source->diagnostic;
    for (;;) {
        while (isspace((unsigned char)*lexer->cursor)) {
            if (*lexer->cursor++ == '\n') lexer->line++;
        }
        if (*lexer->cursor != '\\') break;
        while (*lexer->cursor && *lexer->cursor != '\n') lexer->cursor++;
    }
    const char *start = lexer->cursor;
    size_t prefix = quote_prefix(start);
    if (prefix) {
        /* Remove the word separator and parse the remainder of this input line. */
        const char *content = start + prefix;
        if (*content && *content != '\n' && *content != '\r') content++;
        const char *end = content;
        while (*end && *end != '"' && *end != '\n' && *end != '\r') {
            if (prefix == 3 && *end == '\\' && end[1] && end[1] != '\n' && end[1] != '\r') end++;
            end++;
        }
        lexer->cursor = end + (*end == '"');
        return (ForthToken){cf_str_between(start, start + prefix), lexer->line, cf_str_between(content, end)};
    }
    if (*start == '"') {
        scan_string(lexer);
    } else if (*start == '\'' && start[1] >= ' ' && start[1] <= '~' && start[2] == '\'') {
        lexer->cursor += 3;
    } else if (*start && strchr("():;", *start)) {
        lexer->cursor++;
    } else {
        while (*lexer->cursor && !isspace((unsigned char)*lexer->cursor) &&
               !strchr("():;\"", *lexer->cursor))
            lexer->cursor++;
    }
    return (ForthToken){cf_str_between(start, lexer->cursor), lexer->line, {0}};
}

static bool same_name(CfStr a, CfStr b) {
    return a.len == b.len && !strncasecmp(a.ptr, b.ptr, a.len);
}

static bool is_token(ForthToken token, const char *name) {
    return same_name(token.text, cf_str_cstr(name));
}

static ForthToken expect_token(ForthLexer *lexer, const char *name) {
    ForthToken token = next_token(lexer);
    if (!is_token(token, name))
        cf_die(token.line, "tforth: expected '%s'", name);
    return token;
}

static void skip_comment(ForthLexer *lexer, int line) {
    while (*lexer->cursor && *lexer->cursor != ')') {
        if (*lexer->cursor++ == '\n') lexer->line++;
    }
    if (!*lexer->cursor) cf_die(line, "tforth: unterminated comment");
    lexer->cursor++;
}

static ForthToken next_code_token(ForthLexer *lexer) {
    ForthToken token = next_token(lexer);
    while (is_token(token, "(")) {
        skip_comment(lexer, token.line);
        token = next_token(lexer);
    }
    return token;
}

static ForthPrimitive find_primitive(ForthToken token) {
    for (unsigned i = 0; i < FORTH_USER_WORD; i++) {
        if (is_token(token, primitive_names[i])) return (ForthPrimitive)i;
    }
    return FORTH_USER_WORD;
}

static const ForthWord *find_word(ForthToken token) {
    for (unsigned i = 0; i < forth_word_count; i++) {
        CfStr name = forth_words[i].name.text;
        if (same_name(token.text, name))
            return &forth_words[i];
    }
    return NULL;
}

static bool name_is_reserved(ForthToken token) {
    static const char *const reserved[] = {
        "if", "else", "then", "begin", "while", "repeat", "until", "again", "exit",
        "do", "?do", "loop", "+loop", "leave", "unloop", "case", "of", "endof", "endcase",
        "constant", "variable", "2variable", "owned-bytes", "mut-c-addr", "mut-slice", "str", "string",
        "include", "included", "require", "required", "unsafe", "spawn-thread", "thread-worker",
        "task-word", "task-resume",
        /* Names bound to the host by generated runtime code. */
        "getchar", "access", "unlink", "rename", "fopen", "fclose", "fflush", "ferror",
        "fgetc", "ungetc", "fputc", "open", "close", "fdopen", "fseek", "ftell", "fread",
        "fwrite", "fileno", "ftruncate", "write", "pthread_create", "pthread_join",
        "i32", "i64", "bool", "cstr", "slice", "abort", "calloc", "free", "printf",
        "size_t", "ptrdiff_t", "wchar_t", "max_align_t", "intptr_t", "uintptr_t",
        "int8_t", "int16_t", "int32_t", "int64_t", "intmax_t",
        "uint8_t", "uint16_t", "uint32_t", "uint64_t", "uintmax_t",
        "alignas", "alignof", "auto", "break", "char", "const", "constexpr",
        "continue", "default", "double", "enum", "extern", "float", "for", "goto",
        "inline", "int", "long", "nullptr", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "static_assert", "struct", "switch", "thread_local",
        "typedef", "typeof", "typeof_unqual", "union", "unsigned", "void", "volatile",
    };
    ForthPrimitive primitive = find_primitive(token);
    if (primitive != FORTH_USER_WORD && primitive != FORTH_ABS) return true;
    for (size_t i = 0; i < sizeof(reserved) / sizeof(*reserved); i++) {
        if (is_token(token, reserved[i])) return true;
    }
    return false;
}

static void check_identifier(ForthToken token, const char *kind) {
    const char *name = token.text.ptr;
    if (!token.text.len || token.text.len >= CF_IDENT_SIZE || *name < 'a' || *name > 'z')
        cf_die(token.line, "tforth: expected a lowercase C identifier for the %s name", kind);
    for (size_t i = 1; i < token.text.len; i++) {
        char c = name[i];
        if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '_')
            cf_die(token.line, "tforth: expected a lowercase C identifier for the %s name", kind);
    }
    if (name_is_reserved(token))
        cf_die(token.line, "tforth: reserved %s name '%.*s'", kind, CF_STR_FMT(token.text));
}

static void check_name(ForthToken token) {
    check_identifier(token, "word");
    if (find_word(token))
        cf_die(token.line, "tforth: duplicate word '%.*s'", CF_STR_FMT(token.text));
}

static bool is_slice(ForthType type) {
    return type == FORTH_SLICE || type == FORTH_OWNED_SLICE || type == FORTH_MUT_SLICE;
}

static bool is_owner(ForthType type) {
    return type == FORTH_OWNED_SLICE || type == FORTH_OWNED_BYTES || type == FORTH_STRING ||
           type == FORTH_FILE;
}

static bool is_byte_view(ForthType type) {
    return type == FORTH_CADDR || type == FORTH_MUT_CADDR;
}

static bool is_exclusive_view(ForthType type) {
    return type == FORTH_MUT_CADDR || type == FORTH_MUT_SLICE;
}

static bool has_extent(ForthType type) {
    return is_byte_view(type) || is_slice(type) || type == FORTH_OWNED_BYTES ||
           type == FORTH_STR || type == FORTH_STRING;
}

static bool slice_lifetime(ForthToken token, CfStr *name) {
    const size_t prefix = sizeof("slice@") - 1;
    if (token.text.len < prefix || strncasecmp(token.text.ptr, "slice@", prefix)) return false;
    token.text = cf_str_between(token.text.ptr + prefix, token.text.ptr + token.text.len);
    check_identifier(token, "lifetime");
    *name = token.text;
    return true;
}

static ForthType parse_type(ForthToken token) {
    for (unsigned i = FORTH_I32; i <= FORTH_STR; i++) {
        if (is_token(token, type_names[i])) return (ForthType)i;
    }
    cf_die(token.line, "tforth: expected i32, i64, bool, cstr, c-addr, slice, owned-slice, "
           "owned-bytes or str in the stack effect");
}

static bool integer_literal(ForthToken token, unsigned default_radix, int64_t *result);

static bool is_radix_directive(ForthToken token) {
    return is_token(token, "hex") || is_token(token, "decimal");
}

static ForthWordKind declaration_kind(ForthToken token, ForthLexer *lexer) {
    if (is_token(token, ":")) return FORTH_DEFINITION;
    if (is_token(token, "extern")) return FORTH_EXTERNAL;
    if (is_token(token, "variable")) return FORTH_VARIABLE;
    if (is_token(token, "2variable")) return FORTH_PAIR_VARIABLE;
    if (is_token(token, "constant"))
        cf_die(token.line, "tforth: CONSTANT requires a preceding scalar literal");
    if (is_token(token, "char") || is_token(token, "[char]")) return FORTH_NO_DECLARATION;
    ForthLexer next = *lexer;
    if (!is_token(next_code_token(&next), "constant")) return FORTH_NO_DECLARATION;
    *lexer = next;
    return FORTH_CONSTANT;
}

static bool is_char_word(ForthToken token) {
    return is_token(token, "char") || is_token(token, "[char]");
}

static void release_sources(void) {
    while (forth_sources) {
        ForthSource *source = forth_sources;
        forth_sources = source->next;
        free(source->text);
        free(source->path);
        free(source);
    }
}

static ForthSource *save_source(const char *text, const char *path, ForthLexer resume, int line) {
    ForthSource *source = calloc(1, sizeof(*source));
    if (!source) cf_die(line, "tforth: cannot allocate source file");
    /* Keep input reachable across cf_die's longjmp. The next compile can
     * release a failed unit even when the error came from C lowering. */
    source->next = forth_sources;
    forth_sources = source;
    source->resume = resume;
    source->path = path ? strdup(path) : NULL;
    source->text = strdup(text);
    if (!source->text || (path && !source->path)) cf_die(line, "tforth: cannot allocate source file");
    source->diagnostic = source->path;
    return source;
}

static bool resume_source(ForthLexer *lexer) {
    if (!lexer->source->resume.source) return false;
    unsigned radix = lexer->radix;
    *lexer = lexer->source->resume;
    lexer->radix = radix;
    return true;
}

static bool is_source_word(ForthToken token) {
    return is_token(token, "include") || is_token(token, "included") ||
           is_token(token, "require") || is_token(token, "required");
}

static bool source_directive(ForthLexer *lexer, ForthToken token, CfStr *name, bool *once) {
    if (is_token(token, "include") || is_token(token, "require")) {
        *once = is_token(token, "require");
        while (isspace((unsigned char)*lexer->cursor)) {
            if (*lexer->cursor++ == '\n') lexer->line++;
        }
        if (*lexer->cursor == '"') {
            ForthToken path = next_token(lexer);
            *name = cf_str_between(path.text.ptr + 1, path.text.ptr + path.text.len - 1);
        } else {
            const char *start = lexer->cursor;
            while (*lexer->cursor && !isspace((unsigned char)*lexer->cursor)) lexer->cursor++;
            *name = cf_str_between(start, lexer->cursor);
        }
    } else if (is_token(token, "s\"")) {
        ForthLexer next = *lexer;
        ForthToken word = next_code_token(&next);
        if (!is_token(word, "included") && !is_token(word, "required")) return false;
        g_cf.diagnostic_file = lexer->source->diagnostic;
        *once = is_token(word, "required");
        *name = token.quoted;
        *lexer = next;
    } else if (is_token(token, "included") || is_token(token, "required")) {
        cf_die(token.line, "tforth: '%.*s' requires a preceding S\" path literal", CF_STR_FMT(token.text));
    } else {
        return false;
    }
    if (!name->len) cf_die(token.line, "tforth: expected a source path");
    return true;
}

static ForthLexer load_included(ForthLexer resume, ForthToken token, CfStr name, bool once) {
    const char *parent = resume.source->path;
    const char *slash = parent ? strrchr(parent, '/') : NULL;
    size_t prefix = name.ptr[0] != '/' && slash ? (size_t)(slash + 1 - parent) : 0;
    char joined[PATH_MAX], canonical[PATH_MAX];
    if (prefix >= sizeof(joined) || name.len >= sizeof(joined) - prefix)
        cf_die(token.line, "tforth: source path is too long");
    if (prefix) memcpy(joined, parent, prefix);
    memcpy(joined + prefix, name.ptr, name.len);
    joined[prefix + name.len] = '\0';
    if (!realpath(joined, canonical))
        cf_die(token.line, "tforth: cannot resolve source '%s'", joined);
    if (once) {
        for (const ForthSource *source = forth_sources; source; source = source->next)
            if (source->path && !strcmp(source->path, canonical)) return resume;
    }
    unsigned depth = 0;
    for (const ForthSource *source = resume.source; source; source = source->resume.source) {
        if (source->path && !strcmp(source->path, canonical))
            cf_die(token.line, "tforth: recursive include of '%s'", canonical);
        if (++depth == FORTH_MAX_NESTING) cf_die(token.line, "tforth: source include depth exceeded");
    }
    char base_dir[sizeof(g_cf.base_dir)];
    memcpy(base_dir, g_cf.base_dir, sizeof(base_dir));
    /* Copy each input before the shared loader buffer is reused. Keep
     * the entry point's include directory for generated C preprocessing. */
    const char *text = cf_load_source(canonical);
    memcpy(g_cf.base_dir, base_dir, sizeof(base_dir));
    if (!text) {
        char message[sizeof(g_cf.last_err)];
        memcpy(message, g_cf.last_err, sizeof(message));
        cf_die(token.line, "tforth: source load failed (%s)", message);
    }
    ForthSource *source = save_source(text, canonical, resume, token.line);
    return (ForthLexer){.cursor = source->text, .line = 1, .radix = resume.radix, .source = source};
}

static void read_storage(ForthWord *word, ForthToken token, ForthLexer *lexer) {
    if (is_token(word->name, "main"))
        cf_die(word->name.line, "tforth: main requires a word definition");
    if (word->kind == FORTH_CONSTANT) {
        if (is_token(token, "true") || is_token(token, "false")) {
            word->result = FORTH_BOOL;
            word->literal = is_token(token, "true");
        } else {
            word->result = FORTH_I64;
            if (!integer_literal(token, lexer->radix, &word->literal))
                cf_die(token.line, "tforth: CONSTANT requires a preceding scalar literal");
        }
    } else {
        word->result = FORTH_I64;
        ForthLexer next = *lexer;
        ForthToken type = next_code_token(&next);
        for (ForthType scalar = FORTH_I32; scalar <= FORTH_BOOL; scalar++) {
            if (is_token(type, type_names[scalar])) {
                word->result = scalar;
                *lexer = next;
                break;
            }
        }
    }
}

static bool read_words(ForthLexer lexer) {
    bool has_definition = false;
    int script_line = 0;
    const char *script_file = NULL;
    for (;;) {
        ForthToken token = next_code_token(&lexer);
        if (!token.text.len) {
            if (resume_source(&lexer)) continue;
            break;
        }
        CfStr source_path;
        bool once;
        if (source_directive(&lexer, token, &source_path, &once)) {
            if (forth_word_count == MAX_CORES) cf_die(token.line, "tforth: too many words");
            lexer = load_included(lexer, token, source_path, once);
            forth_words[forth_word_count++] = (ForthWord){
                .kind = FORTH_SOURCE_DIRECTIVE, .declaration_start = token.text.ptr,
                .after_declaration = lexer,
            };
            continue;
        }
        if (is_radix_directive(token)) {
            if (forth_word_count == MAX_CORES) cf_die(token.line, "tforth: too many words");
            lexer.radix = is_token(token, "hex") ? 16 : 10;
            forth_words[forth_word_count++] = (ForthWord){
                .kind = FORTH_RADIX_DIRECTIVE, .declaration_start = token.text.ptr,
                .after_declaration = lexer,
            };
            continue;
        }
        bool unsafe = is_token(token, "unsafe"), worker = is_token(token, "thread-worker");
        bool task = is_token(token, "task-word");
        if (unsafe || worker || task) expect_token(&lexer, ":");
        ForthWordKind kind = unsafe || worker || task ? FORTH_DEFINITION : declaration_kind(token, &lexer);
        if (kind == FORTH_EXTERNAL && !(g_cf.cli_flags & CLI_TFORTH_UNSAFE))
            cf_die(token.line, "tforth: raw extern declarations require --tforth-unsafe");
        if (unsafe && !(g_cf.cli_flags & CLI_TFORTH_UNSAFE))
            cf_die(token.line, "tforth: unsafe definitions require --tforth-unsafe");
        if (kind == FORTH_NO_DECLARATION) {
            if (!script_line) {
                script_line = token.line;
                script_file = g_cf.diagnostic_file;
            }
            if (is_char_word(token)) (void)next_token(&lexer);
            continue;
        }
        if (forth_word_count == MAX_CORES) cf_die(token.line, "tforth: too many words");
        ForthToken name = next_token(&lexer);
        check_name(name);
        ForthWord *word = &forth_words[forth_word_count++];
        *word = (ForthWord){.name = name, .kind = kind, .declaration_start = token.text.ptr,
                            .body.source = lexer.source,
                            .unsafe = unsafe || kind == FORTH_EXTERNAL, .worker = worker, .task = task};
        if (kind == FORTH_CONSTANT || kind == FORTH_VARIABLE || kind == FORTH_PAIR_VARIABLE) {
            read_storage(word, token, &lexer);
            word->after_declaration = lexer;
            has_definition = true;
            continue;
        }
        bool is_extern = kind == FORTH_EXTERNAL;
        expect_token(&lexer, "(");
        token = next_token(&lexer);
        CfStr lifetimes[FORTH_MAX_INPUTS] = {0};
        while (!is_token(token, "--")) {
            if (word->input_count == FORTH_MAX_INPUTS)
                cf_die(token.line, "tforth: too many inputs in the stack effect");
            CfStr lifetime;
            ForthType type;
            if (slice_lifetime(token, &lifetime)) {
                for (unsigned i = 0; i < word->input_count; i++)
                    if (lifetimes[i].len && same_name(lifetimes[i], lifetime))
                        cf_die(token.line, "tforth: duplicate slice input lifetime '%.*s'", CF_STR_FMT(lifetime));
                lifetimes[word->input_count] = lifetime;
                type = FORTH_SLICE;
            } else {
                type = parse_type(token);
            }
            if (is_extern && is_slice(type))
                cf_die(token.line, "tforth: extern declarations cannot take slice arguments");
            if (is_extern && (is_owner(type) || type == FORTH_STR))
                cf_die(token.line, "tforth: extern declarations cannot take %s arguments", type_names[type]);
            word->inputs[word->input_count++] = type;
            token = next_token(&lexer);
        }
        token = next_token(&lexer);
        if (!is_token(token, ")")) {
            CfStr lifetime;
            if (slice_lifetime(token, &lifetime)) {
                if (is_extern) cf_die(token.line, "tforth: extern declarations cannot return a borrowed slice");
                unsigned source = 0;
                while (source < word->input_count &&
                       (!lifetimes[source].len || !same_name(lifetimes[source], lifetime))) source++;
                if (source == word->input_count)
                    cf_die(token.line, "tforth: borrowed result names unknown slice input '%.*s'", CF_STR_FMT(lifetime));
                word->result = FORTH_SLICE;
                word->result_source = source;
            } else {
                word->result = parse_type(token);
                if (word->result == FORTH_SLICE)
                    cf_die(token.line, "tforth: a borrowed slice cannot be returned without an input lifetime");
                if (word->result == FORTH_OWNED_SLICE) {
                    if (is_extern) cf_die(token.line, "tforth: extern declarations cannot return an owned-slice");
                } else if (has_extent(word->result) || word->result == FORTH_CSTR) {
                    cf_die(token.line, "tforth: word results must be i32, i64 or bool");
                }
            }
            expect_token(&lexer, ")");
        }
        if (worker || task) {
            if (word->input_count != 1 || word->inputs[0] != FORTH_OWNED_SLICE || word->result != FORTH_OWNED_SLICE)
                cf_die(name.line, "tforth: a %s requires stack effect ( owned-slice -- owned-slice )",
                       worker ? "thread worker" : "task word");
            forth_threads_used |= worker;
            forth_tasks_used |= task;
        }
        if (is_token(name, "main") && (is_extern || word->input_count || word->result != FORTH_I64))
            cf_die(name.line, "tforth: main requires a definition with stack effect ( -- i64 )");

        if (is_extern) {
            expect_token(&lexer, ";");
        } else {
            has_definition = true;
            word->body = lexer;
            do {
                token = next_code_token(&lexer);
                if (is_char_word(token)) (void)next_token(&lexer);
                if (is_source_word(token))
                    cf_die(token.line, "tforth: source loading is only allowed at file scope");
                if (!token.text.len || is_token(token, ":") || is_token(token, "extern"))
                    cf_die(token.line, "tforth: expected ';' after '%.*s'", CF_STR_FMT(name.text));
            } while (!is_token(token, ";"));
        }
        word->after_declaration = lexer;
    }
    if (script_line) {
        if (find_word((ForthToken){.text = CF_STR_LIT("main")})) {
            g_cf.diagnostic_file = script_file;
            cf_die(script_line, "tforth: top-level code cannot be combined with an explicit main");
        }
    } else if (!has_definition && !forth_word_count) {
        cf_die(1, "tforth: expected a word definition or top-level code");
    }
    return script_line != 0;
}

static const char *value_ctype(ForthType type) {
    static const char *const types[] = {
        [FORTH_VOID] = "void", [FORTH_I32] = "int", [FORTH_I64] = "long long",
        [FORTH_BOOL] = "_Bool", [FORTH_CSTR] = "const char *",
        [FORTH_CADDR] = "const char *", [FORTH_SLICE] = "const long long *",
        [FORTH_OWNED_SLICE] = "long long *",
        [FORTH_OWNED_BYTES] = "unsigned char *", [FORTH_MUT_CADDR] = "unsigned char *",
        [FORTH_MUT_SLICE] = "long long *",
        [FORTH_STR] = "const char *", [FORTH_STRING] = "char *",
        [FORTH_FILE] = "void *", [FORTH_FILE_MODE] = "int", [FORTH_THREAD] = "struct __tf_thread *",
        [FORTH_TASK] = "struct __tf_task *",
        [FORTH_CELL_I32] = "int *", [FORTH_CELL_I64] = "long long *", [FORTH_CELL_BOOL] = "_Bool *",
        [FORTH_CELL_PAIR_I32] = "int *", [FORTH_CELL_PAIR_I64] = "long long *",
        [FORTH_CELL_PAIR_BOOL] = "_Bool *",
    };
    return types[type];
}

static uint8_t scalar_type(ForthType type) {
    static const uint8_t types[] = {TY_VOID, TY_I32, TY_I64, TY_BOOL};
    return is_slice(type) ? TY_U64 : types[type];
}

static void direct_unsupported(ForthToken token) {
    cf_die(token.line, "tforth: '%.*s' is outside the direct compilation subset", CF_STR_FMT(token.text));
}

static void direct_value(ForthValue result, uint16_t op, uint8_t aux, unsigned left,
                         unsigned right, int64_t immediate, bool checked, ForthToken token) {
    cf_tf_value(result.id, scalar_type(result.type), op, aux, left, right, immediate, checked, token.line);
}

static void signature(const ForthWord *word) {
    bool slice_result = is_slice(word->result);
    if (slice_result) emit("static ");
    emit("%s %.*s(", is_token(word->name, "main") ? "int" : value_ctype(word->result),
         CF_STR_FMT(word->name.text));
    if (slice_result) emit("long long *" CF_TFORTH_RESULT_LENGTH);
    else if (!word->input_count) emit("void");
    for (unsigned i = 0; i < word->input_count; i++) {
        if (i || slice_result) emit(", ");
        if (has_extent(word->inputs[i]))
            emit("%s __tf_p%u, long long __tf_n%u", value_ctype(word->inputs[i]), i, i);
        else
            emit("%s __tf_v%u", value_ctype(word->inputs[i]), i);
    }
    emit(")");
}

static void push(ForthStack *stack, ForthValue value, ForthToken token) {
    if (stack->count == FORTH_MAX_STACK) cf_die(token.line, "tforth: stack depth exceeded");
    stack->values[stack->count++] = value;
}

static ForthValue peek(const ForthStack *stack, unsigned depth, ForthToken token) {
    if (stack->count <= depth)
        cf_die(token.line, "tforth: stack underflow at '%.*s'", CF_STR_FMT(token.text));
    return stack->values[stack->count - 1 - depth];
}

static ForthValue pop(ForthStack *stack, ForthToken token) {
    ForthValue value = peek(stack, 0, token);
    stack->count--;
    return value;
}

static ForthValue expect_type(ForthValue value, ForthType type, ForthToken token) {
    if (value.type != type)
        cf_die(token.line, "tforth: '%.*s' expects %s, got %s",
               CF_STR_FMT(token.text), type_names[type], type_names[value.type]);
    return value;
}

static ForthValue pop_type(ForthStack *stack, ForthType type, ForthToken token) {
    return expect_type(pop(stack, token), type, token);
}

static ForthValue new_value(ForthBody *body, ForthType type, ForthToken token) {
    body->locals += has_extent(type) ? 2 : 1;
    if (body->locals > MAX_LOCALS) cf_die(token.line, "tforth: too many locals in word");
    ForthValue value = {.type = type, .id = body->next_value++};
    if (body->direct && has_extent(type)) value.extent = body->next_value++;
    if (is_owner(type) || type == FORTH_THREAD || type == FORTH_TASK) value.owner = value.id + 1;
    if (type == FORTH_SLICE) cf_tf_loans_define(value.id, token.line);
    return value;
}

static void declare_value(ForthValue value) {
    if (has_extent(value.type)) {
        emit("%s __tf_p%u;\nlong long __tf_n%u;\n", value_ctype(value.type), value.id, value.id);
    } else {
        emit("%s __tf_v%u;\n", value_ctype(value.type), value.id);
    }
}

static ForthValue copy_value(ForthBody *body, ForthValue source, ForthToken token) {
    ForthValue dest = new_value(body, source.type, token);
    dest.owner = source.owner;
    dest.exclusive = source.exclusive;
    dest.origins = source.origins;
    return dest;
}

static void assign(ForthValue dest, ForthValue source) {
    if (dest.type == FORTH_BASE_CELL) return;
    if (has_extent(dest.type))
        emit("__tf_p%u = __tf_p%u;\n__tf_n%u = __tf_n%u;\n", dest.id, source.id, dest.id, source.id);
    else
        emit("__tf_v%u = __tf_v%u;\n", dest.id, source.id);
}

static const ForthLocal *find_local(const ForthBody *body, ForthToken token) {
    for (unsigned i = 0; i < body->binding_count; i++)
        if (same_name(body->bindings[i].name.text, token.text)) return &body->bindings[i];
    return NULL;
}

static void bind_locals(ForthBody *body) {
    ForthLexer lexer = body->lexer;
    ForthToken token = next_code_token(&lexer);
    if (!is_token(token, "locals|")) return;
    if (body->direct) direct_unsupported(token);
    for (ForthToken name = next_token(&lexer); !is_token(name, "|"); name = next_token(&lexer)) {
        check_identifier(name, "local");
        if (find_local(body, name))
            cf_die(name.line, "tforth: duplicate local '%.*s'", CF_STR_FMT(name.text));
        ForthValue value = pop(&body->stack, name);
        if (is_slice(value.type))
            cf_die(name.line, "tforth: locals cannot hold slice values");
        if (is_owner(value.type))
            cf_die(name.line, "tforth: locals cannot hold %s", type_names[value.type]);
        body->bindings[body->binding_count++] = (ForthLocal){name, value};
    }
    body->lexer = lexer;
}

static bool local_is_mutable(ForthValue value) {
    return value.type == FORTH_I64 || value.type == FORTH_I32 || value.type == FORTH_BOOL;
}

static bool has_owner_origin(ForthValue value, unsigned owner) {
    if (!value.origins) return value.owner == owner;
    uint64_t bits = forth_origins[value.origins - 1][owner / 64];
    return (bits & (UINT64_C(1) << (owner % 64))) != 0;
}

static bool same_owner_origins(ForthValue a, ForthValue b) {
    if (!a.origins || !b.origins) return !a.origins && !b.origins && a.owner == b.owner;
    return memcmp(forth_origins[a.origins - 1], forth_origins[b.origins - 1], sizeof(*forth_origins)) == 0;
}

static void add_owner_origins(uint64_t *bits, ForthValue value) {
    if (value.origins) {
        for (unsigned w = 0; w < FORTH_ORIGIN_WORDS; w++)
            bits[w] |= forth_origins[value.origins - 1][w];
    } else {
        bits[value.owner / 64] |= UINT64_C(1) << (value.owner % 64);
    }
}

typedef enum { OWNER_READ, OWNER_EXCLUSIVE, OWNER_SLICE_WRITE } OwnerAccess;

static void check_stack_loans(const ForthStack *stack, ForthValue owner, ForthToken token, OwnerAccess access) {
    for (unsigned i = 0; i < stack->count; i++) {
        ForthValue value = stack->values[i];
        if (!has_owner_origin(value, owner.owner) || is_owner(value.type)) continue;
        if (value.type == FORTH_SLICE && access == OWNER_SLICE_WRITE) {
            cf_tf_loans_conflict(value.id, token.line);
        } else if (access != OWNER_READ || is_exclusive_view(value.type)) {
            cf_die(token.line, "tforth: cannot '%.*s' %s %s with a live borrow",
                   CF_STR_FMT(token.text), owner.type == FORTH_STRING ? "a" : "an", type_names[owner.type]);
        }
    }
}

static void check_owner_access(const ForthBody *body, ForthValue owner, ForthToken token, OwnerAccess access) {
    check_stack_loans(&body->stack, owner, token, access);
    check_stack_loans(&body->returns, owner, token, access);
}

static bool has_reborrow(const ForthStack *stack, unsigned exclusive) {
    for (unsigned i = 0; i < stack->count; i++)
        if (stack->values[i].type == FORTH_SLICE && stack->values[i].exclusive == exclusive)
            return true;
    return false;
}

static void check_parent_access(const ForthBody *body, ForthValue view, ForthToken token) {
    if (view.type == FORTH_MUT_SLICE &&
        (has_reborrow(&body->stack, view.exclusive) || has_reborrow(&body->returns, view.exclusive)))
        cf_die(token.line, "tforth: '%.*s' cannot use a mutable slice with a live reborrow", CF_STR_FMT(token.text));
}

static void check_copy(ForthValue value, ForthToken token) {
    if (is_owner(value.type) || is_exclusive_view(value.type) ||
        value.type == FORTH_THREAD || value.type == FORTH_TASK)
        cf_die(token.line, "tforth: cannot copy %s %s with '%.*s'",
               is_owner(value.type) && value.type != FORTH_STRING && value.type != FORTH_FILE ? "an" : "a",
               type_names[value.type], CF_STR_FMT(token.text));
}

static void duplicate(ForthStack *stack, unsigned depth, ForthToken token) {
    ForthValue value = peek(stack, depth, token);
    check_copy(value, token);
    push(stack, value, token);
}

static void require_hosted(ForthToken token) {
    if ((g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG)) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_RV64))
        cf_die(token.line, "tforth: '%.*s' requires a hosted native target", CF_STR_FMT(token.text));
}

static void discard(ForthBody *body, ForthToken token) {
    ForthValue value = pop(&body->stack, token);
    check_parent_access(body, value, token);
    if (value.type == FORTH_THREAD) cf_die(token.line, "tforth: a thread handle must be joined");
    if (value.type == FORTH_TASK) cf_die(token.line, "tforth: a task handle must finish or be cancelled");
    if (is_owner(value.type)) {
        require_hosted(token);
        check_owner_access(body, value, token, OWNER_EXCLUSIVE);
        if (body->direct) {
            cf_tf_value(WIRE_NONE, TY_VOID, TF_SLICE_DROP, 0, value.id, WIRE_NONE, 0, false, token.line);
        } else if (value.type == FORTH_FILE) {
            forth_file_used = true;
            emit("if (__tf_v%u) (void)__tf_fclose(__tf_v%u);\n", value.id, value.id);
        } else {
            emit("free(__tf_p%u);\n", value.id);
        }
    }
}

static void require_checked_arithmetic(ForthToken token) {
    if (!cf_target_checks_overflow())
        cf_die(token.line, "tforth: '%.*s' requires a target with integer traps", CF_STR_FMT(token.text));
}

static void emit_call(ForthBody *body, const ForthWord *word, ForthToken token) {
    if (is_token(word->name, "main"))
        cf_die(token.line, "tforth: main is an entry word and cannot be called");
    if (word->task) cf_die(token.line, "tforth: a task word must be started with task-start");
    if (body->word && body->word->task && !word->worker)
        cf_die(token.line, "tforth: a task word can call only verified thread workers");
    if (body->word && body->word->worker && !word->worker)
        cf_die(token.line, "tforth: a thread worker can call only verified thread workers");
    if (word->unsafe && (!body->word || !body->word->unsafe))
        cf_die(token.line, "tforth: calling unsafe word '%.*s' requires an unsafe definition",
               CF_STR_FMT(word->name.text));
    if (word->kind == FORTH_EXTERNAL) require_hosted(token);
    ForthValue args[FORTH_MAX_INPUTS];
    for (unsigned i = 0; i < word->input_count; i++) {
        ForthValue value = peek(&body->stack, word->input_count - 1 - i, token);
        args[i] = expect_type(value, word->inputs[i], token);
        if (is_owner(value.type)) check_owner_access(body, value, token, OWNER_EXCLUSIVE);
    }
    for (unsigned i = 0; i < word->input_count; i++)
        if (args[i].type == FORTH_SLICE) cf_tf_loans_use(args[i].id, token.line);
    body->stack.count -= word->input_count;
    bool slice_result = is_slice(word->result);
    ForthValue result = {.id = WIRE_NONE, .type = FORTH_VOID};
    if (word->result != FORTH_VOID) {
        result = new_value(body, word->result, token);
        if (result.type == FORTH_SLICE) {
            result.owner = args[word->result_source].owner;
            result.exclusive = args[word->result_source].exclusive;
            result.origins = args[word->result_source].origins;
        }
        push(&body->stack, result, token);
    }
    if (body->direct) {
        unsigned abi_count = 0;
        unsigned length_slot = WIRE_NONE;
        if (slice_result) {
            ForthValue slot = new_value(body, FORTH_I64, token);
            length_slot = slot.id;
            cf_tf_value(length_slot, TY_U64, TF_RESULT_SLOT, 0, WIRE_NONE, WIRE_NONE, 0, false, token.line);
            cf_tf_value(WIRE_NONE, TY_VOID, OP_ARG, abi_count++, length_slot, WIRE_NONE, 8, false, token.line);
        }
        for (unsigned i = 0; i < word->input_count; i++) {
            CType type = {.base = scalar_type(args[i].type)};
            cf_tf_value(WIRE_NONE, TY_VOID, OP_ARG, abi_count++, args[i].id, WIRE_NONE,
                        cf_type_size(type), false, token.line);
            if (is_slice(args[i].type))
                cf_tf_value(WIRE_NONE, TY_VOID, OP_ARG, abi_count++, args[i].extent, WIRE_NONE, 8, false, token.line);
        }
        direct_value(result, OP_CORE_CALL, abi_count, WIRE_NONE, WIRE_NONE,
                     word->core, false, token);
        if (slice_result)
            cf_tf_value(result.extent, TY_I64, OP_MEM_LD, MEM_I64, length_slot, WIRE_NONE, 0, false, token.line);
        return;
    }
    if (slice_result) {
        emit("long long __tf_n%u;\n%s __tf_p%u = ", result.id, value_ctype(result.type), result.id);
    } else if (word->result != FORTH_VOID) {
        emit("%s __tf_v%u = ", value_ctype(result.type), result.id);
    }
    emit("%.*s(", CF_STR_FMT(word->name.text));
    if (slice_result) emit("&__tf_n%u", result.id);
    for (unsigned i = 0; i < word->input_count; i++) {
        if (i || slice_result) emit(", ");
        if (has_extent(args[i].type)) emit("__tf_p%u, __tf_n%u", args[i].id, args[i].id);
        else emit("__tf_v%u", args[i].id);
    }
    emit(");\n");
}

static unsigned literal_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 36;
}

static bool integer_literal(ForthToken token, unsigned default_radix, int64_t *result) {
    const char *p = token.text.ptr;
    const char *end = p + token.text.len;
    if (token.text.len == 3 && p[0] == '\'' && p[2] == '\'' && p[1] >= ' ' && p[1] <= '~') {
        *result = (unsigned char)p[1];
        return true;
    }
    unsigned radix = default_radix;
    if (*p == '#' || *p == '$' || *p == '%') {
        radix = *p == '$' ? 16 : *p == '%' ? 2 : 10;
        p++;
    }
    bool negative = *p == '-';
    if (negative || *p == '+') p++;
    if (p == end) return false;
    uint64_t value = 0;
    uint64_t max = (uint64_t)INT64_MAX + negative;
    for (const char *digit = p; digit < end; digit++) {
        if (literal_digit((unsigned char)*digit) >= radix) return false;
    }
    for (; p < end; p++) {
        unsigned digit = literal_digit((unsigned char)*p);
        if (value > (max - digit) / radix)
            cf_die(token.line, "tforth: i64 literal out of range");
        value = value * radix + digit;
    }
    *result = value > INT64_MAX ? INT64_MIN : negative ? -(int64_t)value : (int64_t)value;
    return true;
}

static void emit_literal(ForthBody *body, ForthToken token, ForthType type, int64_t literal) {
    ForthValue value = new_value(body, type, token);
    value.literal = true;
    value.integer = literal;
    if (body->direct) {
        direct_value(value, OP_CONST, 0, WIRE_NONE, WIRE_NONE, literal, false, token);
    } else {
        emit("%s __tf_v%u = ", value_ctype(type), value.id);
        if (literal == INT64_MIN) emit("(-9223372036854775807LL - 1LL);\n");
        else emit("%" PRId64 "LL;\n", literal);
    }
    push(&body->stack, value, token);
}

static void emit_word_use(ForthBody *body, const ForthWord *word, ForthToken token) {
    if (word->kind == FORTH_CONSTANT) {
        emit_literal(body, token, word->result, word->literal);
    } else if (word->kind == FORTH_VARIABLE || word->kind == FORTH_PAIR_VARIABLE) {
        bool pair = word->kind == FORTH_PAIR_VARIABLE;
        ForthType first = pair ? FORTH_CELL_PAIR_I32 : FORTH_CELL_I32;
        ForthType type = first + (word->result - FORTH_I32);
        ForthValue address = new_value(body, type, token);
        emit("%s __tf_v%u = &__tf_storage%u%s;\n", value_ctype(type), address.id,
             (unsigned)(word - forth_words), pair ? "[0]" : "");
        push(&body->stack, address, token);
    } else {
        emit_call(body, word, token);
    }
}

static void emit_cell_access(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    ForthValue address = pop(&body->stack, token);
    if (address.type == FORTH_BASE_CELL) {
        if (primitive == FORTH_STORE) {
            ForthValue value = pop_type(&body->stack, FORTH_I64, token);
            require_hosted(token);
            emit("if (__tf_v%u < 2LL || __tf_v%u > 36LL) abort();\n__tf_base = __tf_v%u;\n",
                 value.id, value.id, value.id);
        } else if (primitive == FORTH_FETCH) {
            ForthValue value = new_value(body, FORTH_I64, token);
            emit("long long __tf_v%u = __tf_base;\n", value.id);
            push(&body->stack, value, token);
        } else {
            cf_die(token.line, "tforth: '%.*s' requires a two-cell variable", CF_STR_FMT(token.text));
        }
        return;
    }
    if (address.type < FORTH_CELL_I32 || address.type > FORTH_CELL_PAIR_BOOL)
        cf_die(token.line, "tforth: '%.*s' expects a variable cell, got %s",
               CF_STR_FMT(token.text), type_names[address.type]);
    bool pair = address.type >= FORTH_CELL_PAIR_I32;
    unsigned count = primitive == FORTH_PAIR_FETCH || primitive == FORTH_PAIR_STORE ? 2 : 1;
    if (count == 2 && !pair)
        cf_die(token.line, "tforth: '%.*s' requires a two-cell variable", CF_STR_FMT(token.text));
    ForthType first = pair ? FORTH_CELL_PAIR_I32 : FORTH_CELL_I32;
    ForthType type = FORTH_I32 + (address.type - first);
    for (unsigned i = 0; i < count; i++) {
        if (primitive == FORTH_STORE || primitive == FORTH_PAIR_STORE) {
            ForthValue value = pop_type(&body->stack, type, token);
            emit("__tf_v%u[%u] = __tf_v%u;\n", address.id, i, value.id);
        } else {
            ForthValue value = new_value(body, type, token);
            emit("%s __tf_v%u = __tf_v%u[%u];\n", value_ctype(type), value.id, address.id, count - i - 1);
            push(&body->stack, value, token);
        }
    }
}

static void emit_conversion(ForthBody *body, ForthToken token, bool narrow) {
    ForthValue input = pop_type(&body->stack, narrow ? FORTH_I64 : FORTH_I32, token);
    ForthValue result = new_value(body, narrow ? FORTH_I32 : FORTH_I64, token);
    if (narrow) require_checked_arithmetic(token);
    if (body->direct) {
        direct_value(result, OP_SXTW, 0, input.id, WIRE_NONE, 0, narrow, token);
    } else {
        const char *type = value_ctype(result.type);
        emit("%s __tf_v%u = (%s)__tf_v%u;\n", type, result.id, type, input.id);
    }
    push(&body->stack, result, token);
}

static void emit_operator(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    static const char *const operators[] = {
        [FORTH_ADD] = "+", [FORTH_SUB] = "-", [FORTH_MUL] = "*", [FORTH_DIV] = "/",
        [FORTH_MOD] = "%", [FORTH_EQ] = "==", [FORTH_NE] = "!=", [FORTH_LT] = "<",
        [FORTH_LE] = "<=", [FORTH_GT] = ">", [FORTH_GE] = ">=",
    };
    ForthValue right = pop_type(&body->stack, FORTH_I64, token);
    ForthValue left = pop_type(&body->stack, FORTH_I64, token);
    ForthValue result = new_value(body, primitive >= FORTH_EQ ? FORTH_BOOL : FORTH_I64, token);
    if (primitive <= FORTH_MOD) require_checked_arithmetic(token);
    if (body->direct) {
        static const uint8_t arithmetic[] = {OP_ADD, OP_SUB, OP_MUL, OP_SDIV, OP_SMOD};
        static const uint8_t comparisons[] = {CC_EQ, CC_NE, CC_LT, CC_LE, CC_GT, CC_GE};
        bool compare = primitive >= FORTH_EQ;
        direct_value(result, compare ? OP_CMP : arithmetic[primitive - FORTH_ADD],
                     compare ? comparisons[primitive - FORTH_EQ] : 0, left.id, right.id, 0, !compare, token);
    } else {
        emit("%s __tf_v%u = __tf_v%u %s __tf_v%u;\n",
             value_ctype(result.type), result.id, left.id, operators[primitive], right.id);
    }
    push(&body->stack, result, token);
}

static void emit_logic(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    ForthValue right = pop(&body->stack, token);
    if (right.type != FORTH_BOOL && right.type != FORTH_I64)
        cf_die(token.line, "tforth: '%.*s' expects bool or i64, got %s",
               CF_STR_FMT(token.text), type_names[right.type]);
    ForthValue left = pop_type(&body->stack, right.type, token);
    ForthValue result = new_value(body, right.type, token);
    if (body->direct) {
        static const uint8_t ops[] = {OP_AND, OP_OR, OP_XOR};
        direct_value(result, ops[primitive - FORTH_AND], 0, left.id, right.id, 0, false, token);
        push(&body->stack, result, token);
        return;
    }
    const char *op = right.type == FORTH_BOOL
        ? (const char *const[]){"&&", "||", "!="}[primitive - FORTH_AND]
        : (const char *const[]){"&", "|", "^"}[primitive - FORTH_AND];
    emit("%s __tf_v%u = __tf_v%u %s __tf_v%u;\n",
         value_ctype(result.type), result.id, left.id, op, right.id);
    push(&body->stack, result, token);
}

static void emit_flag_conversion(ForthBody *body, ForthToken token, bool to_flag) {
    ForthValue input = pop_type(&body->stack, to_flag ? FORTH_BOOL : FORTH_I64, token);
    ForthValue result = new_value(body, to_flag ? FORTH_I64 : FORTH_BOOL, token);
    emit("%s __tf_v%u = __tf_v%u %s;\n", value_ctype(result.type), result.id, input.id,
         to_flag ? "? -1LL : 0LL" : "!= 0LL");
    push(&body->stack, result, token);
}

static void emit_integer_unary(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    static const char *const operations[] = {"+ 1LL", "- 1LL", "== 0LL", "< 0LL"};
    ForthValue input = pop_type(&body->stack, FORTH_I64, token);
    bool arithmetic = primitive == FORTH_INC || primitive == FORTH_DEC;
    if (arithmetic) require_checked_arithmetic(token);
    ForthValue result = new_value(body, arithmetic ? FORTH_I64 : FORTH_BOOL, token);
    if (body->direct) {
        ForthValue operand = new_value(body, FORTH_I64, token);
        direct_value(operand, OP_CONST, 0, WIRE_NONE, WIRE_NONE, arithmetic, false, token);
        uint8_t op = arithmetic ? (primitive == FORTH_INC ? OP_ADD : OP_SUB) : OP_CMP;
        uint8_t comparison = primitive == FORTH_ZERO_LT ? CC_LT : CC_EQ;
        direct_value(result, op, arithmetic ? 0 : comparison, input.id, operand.id, 0, arithmetic, token);
    } else {
        emit("%s __tf_v%u = __tf_v%u %s;\n", value_ctype(result.type), result.id, input.id,
             operations[primitive - FORTH_INC]);
    }
    push(&body->stack, result, token);
}

static void emit_signed_bits(ForthBody *body, ForthToken token, ForthValue bits) {
    ForthValue result = new_value(body, FORTH_I64, token);
    emit("long long __tf_v%u = __cf_i64_from_bits(__tf_v%u);\n", result.id, bits.id);
    push(&body->stack, result, token);
}

static void emit_wrapping_operator(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    ForthValue right = pop_type(&body->stack, FORTH_I64, token);
    ForthValue left = pop_type(&body->stack, FORTH_I64, token);
    if (body->direct) {
        static const uint8_t operators[] = {OP_ADD, OP_SUB, OP_MUL};
        ForthValue value = new_value(body, FORTH_I64, token);
        direct_value(value, operators[primitive - FORTH_WRAP_ADD], 0, left.id, right.id, 0, false, token);
        push(&body->stack, value, token);
        return;
    }
    ForthValue bits = new_value(body, FORTH_I64, token);
    char op = "+-*"[primitive - FORTH_WRAP_ADD];
    emit("unsigned long long __tf_v%u = (unsigned long long)__tf_v%u %c (unsigned long long)__tf_v%u;\n",
         bits.id, left.id, op, right.id);
    emit_signed_bits(body, token, bits);
}

static void emit_extra_arithmetic(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    ForthStack *stack = &body->stack;
    ForthValue right = pop_type(stack, FORTH_I64, token);
    if (primitive == FORTH_NEGATE || primitive == FORTH_ABS) {
        require_checked_arithmetic(token);
        ForthValue result = new_value(body, FORTH_I64, token);
        if (primitive == FORTH_NEGATE) {
            emit("long long __tf_v%u = 0LL - __tf_v%u;\n", result.id, right.id);
        } else {
            emit("long long __tf_v%u = __tf_v%u < 0LL ? 0LL - __tf_v%u : __tf_v%u;\n",
                 result.id, right.id, right.id, right.id);
        }
        push(stack, result, token);
        return;
    }

    ForthValue left = pop_type(stack, FORTH_I64, token);
    if (primitive == FORTH_LSHIFT || primitive == FORTH_RSHIFT) {
        ForthValue bits = new_value(body, FORTH_I64, token);
        if (right.literal && (right.integer < 0 || right.integer >= 64))
            cf_die(token.line, "tforth: shift count out of range");
        if (body->direct) {
            direct_value(bits, primitive == FORTH_LSHIFT ? OP_SHL : OP_LSR, 0, left.id, right.id,
                         0, !right.literal, token);
            push(stack, bits, token);
            return;
        }
        if (!right.literal && g_cf.target_arch != ARCH_WASM) {
            require_hosted(token);
            emit("if ((unsigned long long)__tf_v%u >= 64ULL) abort();\n", right.id);
        }
        emit("unsigned long long __tf_v%u = (unsigned long long)__tf_v%u %s __tf_v%u;\n",
             bits.id, left.id, primitive == FORTH_LSHIFT ? "<<" : ">>", right.id);
        emit_signed_bits(body, token, bits);
    } else if (primitive == FORTH_DIVMOD) {
        require_checked_arithmetic(token);
        ForthValue remainder = new_value(body, FORTH_I64, token);
        ForthValue quotient = new_value(body, FORTH_I64, token);
        if (body->direct) {
            direct_value(remainder, OP_SMOD, 0, left.id, right.id, 0, true, token);
            direct_value(quotient, OP_SDIV, 0, left.id, right.id, 0, false, token);
        } else {
            emit("long long __tf_v%u = __tf_v%u %% __tf_v%u;\n", remainder.id, left.id, right.id);
            emit("long long __tf_v%u = __tf_v%u / __tf_v%u;\n", quotient.id, left.id, right.id);
        }
        push(stack, remainder, token);
        push(stack, quotient, token);
    } else if (primitive == FORTH_UNSIGNED_LT) {
        ForthValue result = new_value(body, FORTH_BOOL, token);
        emit("_Bool __tf_v%u = (unsigned long long)__tf_v%u < (unsigned long long)__tf_v%u;\n",
             result.id, left.id, right.id);
        push(stack, result, token);
    } else {
        ForthValue result = new_value(body, FORTH_I64, token);
        emit("long long __tf_v%u = __tf_v%u %c __tf_v%u ? __tf_v%u : __tf_v%u;\n",
             result.id, left.id, primitive == FORTH_MIN ? '<' : '>', right.id, left.id, right.id);
        push(stack, result, token);
    }
}

static ForthValue pop_slice(ForthBody *body, ForthToken token) {
    ForthValue value = pop(&body->stack, token);
    if (!is_slice(value.type))
        cf_die(token.line, "tforth: '%.*s' expects a slice, got %s",
               CF_STR_FMT(token.text), type_names[value.type]);
    return value;
}

static void check_bounds(ForthValue slice, ForthValue index) {
    emit("if (!__tf_p%u || __tf_v%u < 0 || __tf_v%u >= __tf_n%u) abort();\n",
         slice.id, index.id, index.id, slice.id);
}

static void emit_slice_length_guard(unsigned id) {
    /* Both the byte extent and any element-to-byte offset must fit in ptrdiff_t
     * on the supported 64-bit hosted targets. */
    emit("if (__tf_n%u < 0 || (unsigned long long)__tf_n%u > 9223372036854775807ULL / sizeof(long long))"
         " abort();\n", id, id);
}

static void emit_buffer_op(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    ForthStack *stack = &body->stack;
    switch (primitive) {
    case FORTH_NEW:
    case FORTH_BYTES_NEW: {
        ForthValue count = pop_type(stack, FORTH_I64, token);
        bool bytes = primitive == FORTH_BYTES_NEW;
        ForthValue owner = new_value(body, bytes ? FORTH_OWNED_BYTES : FORTH_OWNED_SLICE, token);
        if (body->direct) {
            direct_value(owner, TF_SLICE_NEW, 0, count.id, WIRE_NONE, 0, false, token);
            cf_tf_value(owner.extent, TY_I64, TF_ALIAS, 0, count.id, WIRE_NONE, 0, false, token.line);
            push(stack, owner, token);
            break;
        }
        emit("long long __tf_n%u = __tf_v%u;\n", owner.id, count.id);
        if (bytes) emit("if (__tf_n%u < 0) abort();\n", owner.id);
        else emit_slice_length_guard(owner.id);
        emit("%s __tf_p%u = __tf_n%u ? calloc((size_t)__tf_n%u, %s) : 0;\n",
             value_ctype(owner.type), owner.id, owner.id, owner.id, bytes ? "1" : "sizeof(long long)");
        emit("if (__tf_n%u && !__tf_p%u) abort();\n", owner.id, owner.id);
        push(stack, owner, token);
        break;
    }
    case FORTH_BORROW:
    case FORTH_BORROW_MUT: {
        ForthValue owner = pop(stack, token);
        if (!is_owner(owner.type) || owner.type == FORTH_FILE)
            cf_die(token.line, "tforth: '%.*s' expects an owned buffer, got %s",
                   CF_STR_FMT(token.text), type_names[owner.type]);
        bool exclusive = primitive == FORTH_BORROW_MUT;
        if (exclusive && owner.type == FORTH_STRING)
            cf_die(token.line, "tforth: borrow-mut requires an owned byte buffer or slice");
        check_owner_access(body, owner, token, exclusive ? OWNER_EXCLUSIVE : OWNER_READ);
        ForthType type = exclusive ? FORTH_MUT_SLICE : FORTH_SLICE;
        if (owner.type == FORTH_OWNED_BYTES) type = exclusive ? FORTH_MUT_CADDR : FORTH_CADDR;
        if (owner.type == FORTH_STRING) type = FORTH_STR;
        ForthValue view = owner;
        if (body->direct && type == FORTH_MUT_SLICE) {
            view.type = type;
        } else if (body->direct) {
            view = new_value(body, type, token);
            view.owner = owner.owner;
            direct_value(view, TF_ALIAS, 0, owner.id, WIRE_NONE, 0, false, token);
            cf_tf_value(view.extent, TY_I64, TF_ALIAS, 0, owner.extent, WIRE_NONE, 0, false, token.line);
        } else {
            view = new_value(body, type, token);
            view.owner = owner.owner;
            emit("%s __tf_p%u = (%s)__tf_p%u;\nlong long __tf_n%u = __tf_n%u;\n",
                 value_ctype(type), view.id, value_ctype(type), owner.id, view.id, owner.id);
        }
        if (type == FORTH_MUT_SLICE) view.exclusive = ++body->next_exclusive;
        push(stack, owner, token);
        push(stack, view, token);
        break;
    }
    case FORTH_REBORROW: {
        ForthValue parent = pop_type(stack, FORTH_MUT_SLICE, token);
        check_parent_access(body, parent, token);
        ForthValue view = new_value(body, FORTH_SLICE, token);
        view.owner = parent.owner;
        view.exclusive = parent.exclusive;
        if (body->direct) {
            direct_value(view, TF_ALIAS, 0, parent.id, WIRE_NONE, 0, false, token);
            cf_tf_value(view.extent, TY_I64, TF_ALIAS, 0, parent.extent, WIRE_NONE, 0, false, token.line);
        } else {
            declare_value(view);
            assign(view, parent);
        }
        push(stack, parent, token);
        push(stack, view, token);
        break;
    }
    case FORTH_LEN:
    case FORTH_BYTES_LEN: {
        ForthValue slice = primitive == FORTH_LEN ? pop_slice(body, token) : pop(stack, token);
        check_parent_access(body, slice, token);
        if (slice.type == FORTH_SLICE) cf_tf_loans_use(slice.id, token.line);
        if (primitive == FORTH_BYTES_LEN && !is_byte_view(slice.type) && slice.type != FORTH_OWNED_BYTES)
            cf_die(token.line, "tforth: 'bytes-len' expects a byte buffer or view, got %s",
                   type_names[slice.type]);
        ForthValue result = new_value(body, FORTH_I64, token);
        if (body->direct) direct_value(result, TF_ALIAS, 0, slice.extent, WIRE_NONE, 0, false, token);
        else emit("long long __tf_v%u = __tf_n%u;\n", result.id, slice.id);
        push(stack, slice, token);
        push(stack, result, token);
        break;
    }
    case FORTH_GET: {
        ForthValue index = pop_type(stack, FORTH_I64, token);
        ForthValue slice = pop_slice(body, token);
        check_parent_access(body, slice, token);
        if (is_owner(slice.type)) check_owner_access(body, slice, token, OWNER_READ);
        if (slice.type == FORTH_SLICE) cf_tf_loans_use(slice.id, token.line);
        ForthValue result = new_value(body, FORTH_I64, token);
        if (body->direct) {
            direct_value(result, TF_SLICE_GET, 0, slice.id, index.id, slice.extent, false, token);
        } else {
            check_bounds(slice, index);
            emit("long long __tf_v%u = __tf_p%u[__tf_v%u];\n", result.id, slice.id, index.id);
        }
        push(stack, slice, token);
        push(stack, result, token);
        break;
    }
    case FORTH_SLICE_SUB: {
        ForthValue count = pop_type(stack, FORTH_I64, token);
        ForthValue start = pop_type(stack, FORTH_I64, token);
        ForthValue source = pop_type(stack, FORTH_SLICE, token);
        cf_tf_loans_use(source.id, token.line);
        ForthValue view = copy_value(body, source, token);
        if (body->direct) {
            cf_tf_slice_sub(view.id, source.id, source.extent, start.id, count.id, token.line);
            cf_tf_value(view.extent, TY_I64, TF_ALIAS, 0, count.id, WIRE_NONE, 0, false, token.line);
        } else {
            emit("if (__tf_v%u < 0 || __tf_v%u > __tf_n%u || __tf_v%u < 0 || "
                 "__tf_v%u > __tf_n%u - __tf_v%u) abort();\n",
                 start.id, start.id, source.id, count.id, count.id, source.id, start.id);
            emit("const long long *__tf_p%u = __tf_v%u ? __tf_p%u + __tf_v%u : __tf_p%u;\n"
                 "long long __tf_n%u = __tf_v%u;\n",
                 view.id, start.id, source.id, start.id, source.id, view.id, count.id);
        }
        push(stack, view, token);
        break;
    }
    case FORTH_SPLIT_MUT: {
        ForthValue middle = pop_type(stack, FORTH_I64, token);
        ForthValue source = pop_type(stack, FORTH_MUT_SLICE, token);
        check_parent_access(body, source, token);
        ForthValue left = copy_value(body, source, token);
        ForthValue right = copy_value(body, source, token);
        left.exclusive = ++body->next_exclusive;
        right.exclusive = ++body->next_exclusive;
        if (body->direct) {
            direct_value(left, TF_ALIAS, 0, source.id, WIRE_NONE, 0, false, token);
            cf_tf_value(left.extent, TY_I64, TF_ALIAS, 0, middle.id, WIRE_NONE, 0, false, token.line);
            cf_tf_value(right.extent, TY_I64, OP_SUB, 0, source.extent, middle.id, 0, false, token.line);
            cf_tf_slice_sub(right.id, source.id, source.extent, middle.id, right.extent, token.line);
        } else {
            emit("if (__tf_v%u < 0 || __tf_v%u > __tf_n%u) abort();\n", middle.id, middle.id, source.id);
            emit("long long *__tf_p%u = __tf_p%u;\nlong long __tf_n%u = __tf_v%u;\n",
                 left.id, source.id, left.id, middle.id);
            emit("long long *__tf_p%u = __tf_v%u ? __tf_p%u + __tf_v%u : __tf_p%u;\n"
                 "long long __tf_n%u = __tf_n%u - __tf_v%u;\n",
                 right.id, middle.id, source.id, middle.id, source.id, right.id, source.id, middle.id);
        }
        push(stack, left, token);
        push(stack, right, token);
        break;
    }
    case FORTH_SET: {
        ForthValue value = pop_type(stack, FORTH_I64, token);
        ForthValue index = pop_type(stack, FORTH_I64, token);
        ForthValue slice = pop_slice(body, token);
        check_parent_access(body, slice, token);
        if (slice.type == FORTH_SLICE)
            cf_die(token.line, "tforth: 'slice!' requires an owned-slice or mut-slice");
        if (is_owner(slice.type)) check_owner_access(body, slice, token, OWNER_SLICE_WRITE);
        if (body->direct) {
            cf_tf_slice_store(slice.id, slice.extent, index.id, value.id, token.line);
        } else {
            check_bounds(slice, index);
            emit("__tf_p%u[__tf_v%u] = __tf_v%u;\n", slice.id, index.id, value.id);
        }
        push(stack, slice, token);
        break;
    }
    default:
        cf_die(token.line, "tforth: invalid buffer operation");
    }
}

static void reorder_stack(ForthStack *stack, ForthToken token, const unsigned *order, unsigned count) {
    ForthValue values[4];
    for (unsigned i = 0; i < count; i++) values[i] = peek(stack, count - 1 - i, token);
    for (unsigned i = 0; i < count; i++) stack->values[stack->count - count + i] = values[order[i]];
}

static void emit_bytes(ForthBody *body, ForthToken token, ForthValue address, ForthValue count) {
    ForthValue index = new_value(body, FORTH_I64, token);
    emit("for (long long __tf_v%u = 0; __tf_v%u < __tf_v%u; ++__tf_v%u)\n"
         "printf(\"%%c\", (int)(unsigned char)__tf_p%u[__tf_v%u]);\n",
         index.id, index.id, count.id, index.id, address.id, index.id);
}

typedef struct {
    ForthValue address, count;
} ForthByteRange;

static ForthByteRange pop_byte_range_as(ForthBody *body, ForthToken token, ForthType type) {
    ForthByteRange range;
    range.count = pop_type(&body->stack, FORTH_I64, token);
    range.address = pop_type(&body->stack, type, token);
    emit("if (__tf_v%u < 0 || __tf_v%u > __tf_n%u) abort();\n",
         range.count.id, range.count.id, range.address.id);
    return range;
}

static ForthByteRange pop_byte_range(ForthBody *body, ForthToken token) {
    return pop_byte_range_as(body, token, FORTH_CADDR);
}

static void emit_console(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    if (primitive == FORTH_KEY) {
        ForthValue byte = new_value(body, FORTH_I64, token);
        forth_input_used = true;
        emit("long long __tf_v%u = __tf_getchar();\n"
             "if (__tf_v%u < 0LL) __tf_v%u = -1LL;\n", byte.id, byte.id, byte.id);
        push(&body->stack, byte, token);
    } else if (primitive == FORTH_ACCEPT) {
        ForthByteRange range = pop_byte_range_as(body, token, FORTH_MUT_CADDR);
        ForthValue count = new_value(body, FORTH_I64, token);
        forth_input_used = true;
        emit("long long __tf_v%u = 0;\n"
             "while (__tf_v%u < __tf_v%u) {\n"
             "int ch = __tf_getchar();\nif (ch < 0 || ch == 10) break;\n"
             "__tf_p%u[__tf_v%u++] = (unsigned char)ch;\n}\n",
             count.id, count.id, range.count.id, range.address.id, count.id);
        push(&body->stack, count, token);
    } else {
        ForthValue count = pop_type(&body->stack, FORTH_I64, token);
        ForthValue index = new_value(body, FORTH_I64, token);
        emit("for (long long __tf_v%u = 0; __tf_v%u < __tf_v%u; ++__tf_v%u) printf(\" \");\n",
             index.id, index.id, count.id, index.id);
    }
}

static void emit_open_file(ForthBody *body, ForthToken token, bool create) {
    ForthValue mode = pop_type(&body->stack, FORTH_FILE_MODE, token);
    ForthByteRange path = pop_byte_range(body, token);
    ForthValue file = new_value(body, FORTH_FILE, token);
    ForthValue status = new_value(body, FORTH_I64, token);
    emit("void *__tf_v%u = __tf_open(__tf_p%u, __tf_v%u, __tf_v%u, %d);\n"
         "long long __tf_v%u = __tf_v%u ? 0LL : -1LL;\n",
         file.id, path.address.id, path.count.id, mode.id, create, status.id, file.id);
    push(&body->stack, file, token);
    push(&body->stack, status, token);
}

static void emit_file_transfer(ForthBody *body, ForthToken token, ForthPrimitive primitive, ForthValue file) {
    bool read = primitive == FORTH_READ_FILE || primitive == FORTH_READ_LINE;
    ForthByteRange range = pop_byte_range_as(body, token, read ? FORTH_MUT_CADDR : FORTH_CADDR);
    ForthValue status = new_value(body, FORTH_I64, token);
    unsigned p = range.address.id, n = range.count.id, f = file.id;
    push(&body->stack, file, token);
    if (primitive == FORTH_READ_LINE) {
        ForthValue count = new_value(body, FORTH_I64, token);
        ForthValue flag = new_value(body, FORTH_BOOL, token);
        emit("long long __tf_v%u = 0;\n_Bool __tf_v%u = 0;\n"
             "long long __tf_v%u = __tf_v%u ? __tf_read_line(__tf_v%u, __tf_p%u, __tf_v%u, "
             "&__tf_v%u, &__tf_v%u) : -1LL;\n",
             count.id, flag.id, status.id, f, f, p, n, count.id, flag.id);
        push(&body->stack, count, token);
        push(&body->stack, flag, token);
    } else if (read) {
        ForthValue count = new_value(body, FORTH_I64, token);
        emit("long long __tf_v%u = (__tf_v%u && __tf_v%u) ? "
             "(long long)__tf_fread(__tf_p%u, 1, (size_t)__tf_v%u, __tf_v%u) : 0LL;\n"
             "long long __tf_v%u = (!__tf_v%u || __tf_ferror(__tf_v%u)) ? -1LL : 0LL;\n",
             count.id, f, n, p, n, f, status.id, f, f);
        push(&body->stack, count, token);
    } else {
        emit("long long __tf_v%u = __tf_v%u ? __tf_write(__tf_v%u, __tf_p%u, __tf_v%u, %d) : -1LL;\n",
             status.id, f, f, p, n, primitive == FORTH_WRITE_LINE);
    }
    push(&body->stack, status, token);
}

static void emit_file_op(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    ForthStack *stack = &body->stack;
    if (primitive >= FORTH_READ_ONLY && primitive <= FORTH_READ_WRITE) {
        emit_literal(body, token, FORTH_FILE_MODE, primitive - FORTH_READ_ONLY);
        return;
    }
    if (primitive == FORTH_BIN) {
        expect_type(peek(stack, 0, token), FORTH_FILE_MODE, token);
        return; /* File words use binary mode throughout. */
    }
    forth_file_used = true;
    if (primitive == FORTH_OPEN_FILE || primitive == FORTH_CREATE_FILE) {
        emit_open_file(body, token, primitive == FORTH_CREATE_FILE);
        return;
    }
    ForthValue file = pop_type(stack, FORTH_FILE, token);
    if (primitive >= FORTH_READ_FILE && primitive <= FORTH_WRITE_LINE) {
        emit_file_transfer(body, token, primitive, file);
        return;
    }
    ForthValue status = new_value(body, FORTH_I64, token);
    if (primitive != FORTH_CLOSE_FILE && primitive != FORTH_REPOSITION_FILE && primitive != FORTH_RESIZE_FILE)
        push(stack, file, token);
    switch (primitive) {
    case FORTH_CLOSE_FILE:
    case FORTH_FLUSH_FILE:
        emit("long long __tf_v%u = __tf_v%u ? __tf_%s(__tf_v%u) : -1LL;\n",
             status.id, file.id, primitive == FORTH_CLOSE_FILE ? "fclose" : "fflush", file.id);
        break;
    case FORTH_FILE_POSITION:
    case FORTH_FILE_SIZE: {
        ForthValue pos = new_value(body, FORTH_I64, token);
        emit("long long __tf_v%u = __tf_v%u ? __tf_%s(__tf_v%u) : -1LL;\n"
             "long long __tf_v%u = __tf_v%u < 0LL ? -1LL : 0LL;\n",
             pos.id, file.id, primitive == FORTH_FILE_SIZE ? "fsize" : "ftell", file.id, status.id, pos.id);
        push(stack, pos, token);
        break;
    }
    case FORTH_REPOSITION_FILE: {
        ForthValue pos = pop_type(stack, FORTH_I64, token);
        emit("long long __tf_v%u = (__tf_v%u && __tf_v%u >= 0LL) ? __tf_fseek(__tf_v%u, __tf_v%u, 0) : -1LL;\n",
             status.id, file.id, pos.id, file.id, pos.id);
        push(stack, file, token);
        break;
    }
    case FORTH_RESIZE_FILE: {
        ForthValue size = pop_type(stack, FORTH_I64, token);
        forth_file_management_used = true;
        emit("long long __tf_v%u = (__tf_v%u && __tf_v%u >= 0LL) ? __tf_resize(__tf_v%u, __tf_v%u) : -1LL;\n",
             status.id, file.id, size.id, file.id, size.id);
        push(stack, file, token);
        break;
    }
    default:
        cf_die(token.line, "tforth: invalid file operation");
    }
    push(stack, status, token);
}

static void emit_file_management(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    forth_file_management_used = true;
    ForthByteRange path = pop_byte_range(body, token);
    ForthValue status = new_value(body, FORTH_I64, token);
    if (primitive == FORTH_RENAME_FILE) {
        ForthByteRange from = pop_byte_range(body, token);
        emit("long long __tf_v%u = __tf_rename(__tf_p%u, __tf_v%u, __tf_p%u, __tf_v%u);\n",
             status.id, from.address.id, from.count.id, path.address.id, path.count.id);
    } else if (primitive == FORTH_FILE_STATUS) {
        ForthValue kind = new_value(body, FORTH_I64, token);
        emit("long long __tf_v%u = __tf_path_status(__tf_p%u, __tf_v%u);\n"
             "long long __tf_v%u = __tf_v%u < 0LL ? -1LL : 0LL;\n",
             kind.id, path.address.id, path.count.id, status.id, kind.id);
        push(&body->stack, kind, token);
    } else {
        emit("long long __tf_v%u = __tf_delete(__tf_p%u, __tf_v%u);\n",
             status.id, path.address.id, path.count.id);
    }
    push(&body->stack, status, token);
}

static const char format_digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";

static void emit_number_print(ForthBody *body, ForthToken token, bool unsigned_value) {
    require_hosted(token);
    ForthValue value = pop_type(&body->stack, FORTH_I64, token);
    forth_base_used = true;
    forth_print_used = true;
    emit("__tf_print_number(__tf_v%u, %d);\n", value.id, unsigned_value);
}

static void emit_picture(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    forth_base_used = forth_picture_used = true;
    ForthStack *stack = &body->stack;
    if (primitive == FORTH_PICTURE_START) {
        emit("__tf_picture_at = 128LL;\n");
        return;
    }
    if (primitive == FORTH_PICTURE_END) {
        (void)pop_type(stack, FORTH_I64, token);
        ForthValue bytes = new_value(body, FORTH_OWNED_BYTES, token);
        ForthValue view = new_value(body, FORTH_CADDR, token);
        ForthValue count = new_value(body, FORTH_I64, token);
        view.owner = bytes.owner;
        emit("long long __tf_n%u = 128LL - __tf_picture_at;\n"
             "unsigned char *__tf_p%u = __tf_n%u ? calloc((size_t)__tf_n%u, 1) : 0;\n"
             "if (__tf_n%u && !__tf_p%u) abort();\n"
             "for (long long __tf_copy%u = 0; __tf_copy%u < __tf_n%u; ++__tf_copy%u)\n"
             "__tf_p%u[__tf_copy%u] = __tf_picture[__tf_picture_at + __tf_copy%u];\n"
             "const char *__tf_p%u = (const char *)__tf_p%u;\n"
             "long long __tf_n%u = __tf_n%u;\nlong long __tf_v%u = __tf_n%u;\n",
             bytes.id, bytes.id, bytes.id, bytes.id, bytes.id, bytes.id,
             bytes.id, bytes.id, bytes.id, bytes.id, bytes.id, bytes.id, bytes.id,
             view.id, bytes.id, view.id, bytes.id, count.id, bytes.id);
        push(stack, bytes, token);
        push(stack, view, token);
        push(stack, count, token);
        return;
    }
    ForthValue value = pop_type(stack, FORTH_I64, token);
    if (primitive == FORTH_HOLD) {
        emit("if ((unsigned long long)__tf_v%u > 255ULL) abort();\n__tf_hold((unsigned char)__tf_v%u);\n",
             value.id, value.id);
    } else if (primitive == FORTH_SIGN) {
        emit("if (__tf_v%u < 0LL) __tf_hold(45);\n", value.id);
    } else {
        ForthValue bits = new_value(body, FORTH_I64, token);
        emit("unsigned long long __tf_v%u = (unsigned long long)__tf_v%u;\n", bits.id, value.id);
        if (primitive == FORTH_PICTURE_DIGITS) emit("do {\n");
        emit("__tf_hold((unsigned char)\"%s\"[__tf_v%u %% (unsigned long long)__tf_base]);\n"
             "__tf_v%u /= (unsigned long long)__tf_base;\n", format_digits, bits.id, bits.id);
        if (primitive == FORTH_PICTURE_DIGITS) emit("} while (__tf_v%u);\n", bits.id);
        emit_signed_bits(body, token, bits);
    }
}

static ForthValue byte_view(ForthBody *body, ForthToken token, ForthValue source, ForthType type) {
    ForthValue view = new_value(body, type, token);
    view.owner = source.owner;
    return view;
}

static void emit_type(ForthBody *body, ForthToken token) {
    require_hosted(token);
    ForthStack *stack = &body->stack;
    ForthValue top = peek(stack, 0, token);
    if (top.type == FORTH_CSTR) {
        pop(stack, token);
        emit("printf(\"%%s\", __tf_v%u);\n", top.id);
    } else if (top.type == FORTH_STR) {
        pop(stack, token);
        ForthValue count = new_value(body, FORTH_I64, token);
        emit("long long __tf_v%u = __tf_n%u;\n", count.id, top.id);
        emit_bytes(body, token, top, count);
    } else {
        ForthByteRange range = pop_byte_range(body, token);
        emit_bytes(body, token, range.address, range.count);
    }
}

static void emit_byte_subview(ForthValue view, ForthValue address, ForthValue offset) {
    emit("const char *__tf_p%u = __tf_v%u ? __tf_p%u + __tf_v%u : __tf_p%u;\n",
         view.id, offset.id, address.id, offset.id, address.id);
}

static void emit_range_suffix(ForthBody *body, ForthToken token, ForthByteRange range, ForthValue offset) {
    ForthValue view = byte_view(body, token, range.address, FORTH_CADDR);
    ForthValue count = new_value(body, FORTH_I64, token);
    emit_byte_subview(view, range.address, offset);
    emit("long long __tf_n%u = __tf_v%u - __tf_v%u;\nlong long __tf_v%u = __tf_n%u;\n",
         view.id, range.count.id, offset.id, count.id, view.id);
    push(&body->stack, view, token);
    push(&body->stack, count, token);
}

static void emit_counted_view(ForthBody *body, ForthToken token) {
    require_hosted(token);
    ForthValue source = pop_type(&body->stack, FORTH_CADDR, token);
    ForthValue view = copy_value(body, source, token);
    ForthValue count = new_value(body, FORTH_I64, token);
    emit("if (!__tf_n%u) abort();\nlong long __tf_v%u = (unsigned char)__tf_p%u[0];\n"
         "if (__tf_v%u > __tf_n%u - 1LL) abort();\n",
         source.id, count.id, source.id, count.id, source.id);
    emit("const char *__tf_p%u = __tf_p%u + 1;\nlong long __tf_n%u = __tf_v%u;\n",
         view.id, source.id, view.id, count.id);
    push(&body->stack, view, token);
    push(&body->stack, count, token);
}

static void emit_byte_strings(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    if (primitive == FORTH_STRING_SKIP) {
        ForthValue offset = pop_type(&body->stack, FORTH_I64, token);
        ForthByteRange range = pop_byte_range(body, token);
        emit("if (__tf_v%u < 0 || __tf_v%u > __tf_v%u) abort();\n",
             offset.id, offset.id, range.count.id);
        emit_range_suffix(body, token, range, offset);
        return;
    }

    ForthByteRange right = pop_byte_range(body, token);
    ForthByteRange left = pop_byte_range(body, token);
    forth_byte_compare_used = true;
    unsigned a = left.count.id, b = right.count.id;
    if (primitive == FORTH_COMPARE) {
        ForthValue size = new_value(body, FORTH_I64, token);
        ForthValue order = new_value(body, FORTH_I32, token);
        ForthValue result = new_value(body, FORTH_I64, token);
        emit("long long __tf_v%u = __tf_v%u < __tf_v%u ? __tf_v%u : __tf_v%u;\n",
             size.id, a, b, a, b);
        emit("int __tf_v%u = __tf_byte_compare(__tf_p%u, __tf_p%u, __tf_v%u);\n",
             order.id, left.address.id, right.address.id, size.id);
        emit("long long __tf_v%u = __tf_v%u < 0 ? -1LL : __tf_v%u > 0 ? 1LL : "
             "__tf_v%u < __tf_v%u ? -1LL : __tf_v%u > __tf_v%u ? 1LL : 0LL;\n",
             result.id, order.id, order.id, a, b, a, b);
        push(&body->stack, result, token);
    } else {
        ForthValue offset = new_value(body, FORTH_I64, token);
        ForthValue found = new_value(body, FORTH_BOOL, token);
        emit("long long __tf_v%u = 0;\n_Bool __tf_v%u = !__tf_v%u;\n",
             offset.id, found.id, b);
        emit("if (__tf_v%u) {\nfor (; __tf_v%u <= __tf_v%u - __tf_v%u; ++__tf_v%u) {\n"
             "if (!__tf_byte_compare(__tf_p%u + __tf_v%u, __tf_p%u, __tf_v%u)) {\n"
             "__tf_v%u = 1;\nbreak;\n}\n}\n}\nif (!__tf_v%u) __tf_v%u = 0;\n",
             b, offset.id, a, b, offset.id, left.address.id, offset.id, right.address.id, b,
             found.id, found.id, offset.id);
        emit_range_suffix(body, token, left, offset);
        push(&body->stack, found, token);
    }
}

static void emit_utf8_guard(unsigned address, unsigned length, bool is_view) {
    forth_utf8_used = true;
    emit("if (!__tf_valid_utf8(__tf_p%u, __tf_%c%u)) abort();\n",
         address, is_view ? 'n' : 'v', length);
}

static void emit_owned_string(ForthBody *body, ForthToken token, bool append) {
    /* Check before consuming the source view. It must not alias a string
     * whose backing allocation this operation may invalidate. */
    if (append) {
        ForthValue old = expect_type(peek(&body->stack, 2, token), FORTH_STRING, token);
        check_owner_access(body, old, token, OWNER_EXCLUSIVE);
    }
    ForthByteRange input = pop_byte_range(body, token);
    emit_utf8_guard(input.address.id, input.count.id, false);
    ForthValue string;
    if (append) {
        ForthValue old = pop_type(&body->stack, FORTH_STRING, token);
        string = copy_value(body, old, token);
        emit("if (__tf_v%u > 9223372036854775807LL - __tf_n%u) abort();\n", input.count.id, old.id);
        emit("long long __tf_n%u = __tf_n%u + __tf_v%u;\n", string.id, old.id, input.count.id);
        emit("char *__tf_p%u = __tf_p%u;\nif (__tf_v%u) {\n"
             "__tf_p%u = calloc((size_t)__tf_n%u, 1);\nif (!__tf_p%u) abort();\n",
             string.id, old.id, input.count.id, string.id, string.id, string.id);
        emit("__tf_byte_copy(__tf_p%u, __tf_p%u, __tf_n%u);\n"
             "__tf_byte_copy(__tf_p%u + __tf_n%u, __tf_p%u, __tf_v%u);\nfree(__tf_p%u);\n}\n",
             string.id, old.id, old.id, string.id, old.id, input.address.id, input.count.id, old.id);
    } else {
        string = new_value(body, FORTH_STRING, token);
        emit("long long __tf_n%u = __tf_v%u;\n", string.id, input.count.id);
        emit("char *__tf_p%u = __tf_n%u ? calloc((size_t)__tf_n%u, 1) : 0;\n"
             "if (__tf_n%u && !__tf_p%u) abort();\n__tf_byte_copy(__tf_p%u, __tf_p%u, __tf_n%u);\n",
             string.id, string.id, string.id, string.id, string.id, string.id, input.address.id, string.id);
    }
    forth_byte_copy_used = true;
    push(&body->stack, string, token);
}

static void emit_utf8_op(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    ForthStack *stack = &body->stack;
    switch (primitive) {
    case FORTH_UTF8:
    case FORTH_IS_UTF8: {
        ForthByteRange range = pop_byte_range(body, token);
        if (primitive == FORTH_IS_UTF8) {
            ForthValue valid = new_value(body, FORTH_BOOL, token);
            forth_utf8_used = true;
            emit("_Bool __tf_v%u = __tf_valid_utf8(__tf_p%u, __tf_v%u);\n",
                 valid.id, range.address.id, range.count.id);
            push(stack, valid, token);
        } else {
            ForthValue view = byte_view(body, token, range.address, FORTH_STR);
            emit_utf8_guard(range.address.id, range.count.id, false);
            emit("const char *__tf_p%u = __tf_p%u;\nlong long __tf_n%u = __tf_v%u;\n",
                 view.id, range.address.id, view.id, range.count.id);
            push(stack, view, token);
        }
        break;
    }
    case FORTH_STR_SLICE: {
        ForthValue count = pop_type(stack, FORTH_I64, token);
        ForthValue offset = pop_type(stack, FORTH_I64, token);
        ForthValue source = pop_type(stack, FORTH_STR, token);
        ForthValue view = copy_value(body, source, token);
        ForthValue end = new_value(body, FORTH_I64, token);
        emit("if (__tf_v%u < 0 || __tf_v%u > __tf_n%u || __tf_v%u < 0 || "
             "__tf_v%u > __tf_n%u - __tf_v%u) abort();\n",
             offset.id, offset.id, source.id, count.id, count.id, source.id, offset.id);
        emit("long long __tf_v%u = __tf_v%u + __tf_v%u;\n", end.id, offset.id, count.id);
        /* In validated UTF-8 only continuation bytes are inside a code point. */
        emit("if ((__tf_v%u < __tf_n%u && ((unsigned char)__tf_p%u[__tf_v%u] & 192U) == 128U) || "
             "(__tf_v%u < __tf_n%u && ((unsigned char)__tf_p%u[__tf_v%u] & 192U) == 128U)) abort();\n",
             offset.id, source.id, source.id, offset.id, end.id, source.id, source.id, end.id);
        emit_byte_subview(view, source, offset);
        emit("long long __tf_n%u = __tf_v%u;\n", view.id, count.id);
        push(stack, view, token);
        break;
    }
    case FORTH_STR_LEN:
    case FORTH_STR_BYTES: {
        ForthValue source = pop(stack, token);
        ForthValue count = new_value(body, FORTH_I64, token);
        if (primitive == FORTH_STR_BYTES) {
            expect_type(source, FORTH_STR, token);
            ForthValue view = byte_view(body, token, source, FORTH_CADDR);
            declare_value(view);
            assign(view, source);
            push(stack, view, token);
        } else {
            if (source.type != FORTH_STRING) expect_type(source, FORTH_STR, token);
            push(stack, source, token);
        }
        emit("long long __tf_v%u = __tf_n%u;\n", count.id, source.id);
        push(stack, count, token);
        break;
    }
    case FORTH_STRING_NEW:
    case FORTH_STRING_APPEND:
        emit_owned_string(body, token, primitive == FORTH_STRING_APPEND);
        break;
    default:
        cf_die(token.line, "tforth: invalid UTF-8 operation");
    }
}

static void emit_address_add(ForthBody *body, ForthToken token, bool address_on_top) {
    require_hosted(token);
    ForthValue right = pop(&body->stack, token);
    ForthValue left = pop(&body->stack, token);
    ForthValue address = address_on_top ? right : left;
    ForthValue offset = expect_type(address_on_top ? left : right, FORTH_I64, token);
    ForthValue result = copy_value(body, address, token);
    emit("if (__tf_v%u < 0 || __tf_v%u > __tf_n%u) abort();\n",
         offset.id, offset.id, address.id);
    emit("%s __tf_p%u = __tf_v%u ? __tf_p%u + __tf_v%u : __tf_p%u;\n"
         "long long __tf_n%u = __tf_n%u - __tf_v%u;\n",
         value_ctype(result.type), result.id, offset.id, address.id, offset.id, address.id,
         result.id, address.id, offset.id);
    push(&body->stack, result, token);
}

static void emit_char_access(ForthBody *body, ForthToken token, ForthPrimitive primitive) {
    require_hosted(token);
    ForthValue address = pop(&body->stack, token);
    if (!is_byte_view(address.type)) (void)expect_type(address, FORTH_CADDR, token);
    emit("if (!__tf_n%u) abort();\n", address.id);
    ForthValue result = primitive == FORTH_CHAR_GET
        ? new_value(body, FORTH_I64, token) : copy_value(body, address, token);
    if (primitive == FORTH_CHAR_GET) {
        emit("long long __tf_v%u = (unsigned char)__tf_p%u[0];\n", result.id, address.id);
    } else {
        emit("%s __tf_p%u = __tf_p%u + 1;\nlong long __tf_n%u = __tf_n%u - 1;\n",
             value_ctype(result.type), result.id, address.id, result.id, address.id);
    }
    push(&body->stack, result, token);
}

static void emit_char_store(ForthBody *body, ForthToken token) {
    require_hosted(token);
    ForthValue address = pop_type(&body->stack, FORTH_MUT_CADDR, token);
    ForthValue value = pop_type(&body->stack, FORTH_I64, token);
    emit("if (!__tf_n%u || (unsigned long long)__tf_v%u > 255ULL) abort();\n", address.id, value.id);
    emit("__tf_p%u[0] = (unsigned char)__tf_v%u;\n", address.id, value.id);
}

static void emit_quoted_byte(unsigned char byte) {
    if (byte >= ' ' && byte < 127 && byte != '\\' && byte != '?' && byte != '"') emit("%c", byte);
    else emit("\\%03o", (unsigned)byte);
}

static size_t emit_escaped_quote(ForthToken token) {
    static const char escapes[] = "abeflnqrtvz\"\\";
    static const unsigned char values[] = {7, 8, 27, 12, 10, 10, 34, 13, 9, 11, 0, 34, 92};
    const unsigned char *p = (const unsigned char *)token.quoted.ptr;
    const unsigned char *end = p + token.quoted.len;
    size_t length = 0;
    while (p < end) {
        unsigned char byte = *p++;
        if (byte == '\\') {
            if (p == end) cf_die(token.line, "tforth: incomplete string escape");
            unsigned char escape = *p++;
            if (escape == 'm') {
                emit_quoted_byte(13);
                length++;
                byte = 10;
            } else if (escape == 'x') {
                if (end - p < 2 || literal_digit(p[0]) >= 16 || literal_digit(p[1]) >= 16)
                    cf_die(token.line, "tforth: expected two hexadecimal digits after \\x");
                byte = (unsigned char)(literal_digit(p[0]) * 16 + literal_digit(p[1]));
                p += 2;
            } else {
                const char *found = strchr(escapes, escape);
                if (!found) cf_die(token.line, "tforth: unsupported string escape");
                byte = values[found - escapes];
            }
        }
        emit_quoted_byte(byte);
        length++;
    }
    return length;
}

static void emit_quoted(ForthBody *body, ForthToken token) {
    bool print = *token.text.ptr == '.';
    bool counted = *token.text.ptr == 'c' || *token.text.ptr == 'C';
    if (token.text.len == 3 && token.quoted.ptr[token.quoted.len] != '"')
        cf_die(token.line, "tforth: unterminated escaped string literal");
    if (print) require_hosted(token);
    ForthValue address = new_value(body, FORTH_CADDR, token);
    emit("const char *__tf_p%u = \"", address.id);
    size_t length = token.quoted.len;
    if (token.text.len == 3) {
        length = emit_escaped_quote(token);
    } else {
        if (counted) {
            if (length > 255) cf_die(token.line, "tforth: counted string exceeds 255 bytes");
            emit("\\%03o", (unsigned)length);
        }
        for (size_t i = 0; i < length; i++) emit_quoted_byte((unsigned char)token.quoted.ptr[i]);
    }
    emit("\";\nlong long __tf_n%u = %zuLL;\n", address.id, length + counted);
    if (counted) {
        push(&body->stack, address, token);
        return;
    }
    ForthValue count = new_value(body, FORTH_I64, token);
    emit("long long __tf_v%u = __tf_n%u;\n", count.id, address.id);
    if (print) {
        emit_bytes(body, token, address, count);
    } else {
        push(&body->stack, address, token);
        push(&body->stack, count, token);
    }
}

static ForthDoLoop *active_do(const ForthBody *body) {
    ForthDoLoop *loop = body->do_loop;
    while (loop && loop->depth > body->loop_depth) loop = loop->outer;
    return loop;
}

static ForthDoLoop *enclosing_do(ForthBody *body, ForthToken token) {
    ForthDoLoop *loop = active_do(body);
    if (!loop)
        cf_die(token.line, "tforth: '%.*s' requires an enclosing DO or ?DO", CF_STR_FMT(token.text));
    return loop;
}

static void emit_loop_index(ForthBody *body, ForthToken token, bool outer) {
    ForthDoLoop *loop = enclosing_do(body, token);
    if (outer) {
        loop = loop->outer;
        if (!loop) cf_die(token.line, "tforth: J requires two enclosing counted loops");
    }
    ForthValue source = loop->index;
    ForthValue index = copy_value(body, source, token);
    declare_value(index);
    assign(index, source);
    push(&body->stack, index, token);
}

static void emit_indexed_stack(ForthBody *body, ForthToken token, bool roll) {
    ForthStack *stack = &body->stack;
    ForthValue index = pop_type(stack, FORTH_I64, token);
    if (!stack->count || (index.literal && (index.integer < 0 || (uint64_t)index.integer >= stack->count)))
        cf_die(token.line, "tforth: '%.*s' stack index out of range", CF_STR_FMT(token.text));
    if (index.literal) {
        unsigned slot = stack->count - 1 - (unsigned)index.integer;
        if (roll) {
            ForthValue value = stack->values[slot];
            memmove(&stack->values[slot], &stack->values[slot + 1],
                    (stack->count - slot - 1) * sizeof(value));
            stack->values[stack->count - 1] = value;
        } else {
            duplicate(stack, (unsigned)index.integer, token);
        }
        return;
    }

    if (body->direct) direct_unsupported(token);
    /* A runtime permutation has one static layout. Permit it only when
     * all candidate cells agree on type and provenance and can be copied. */
    ForthValue first = stack->values[0];
    check_copy(first, token);
    for (unsigned i = 1; i < stack->count; i++) {
        ForthValue value = stack->values[i];
        if (value.type != first.type || !same_owner_origins(value, first) || value.exclusive != first.exclusive)
            cf_die(token.line, "tforth: '%.*s' needs a literal index for mixed stack types or origins",
                   CF_STR_FMT(token.text));
    }
    if (first.type == FORTH_SLICE)
        for (unsigned i = 0; i < stack->count; i++) cf_tf_loans_use(stack->values[i].id, token.line);
    require_hosted(token);
    emit("if (__tf_v%u < 0 || __tf_v%u >= %uLL) abort();\n",
         index.id, index.id, stack->count);
    ForthValue selected = copy_value(body, first, token);
    declare_value(selected);
    assign(selected, stack->values[stack->count - 1]);
    ForthStack originals = *stack;
    for (unsigned depth = 1; depth < originals.count; depth++) {
        unsigned slot = originals.count - 1 - depth;
        emit("if (__tf_v%u == %uLL) {\n", index.id, depth);
        assign(selected, originals.values[slot]);
        emit("}\n");
    }
    if (roll) {
        stack->count--;
        for (unsigned slot = 0; slot < stack->count; slot++) {
            unsigned depth = originals.count - 1 - slot;
            ForthValue dest = copy_value(body, originals.values[slot], token);
            declare_value(dest);
            emit("if (__tf_v%u >= %uLL) {\n", index.id, depth);
            assign(dest, originals.values[slot + 1]);
            emit("} else {\n");
            assign(dest, originals.values[slot]);
            emit("}\n");
            stack->values[slot] = dest;
        }
    }
    push(stack, selected, token);
}

static void emit_character_name(ForthBody *body, ForthToken token) {
    ForthToken name = next_token(&body->lexer);
    if (!name.text.len) cf_die(name.line, "tforth: expected a character name");
    emit_literal(body, token, FORTH_I64, (unsigned char)*name.text.ptr);
}

static bool direct_primitive(ForthPrimitive primitive) {
    return primitive <= FORTH_XOR ||
           (primitive >= FORTH_INC && primitive <= FORTH_ZERO_LT) ||
           (primitive >= FORTH_WRAP_ADD && primitive <= FORTH_WRAP_MUL) ||
           primitive == FORTH_NARROW || primitive == FORTH_WIDEN || primitive == FORTH_TRUE ||
           primitive == FORTH_FALSE || primitive == FORTH_CHAR_LITERAL ||
           (primitive >= FORTH_DIVMOD && primitive <= FORTH_RSHIFT) ||
           primitive == FORTH_NEW || primitive == FORTH_BORROW || primitive == FORTH_BORROW_MUT ||
           primitive == FORTH_LEN || primitive == FORTH_GET || primitive == FORTH_SET || primitive == FORTH_SLICE_SUB ||
           primitive == FORTH_SPLIT_MUT || primitive == FORTH_REBORROW || primitive == FORTH_RECURSE || primitive == FORTH_USER_WORD;
}

static void task_stack_slots(const ForthStack *stack, unsigned first, ForthToken token, bool save) {
    for (unsigned i = 0; i < stack->count; i++) {
        ForthValue value = stack->values[i];
        unsigned slot = first + i;
        if (value.type == FORTH_OWNED_SLICE) {
            if (save)
                emit("__tf_slots[%u].data = __tf_p%u; __tf_slots[%u].value = __tf_n%u;\n",
                     slot, value.id, slot, value.id);
            else
                emit("__tf_p%u = __tf_slots[%u].data; __tf_n%u = __tf_slots[%u].value;\n",
                     value.id, slot, value.id, slot);
        } else if (value.type == FORTH_I64 || value.type == FORTH_I32 || value.type == FORTH_BOOL) {
            if (save)
                emit("__tf_slots[%u].data = 0; __tf_slots[%u].value = __tf_v%u;\n", slot, slot, value.id);
            else
                emit("__tf_v%u = __tf_slots[%u].value;\n", value.id, slot);
        } else {
            cf_die(token.line, "tforth: '%s' cannot cross task-yield", type_names[value.type]);
        }
    }
}

static void emit_task_yield(ForthBody *body, ForthToken token) {
    if (!body->word || !body->word->task)
        cf_die(token.line, "tforth: task-yield requires a task word");
    if (body->resume_count == MAX_LOCALS)
        cf_die(token.line, "tforth: too many suspension points in task word");
    unsigned slots = body->stack.count + body->returns.count;
    if (slots > body->frame_slots) body->frame_slots = slots;
    unsigned resume = body->next_label++;
    body->resume_labels[body->resume_count++] = resume;
    task_stack_slots(&body->stack, 0, token, true);
    task_stack_slots(&body->returns, body->stack.count, token, true);
    emit("__tf_frame->count = %u; __tf_frame->state = %u; return;\n__tf_l%u:;\n",
         slots, body->resume_count + 1, resume);
    task_stack_slots(&body->stack, 0, token, false);
    task_stack_slots(&body->returns, body->stack.count, token, false);
}

static void emit_atom(ForthBody *body, ForthToken token) {
    ForthStack *stack = &body->stack;
    bool worker = body->word && body->word->worker, task = body->word && body->word->task;
    if ((worker || task) && (token.quoted.ptr || *token.text.ptr == '"'))
        cf_die(token.line, "tforth: workers and tasks support only scalar and owned slice operations");
    if (token.quoted.ptr) {
        if (body->direct) direct_unsupported(token);
        emit_quoted(body, token);
        return;
    }
    if (*token.text.ptr == '"') {
        if (body->direct) direct_unsupported(token);
        ForthValue value = new_value(body, FORTH_CSTR, token);
        emit("const char *__tf_v%u = %.*s;\n", value.id, CF_STR_FMT(token.text));
        push(stack, value, token);
        return;
    }
    const ForthLocal *local = find_local(body, token);
    if (local) {
        ForthValue value = local->value;
        if (local_is_mutable(value)) {
            /* A later TO must not change a value already on the data stack. */
            value = copy_value(body, value, token);
            declare_value(value);
            assign(value, local->value);
        }
        push(stack, value, token);
        return;
    }
    ForthPrimitive primitive = find_primitive(token);
    if (primitive == FORTH_ABS && find_word(token)) primitive = FORTH_USER_WORD;
    if (body->direct && !direct_primitive(primitive)) direct_unsupported(token);
    if ((worker || task) && !direct_primitive(primitive) && !(task && primitive == FORTH_TASK_YIELD))
        cf_die(token.line, "tforth: '%.*s' is outside the %s subset", CF_STR_FMT(token.text),
               worker ? "checked thread worker" : "checked task");
    switch (primitive) {
    case FORTH_DUP:
    case FORTH_OVER:
        duplicate(stack, primitive == FORTH_OVER, token);
        break;
    case FORTH_PAIR_DUP:
    case FORTH_PAIR_OVER: {
        unsigned depth = primitive == FORTH_PAIR_DUP ? 1 : 3;
        duplicate(stack, depth, token);
        duplicate(stack, depth, token);
        break;
    }
    case FORTH_SWAP:
        reorder_stack(stack, token, (const unsigned[]){1, 0}, 2);
        break;
    case FORTH_ROT:
        reorder_stack(stack, token, (const unsigned[]){1, 2, 0}, 3);
        break;
    case FORTH_NROT:
        reorder_stack(stack, token, (const unsigned[]){2, 0, 1}, 3);
        break;
    case FORTH_PAIR_SWAP:
        reorder_stack(stack, token, (const unsigned[]){2, 3, 0, 1}, 4);
        break;
    case FORTH_NIP:
        reorder_stack(stack, token, (const unsigned[]){1, 0}, 2);
        discard(body, token);
        break;
    case FORTH_TUCK:
        (void)peek(stack, 1, token);
        duplicate(stack, 0, token);
        reorder_stack(stack, token, (const unsigned[]){2, 0, 1}, 3);
        break;
    case FORTH_PICK:
    case FORTH_ROLL:
        emit_indexed_stack(body, token, primitive == FORTH_ROLL);
        break;
    case FORTH_QDUP: {
        ForthValue value = peek(stack, 0, token);
        expect_type(value, FORTH_I64, token);
        if (!value.literal)
            cf_die(token.line, "tforth: ?DUP requires a known integer stack value");
        if (value.integer) duplicate(stack, 0, token);
        break;
    }
    case FORTH_TO_R:
    case FORTH_FROM_R:
    case FORTH_COPY_R:
    case FORTH_PAIR_TO_R:
    case FORTH_PAIR_FROM_R:
    case FORTH_PAIR_COPY_R: {
        bool to_return = primitive == FORTH_TO_R || primitive == FORTH_PAIR_TO_R;
        bool copy = primitive == FORTH_COPY_R || primitive == FORTH_PAIR_COPY_R;
        unsigned count = primitive >= FORTH_PAIR_TO_R ? 2 : 1;
        ForthStack *source = to_return ? stack : &body->returns;
        ForthStack *dest = to_return ? &body->returns : stack;
        for (unsigned i = count; i > 0; i--) {
            ForthValue value = peek(source, i - 1, token);
            if (copy) check_copy(value, token);
            push(dest, value, token);
        }
        if (!copy) source->count -= count;
        break;
    }
    case FORTH_PAIR_DROP:
        (void)peek(stack, 1, token);
        discard(body, token);
        /* Fall through to drop the remaining item. */
    case FORTH_DROP:
        discard(body, token);
        break;
    case FORTH_TRUE:
    case FORTH_FALSE:
        emit_literal(body, token, FORTH_BOOL, primitive == FORTH_TRUE);
        break;
    case FORTH_PRINT_INT:
    case FORTH_PRINT_UNSIGNED: {
        emit_number_print(body, token, primitive == FORTH_PRINT_UNSIGNED);
        break;
    }
    case FORTH_DECIMAL:
    case FORTH_HEX:
        forth_base_used = true;
        emit("__tf_base = %uLL;\n", primitive == FORTH_HEX ? 16U : 10U);
        break;
    case FORTH_PICTURE_START:
    case FORTH_PICTURE_DIGIT:
    case FORTH_PICTURE_DIGITS:
    case FORTH_PICTURE_END:
    case FORTH_HOLD:
    case FORTH_SIGN:
        emit_picture(body, token, primitive);
        break;
    case FORTH_TYPE:
        emit_type(body, token);
        break;
    case FORTH_KEY:
    case FORTH_ACCEPT:
    case FORTH_SPACES:
        emit_console(body, token, primitive);
        break;
    case FORTH_CHAR_LITERAL:
        emit_character_name(body, token);
        break;
    case FORTH_READ_ONLY:
    case FORTH_WRITE_ONLY:
    case FORTH_READ_WRITE:
    case FORTH_BIN:
    case FORTH_OPEN_FILE:
    case FORTH_CREATE_FILE:
    case FORTH_CLOSE_FILE:
    case FORTH_READ_FILE:
    case FORTH_WRITE_FILE:
    case FORTH_READ_LINE:
    case FORTH_WRITE_LINE:
    case FORTH_FLUSH_FILE:
    case FORTH_FILE_POSITION:
    case FORTH_FILE_SIZE:
    case FORTH_REPOSITION_FILE:
    case FORTH_RESIZE_FILE:
        emit_file_op(body, token, primitive);
        break;
    case FORTH_FILE_STATUS:
    case FORTH_DELETE_FILE:
    case FORTH_RENAME_FILE:
        emit_file_management(body, token, primitive);
        break;
    case FORTH_STRING_SKIP:
    case FORTH_COMPARE:
    case FORTH_SEARCH:
        emit_byte_strings(body, token, primitive);
        break;
    case FORTH_UTF8:
    case FORTH_IS_UTF8:
    case FORTH_STR_SLICE:
    case FORTH_STR_LEN:
    case FORTH_STR_BYTES:
    case FORTH_STRING_NEW:
    case FORTH_STRING_APPEND:
        emit_utf8_op(body, token, primitive);
        break;
    case FORTH_EMIT: {
        require_hosted(token);
        ForthValue value = pop_type(stack, FORTH_I64, token);
        emit("if ((unsigned long long)__tf_v%u > 255ULL) abort();\n", value.id);
        emit("printf(\"%%c\", (int)__tf_v%u);\n", value.id);
        break;
    }
    case FORTH_CR:
    case FORTH_SPACE:
        require_hosted(token);
        emit("printf(\"%s\");\n", primitive == FORTH_CR ? "\\n" : " ");
        break;
    case FORTH_INC:
    case FORTH_DEC:
    case FORTH_ZERO_EQ:
    case FORTH_ZERO_LT:
        emit_integer_unary(body, token, primitive);
        break;
    case FORTH_CHAR_GET:
    case FORTH_CHAR_NEXT:
        emit_char_access(body, token, primitive);
        break;
    case FORTH_CHAR_STORE:
        emit_char_store(body, token);
        break;
    case FORTH_CHARS:
        expect_type(peek(stack, 0, token), FORTH_I64, token);
        break;
    case FORTH_FETCH:
    case FORTH_STORE:
    case FORTH_PAIR_FETCH:
    case FORTH_PAIR_STORE:
        emit_cell_access(body, token, primitive);
        break;
    case FORTH_ADD:
        if (is_byte_view(peek(stack, 0, token).type))
            emit_address_add(body, token, true);
        else if (is_byte_view(peek(stack, 1, token).type))
            emit_address_add(body, token, false);
        else
            emit_operator(body, token, primitive);
        break;
    case FORTH_AND:
    case FORTH_OR:
    case FORTH_XOR:
        emit_logic(body, token, primitive);
        break;
    case FORTH_TO_FLAG:
    case FORTH_FROM_FLAG:
        emit_flag_conversion(body, token, primitive == FORTH_TO_FLAG);
        break;
    case FORTH_NOT:
    case FORTH_INVERT: {
        ForthValue value = pop(stack, token);
        bool flag = value.type == FORTH_BOOL;
        if (primitive == FORTH_NOT) expect_type(value, FORTH_BOOL, token);
        else if (!flag) expect_type(value, FORTH_I64, token);
        ForthValue result = new_value(body, value.type, token);
        emit("%s __tf_v%u = %c__tf_v%u;\n",
             value_ctype(value.type), result.id, flag ? '!' : '~', value.id);
        push(stack, result, token);
        break;
    }
    case FORTH_RECURSE:
        if (!body->word) cf_die(token.line, "tforth: RECURSE requires a word definition");
        emit_call(body, body->word, token);
        break;
    case FORTH_TO: {
        ForthToken name = next_code_token(&body->lexer);
        const ForthLocal *target = find_local(body, name);
        if (!target || !local_is_mutable(target->value))
            cf_die(name.line, "tforth: TO expects a mutable scalar local");
        assign(target->value, pop_type(stack, target->value.type, token));
        break;
    }
    case FORTH_NARROW:
    case FORTH_WIDEN:
        emit_conversion(body, token, primitive == FORTH_NARROW);
        break;
    case FORTH_WRAP_ADD:
    case FORTH_WRAP_SUB:
    case FORTH_WRAP_MUL:
        emit_wrapping_operator(body, token, primitive);
        break;
    case FORTH_NEGATE:
    case FORTH_ABS:
    case FORTH_MIN:
    case FORTH_MAX:
    case FORTH_DIVMOD:
    case FORTH_LSHIFT:
    case FORTH_RSHIFT:
    case FORTH_UNSIGNED_LT:
        emit_extra_arithmetic(body, token, primitive);
        break;
    case FORTH_NEW:
    case FORTH_BYTES_NEW:
    case FORTH_BORROW:
    case FORTH_BORROW_MUT:
    case FORTH_LEN:
    case FORTH_BYTES_LEN:
    case FORTH_GET:
    case FORTH_SET:
    case FORTH_SLICE_SUB:
    case FORTH_SPLIT_MUT:
    case FORTH_REBORROW:
        emit_buffer_op(body, token, primitive);
        break;
    case FORTH_TASK_START: {
        ForthToken name = next_code_token(&body->lexer);
        const ForthWord *word = find_word(name);
        if (!word || !word->task)
            cf_die(name.line, "tforth: task-start requires a declared task word");
        ForthValue owner = pop_type(stack, FORTH_OWNED_SLICE, token);
        check_owner_access(body, owner, token, OWNER_EXCLUSIVE);
        ForthValue handle = new_value(body, FORTH_TASK, token);
        emit("struct __tf_task *__tf_v%u = __tf_start_task_%u(__tf_p%u, __tf_n%u);\n",
             handle.id, (unsigned)(word - forth_words), owner.id, owner.id);
        push(stack, handle, token);
        break;
    }
    case FORTH_TASK_YIELD:
        emit_task_yield(body, token);
        break;
    case FORTH_TASK_CANCEL: {
        ForthValue handle = pop_type(stack, FORTH_TASK, token);
        emit("__tf_cancel_task(__tf_v%u);\n", handle.id);
        break;
    }
    case FORTH_JOIN_THREAD: {
        ForthValue handle = pop_type(stack, FORTH_THREAD, token);
        ForthValue owner = new_value(body, FORTH_OWNED_SLICE, token);
        emit("long long __tf_n%u;\nlong long *__tf_p%u = __tf_join(__tf_v%u, &__tf_n%u);\n",
             owner.id, owner.id, handle.id, owner.id);
        push(stack, owner, token);
        break;
    }
    case FORTH_USER_WORD: {
        const ForthWord *word = find_word(token);
        int64_t literal;
        if ((worker || task) && (is_token(token, "base") ||
                               (word && (word->kind == FORTH_VARIABLE || word->kind == FORTH_PAIR_VARIABLE))))
            cf_die(token.line, "tforth: a %s cannot access shared mutable state", worker ? "thread worker" : "task word");
        if (word) emit_word_use(body, word, token);
        else if (body->direct && (is_token(token, "i") || is_token(token, "j") ||
                                  is_token(token, "count") || is_token(token, "base"))) direct_unsupported(token);
        else if (is_token(token, "i") || is_token(token, "j"))
            emit_loop_index(body, token, is_token(token, "j"));
        else if (is_token(token, "count")) emit_counted_view(body, token);
        else if (is_token(token, "depth")) emit_literal(body, token, FORTH_I64, stack->count);
        else if (is_token(token, "base")) {
            forth_base_used = true;
            push(stack, (ForthValue){.type = FORTH_BASE_CELL}, token);
        }
        else if (is_token(token, "char")) emit_character_name(body, token);
        else if (integer_literal(token, body->lexer.radix, &literal)) emit_literal(body, token, FORTH_I64, literal);
        else cf_die(token.line, "tforth: unknown word '%.*s'", CF_STR_FMT(token.text));
        break;
    }
    default:
        emit_operator(body, token, primitive);
        break;
    }
}

typedef struct {
    const ForthStack *data, *returns;
} ForthStacks;

static bool has_origin(ForthStacks stacks, unsigned origin, bool views_only) {
    const ForthStack *both[] = {stacks.data, stacks.returns};
    for (unsigned s = 0; s < 2; s++) {
        for (unsigned i = 0; i < both[s]->count; i++) {
            ForthValue value = both[s]->values[i];
            if (has_owner_origin(value, origin) && (!views_only || !is_owner(value.type))) return true;
        }
    }
    return false;
}

static bool joins_owners(ForthStacks left, ForthStacks right, ForthValue a, ForthValue b) {
    /* Each edge supplies one allocation for the slot. Neither allocation may
     * have a live view or be represented elsewhere on the opposite edge. */
    return a.type == FORTH_OWNED_SLICE && !has_origin(left, a.owner, true) &&
           !has_origin(left, b.owner, false) && !has_origin(right, a.owner, false) &&
           !has_origin(right, b.owner, true);
}

static bool mergeable_view(ForthValue value) {
    return value.type == FORTH_SLICE && !value.exclusive;
}

static void merge_stack_origins(ForthStack *dest, const ForthStack *source, ForthToken token) {
    for (unsigned i = 0; i < dest->count; i++) {
        ForthValue *a = &dest->values[i];
        ForthValue b = source->values[i];
        if (!mergeable_view(*a) || same_owner_origins(*a, b)) continue;
        if (forth_origin_count == MAX_LOCALS) cf_die(token.line, "tforth: too many merged slice origins");
        uint64_t *bits = forth_origins[forth_origin_count];
        memset(bits, 0, sizeof(*forth_origins));
        add_owner_origins(bits, *a);
        add_owner_origins(bits, b);
        a->origins = ++forth_origin_count;
    }
}

static void check_stack_join(const ForthStack *a, const ForthStack *b, ForthToken token,
                             ForthStacks left, ForthStacks right, bool merge_views) {
    if (a->count != b->count)
        cf_die(token.line, "tforth: stack depth differs at '%.*s' (%u versus %u)",
               CF_STR_FMT(token.text), a->count, b->count);
    for (unsigned i = 0; i < a->count; i++) {
        if (a->values[i].type != b->values[i].type)
            cf_die(token.line, "tforth: stack types differ at '%.*s' in slot %u (%s versus %s)",
                   CF_STR_FMT(token.text), i + 1, type_names[a->values[i].type], type_names[b->values[i].type]);
        if (a->values[i].exclusive != b->values[i].exclusive) {
            unsigned origin_a = a->values[i].exclusive, origin_b = b->values[i].exclusive;
            /* An unborrowed mutable view can select either incoming capability.
             * A reborrow may still be associated with an incoming parent. */
            if (a->values[i].type != FORTH_MUT_SLICE || !left.data ||
                has_reborrow(left.data, origin_a) || has_reborrow(left.returns, origin_a) ||
                has_reborrow(right.data, origin_b) || has_reborrow(right.returns, origin_b))
                cf_die(token.line, "tforth: reborrow origin differs at '%.*s' in stack slot %u",
                       CF_STR_FMT(token.text), i + 1);
        }
        if (!same_owner_origins(a->values[i], b->values[i]) &&
            !(merge_views && mergeable_view(a->values[i])) &&
            !(left.data && joins_owners(left, right, a->values[i], b->values[i])))
            cf_die(token.line, "tforth: ownership differs at '%.*s' in stack slot %u",
                   CF_STR_FMT(token.text), i + 1);
    }
}

static void check_join(const ForthStack *a, const ForthStack *b, ForthToken token) {
    check_stack_join(a, b, token, (ForthStacks){0}, (ForthStacks){0}, false);
}

static void check_owner_join(ForthStacks left, ForthStacks right, ForthToken token, bool merge_views) {
    check_stack_join(left.data, right.data, token, left, right, merge_views);
    if (left.returns->count != right.returns->count)
        cf_die(token.line, "tforth: return stack depth differs at '%.*s'", CF_STR_FMT(token.text));
    check_stack_join(left.returns, right.returns, token, left, right, merge_views);
}

static unsigned flow_label(ForthBody *body, ForthToken token) {
    unsigned label = body->direct ? cf_tf_block(token.line) : body->next_label++;
    cf_tf_loans_label(label, token.line);
    return label;
}

static void flow_enter(ForthBody *body, unsigned label, ForthToken token) {
    cf_tf_loans_enter(label);
    if (body->direct) cf_tf_enter(label, token.line);
    else emit("__tf_l%u:;\n", label);
}

static void flow_jump(ForthBody *body, unsigned label, ForthToken token) {
    cf_tf_loans_jump(label);
    if (body->direct) cf_tf_jump(label, token.line);
    else emit("goto __tf_l%u;\n", label);
}

static void flow_branch(ForthBody *body, unsigned label, ForthValue condition,
                        bool when_zero, ForthToken token) {
    if (body->direct) cf_tf_branch(label, condition.id, when_zero, token.line);
    else emit("if (%s__tf_v%u) goto __tf_l%u;\n", when_zero ? "!" : "", condition.id, label);
}

static void pass_value(ForthValue dest, ForthValue source, ForthToken token) {
    cf_tf_pass(dest.id, source.id, scalar_type(dest.type), token.line);
    if (is_slice(dest.type)) cf_tf_pass(dest.extent, source.extent, TY_I64, token.line);
}

static ForthStack capture_stack(ForthBody *body, const ForthStack *stack, ForthToken token) {
    /* Each edge gets its own storage while keeping the types and ownership of
     * the logical stack. Loop back-edges can then assign all slots in parallel. */
    ForthStack captured = {.count = stack->count};
    for (unsigned i = 0; i < captured.count; i++) {
        ForthValue source = stack->values[i];
        ForthValue dest = copy_value(body, source, token);
        captured.values[i] = dest;
        if (dest.type == FORTH_SLICE) {
            cf_tf_loans_copy(dest.id, source.id, token.line);
            cf_tf_loans_end_copies(token.line);
        }
        if (body->direct) {
            pass_value(dest, source, token);
        } else {
            declare_value(dest);
            assign(dest, source);
        }
    }
    return captured;
}

static void assign_stack(const ForthStack *dest, const ForthStack *source) {
    for (unsigned i = 0; i < dest->count; i++) assign(dest->values[i], source->values[i]);
}

static void loan_assign_stack(const ForthStack *dest, const ForthStack *source, ForthToken token) {
    for (unsigned i = 0; i < dest->count; i++)
        if (dest->values[i].type == FORTH_SLICE)
            cf_tf_loans_copy(dest->values[i].id, source->values[i].id, token.line);
}

static void flow_assign(ForthBody *body, const ForthStack *dest, const ForthStack *source, ForthToken token) {
    if (body->direct) {
        for (unsigned i = 0; i < dest->count; i++) pass_value(dest->values[i], source->values[i], token);
    } else {
        assign_stack(dest, source);
    }
}

static void check_return_join(const ForthStack *a, const ForthStack *b, ForthToken token) {
    if (a->count != b->count)
        cf_die(token.line, "tforth: return stack depth differs at '%.*s'", CF_STR_FMT(token.text));
    check_join(a, b, token);
}

static void join_stack(ForthBody *body, ForthJoin *join, ForthToken token) {
    if (!join->reached) {
        join->stack = capture_stack(body, &body->stack, token);
        join->returns = capture_stack(body, &body->returns, token);
        join->loop_depth = body->loop_depth;
        join->reached = true;
        return;
    }
    if (join->loop_depth != body->loop_depth)
        cf_die(token.line, "tforth: counted-loop state differs at '%.*s'", CF_STR_FMT(token.text));
    check_join(&join->stack, &body->stack, token);
    check_return_join(&join->returns, &body->returns, token);
    loan_assign_stack(&join->stack, &body->stack, token);
    loan_assign_stack(&join->returns, &body->returns, token);
    cf_tf_loans_end_copies(token.line);
    assign_stack(&join->stack, &body->stack);
    assign_stack(&join->returns, &body->returns);
}

static void finish_join(ForthBody *body, const ForthJoin *join, ForthToken token) {
    body->reachable = join->reached;
    if (join->reached) {
        flow_enter(body, join->label, token);
        body->stack = join->stack;
        body->returns = join->returns;
        body->loop_depth = join->loop_depth;
    }
}

static void emit_back_edge(ForthBody *body, const ForthStack *entry, const ForthStack *return_entry,
                          unsigned loop_depth,
                          unsigned begin, ForthToken token) {
    if (body->loop_depth != loop_depth)
        cf_die(token.line, "tforth: counted-loop state differs at '%.*s'", CF_STR_FMT(token.text));
    ForthStacks header = {entry, return_entry}, edge = {&body->stack, &body->returns};
    check_owner_join(header, edge, token, false);
    if (body->direct) {
        loan_assign_stack(entry, &body->stack, token);
        loan_assign_stack(return_entry, &body->returns, token);
        cf_tf_loans_end_copies(token.line);
        flow_assign(body, entry, &body->stack, token);
        flow_assign(body, return_entry, &body->returns, token);
    } else {
        ForthStack next = capture_stack(body, &body->stack, token);
        ForthStack next_returns = capture_stack(body, &body->returns, token);
        loan_assign_stack(entry, &next, token);
        loan_assign_stack(return_entry, &next_returns, token);
        cf_tf_loans_end_copies(token.line);
        assign_stack(entry, &next);
        assign_stack(return_entry, &next_returns);
    }
    flow_jump(body, begin, token);
}

static ForthToken emit_sequence(ForthBody *body, unsigned depth);

static void emit_return(ForthBody *body, ForthToken token) {
    if (body->returns.count)
        cf_die(token.line, "tforth: return stack must be empty at '%.*s'", CF_STR_FMT(token.text));
    const ForthWord *word = body->word;
    ForthType type = word ? word->result : FORTH_VOID;
    unsigned expected = type != FORTH_VOID;
    if (body->stack.count != expected) {
        CfStr name = word ? word->name.text : CF_STR_LIT("top-level code");
        cf_die(token.line, "tforth: '%.*s' leaves %u stack values, expected %u",
               CF_STR_FMT(name), body->stack.count, expected);
    }
    if (expected) {
        ForthValue result = pop_type(&body->stack, type, token);
        if (type == FORTH_SLICE) {
            if (result.origins || result.owner != body->result_origin)
                cf_die(token.line, "tforth: borrowed slice result must come from its declared input");
            cf_tf_loans_use(result.id, token.line);
        }
        if (word->task) {
            emit("__tf_slots[0].data = __tf_p%u; __tf_slots[0].value = __tf_n%u;\n"
                 "__tf_frame->state = 0; return;\n", result.id, result.id);
        } else if (body->direct) {
            if (is_token(word->name, "main")) {
                ForthValue status = new_value(body, FORTH_I32, token);
                direct_value(status, OP_SXTW, 0, result.id, WIRE_NONE, 0, true, token);
                result = status;
            }
            if (is_slice(type))
                cf_tf_value(WIRE_NONE, TY_VOID, OP_MEM_ST, MEM_I64, 0, result.extent, 0, false, token.line);
            cf_tf_return(result.id);
        } else if (is_slice(type)) {
            emit("*" CF_TFORTH_RESULT_LENGTH " = __tf_n%u;\nreturn __tf_p%u;\n", result.id, result.id);
        } else {
            emit("return __tf_v%u;\n", result.id);
        }
    } else if (body->direct) {
        cf_tf_return(WIRE_NONE);
    } else {
        emit(word ? "return;\n" : "return 0;\n");
    }
    cf_tf_loans_return();
    body->reachable = false;
}

static void emit_if(ForthBody *body, ForthToken token, unsigned depth,
                    ForthValue success, ForthValue failure) {
    bool incoming = body->reachable;
    unsigned incoming_loops = body->loop_depth;
    unsigned otherwise = flow_label(body, token), done = flow_label(body, token);
    if (incoming) {
        ForthValue condition = pop_type(&body->stack, FORTH_BOOL, token);
        flow_branch(body, otherwise, condition, true, token);
    }
    ForthStack entry = body->stack;
    ForthStack return_entry = body->returns;
    if (incoming && success.type != FORTH_VOID)
        push(&body->stack, success, token);
    ForthToken delimiter = emit_sequence(body, depth + 1);
    bool then_reaches_join = body->reachable;
    unsigned then_loops = body->loop_depth;
    ForthStack joined, joined_returns;
    if (then_reaches_join) {
        joined = capture_stack(body, &body->stack, delimiter);
        joined_returns = capture_stack(body, &body->returns, delimiter);
        flow_jump(body, done, delimiter);
    }
    if (incoming) flow_enter(body, otherwise, token);
    body->stack = entry;
    body->returns = return_entry;
    body->loop_depth = incoming_loops;
    body->reachable = incoming;
    if (incoming && failure.type != FORTH_VOID)
        push(&body->stack, failure, token);
    if (is_token(delimiter, "else")) delimiter = emit_sequence(body, depth + 1);
    if (!is_token(delimiter, "then")) cf_die(delimiter.line, "tforth: expected 'then'");
    if (then_reaches_join) {
        if (body->reachable) {
            if (body->loop_depth != then_loops)
                cf_die(delimiter.line, "tforth: counted-loop state differs at 'then'");
            ForthStacks left = {&joined, &joined_returns}, right = {&body->stack, &body->returns};
            check_owner_join(left, right, delimiter, true);
            merge_stack_origins(&joined, &body->stack, delimiter);
            merge_stack_origins(&joined_returns, &body->returns, delimiter);
            loan_assign_stack(&joined, &body->stack, delimiter);
            loan_assign_stack(&joined_returns, &body->returns, delimiter);
            cf_tf_loans_end_copies(delimiter.line);
            flow_assign(body, &joined, &body->stack, delimiter);
            flow_assign(body, &joined_returns, &body->returns, delimiter);
        }
        flow_enter(body, done, delimiter);
        body->stack = joined;
        body->returns = joined_returns;
        body->loop_depth = then_loops;
        body->reachable = true;
    }
}

static void emit_spawn_if(ForthBody *body, ForthToken token, unsigned depth) {
    ForthToken name = next_code_token(&body->lexer);
    ForthToken condition = next_code_token(&body->lexer);
    if (!is_token(condition, "if"))
        cf_die(condition.line, "tforth: spawn-thread requires a worker name followed by IF");
    ForthValue handle = {0}, owner = {0};
    if (body->reachable) {
        const ForthWord *worker = find_word(name);
        if (!worker || !worker->worker)
            cf_die(name.line, "tforth: spawn-thread requires a declared thread worker");
        if (body->word && (body->word->worker || body->word->task))
            cf_die(token.line, "tforth: workers and tasks cannot spawn another worker");
        owner = pop_type(&body->stack, FORTH_OWNED_SLICE, token);
        check_owner_access(body, owner, token, OWNER_EXCLUSIVE);
        handle = new_value(body, FORTH_THREAD, token);
        ForthValue started = new_value(body, FORTH_BOOL, token);
        emit("struct __tf_thread *__tf_v%u = __tf_spawn(__tf_worker_%u, __tf_p%u, __tf_n%u);\n",
             handle.id, (unsigned)(worker - forth_words), owner.id, owner.id);
        emit("_Bool __tf_v%u = __tf_v%u != 0;\n", started.id, handle.id);
        push(&body->stack, started, token);
    }
    emit_if(body, condition, depth, handle, owner);
}

static void emit_resume_if(ForthBody *body, ForthToken token, unsigned depth) {
    ForthToken condition = next_code_token(&body->lexer);
    if (!is_token(condition, "if"))
        cf_die(condition.line, "tforth: task-resume must be followed by IF");
    ForthValue handle = {0}, owner = {0};
    if (body->reachable) {
        if (body->word && (body->word->worker || body->word->task))
            cf_die(token.line, "tforth: workers and tasks cannot resume another task");
        handle = pop_type(&body->stack, FORTH_TASK, token);
        owner = new_value(body, FORTH_OWNED_SLICE, token);
        ForthValue complete = new_value(body, FORTH_BOOL, token);
        declare_value(owner);
        emit("_Bool __tf_v%u = __tf_resume_task(__tf_v%u, &__tf_p%u, &__tf_n%u);\n",
             complete.id, handle.id, owner.id, owner.id);
        push(&body->stack, complete, token);
    }
    emit_if(body, condition, depth, owner, handle);
}

static void emit_begin(ForthBody *body, ForthToken token, unsigned depth) {
    unsigned begin = flow_label(body, token), done = flow_label(body, token);
    unsigned entry_loops = body->loop_depth;
    ForthStack entry, return_entry;
    if (body->reachable) {
        entry = capture_stack(body, &body->stack, token);
        return_entry = capture_stack(body, &body->returns, token);
        body->stack = entry;
        body->returns = return_entry;
        flow_enter(body, begin, token);
    }
    ForthToken delimiter = emit_sequence(body, depth + 1);
    if (is_token(delimiter, "again")) {
        if (body->reachable) emit_back_edge(body, &entry, &return_entry, entry_loops, begin, delimiter);
        body->reachable = false;
        return;
    }
    bool pre_test = is_token(delimiter, "while");
    if (!pre_test && !is_token(delimiter, "until"))
        cf_die(delimiter.line, "tforth: expected 'while', 'until' or 'again'");
    bool reaches_test = body->reachable;
    if (reaches_test) {
        ForthValue condition = pop_type(&body->stack, FORTH_BOOL, delimiter);
        flow_branch(body, done, condition, pre_test, delimiter);
    }
    /* A terminating test can leave aliases of loop inputs. The exit sees
     * those values before any back-edge assignments. */
    ForthStack exit_stack = body->stack;
    ForthStack exit_returns = body->returns;
    unsigned exit_loops = body->loop_depth;
    if (pre_test) {
        delimiter = emit_sequence(body, depth + 1);
        if (!is_token(delimiter, "repeat")) cf_die(delimiter.line, "tforth: expected 'repeat'");
    }
    if (body->reachable) emit_back_edge(body, &entry, &return_entry, entry_loops, begin, delimiter);
    if (reaches_test) flow_enter(body, done, delimiter);
    body->stack = exit_stack;
    body->returns = exit_returns;
    body->loop_depth = exit_loops;
    body->reachable = reaches_test;
}

static void emit_do(ForthBody *body, ForthToken token, unsigned depth, bool conditional) {
    unsigned begin = flow_label(body, token);
    unsigned outer_depth = body->loop_depth;
    ForthDoLoop *lexical_outer = body->do_loop;
    ForthDoLoop loop = {.outer = active_do(body), .exit.label = flow_label(body, token), .depth = outer_depth + 1};
    ForthStack entry, return_entry;
    ForthValue limit;
    if (body->reachable) {
        ForthValue start = pop_type(&body->stack, FORTH_I64, token);
        limit = pop_type(&body->stack, FORTH_I64, token);
        loop.index = copy_value(body, start, token);
        declare_value(loop.index);
        assign(loop.index, start);
        if (conditional) {
            join_stack(body, &loop.exit, token);
            cf_tf_loans_branch(loop.exit.label, token.line);
            emit("if (__tf_v%u == __tf_v%u) goto __tf_l%u;\n", start.id, limit.id, loop.exit.label);
        }
        entry = capture_stack(body, &body->stack, token);
        return_entry = capture_stack(body, &body->returns, token);
        body->stack = entry;
        body->returns = return_entry;
        flow_enter(body, begin, token);
    }
    body->do_loop = &loop;
    body->loop_depth = loop.depth;
    ForthToken delimiter = emit_sequence(body, depth + 1);
    body->do_loop = lexical_outer;
    bool stepped = is_token(delimiter, "+loop");
    if (!stepped && !is_token(delimiter, "loop")) cf_die(delimiter.line, "tforth: expected 'loop' or '+loop'");
    if (body->reachable) {
        if (body->loop_depth != loop.depth)
            cf_die(delimiter.line, "tforth: counted loop removed by UNLOOP before its end");
        /* Counted loop indices advance modulo one i64 cell. */
        unsigned index = loop.index.id;
        unsigned finished = flow_label(body, delimiter);
        if (stepped) {
            ForthValue step = pop_type(&body->stack, FORTH_I64, delimiter);
            ForthValue delta = new_value(body, FORTH_I64, delimiter);
            ForthValue bits = new_value(body, FORTH_I64, delimiter);
            emit("unsigned long long __tf_v%u = (unsigned long long)__tf_v%u - (unsigned long long)__tf_v%u;\n",
                 delta.id, index, limit.id);
            /* In the modular distance from the limit, crossing zero is
             * unsigned carry for a positive step and borrow for a negative one. */
            emit("if (__tf_v%u > 0LL ? (unsigned long long)__tf_v%u > ~__tf_v%u : "
                 "(__tf_v%u < 0LL && 0ULL - (unsigned long long)__tf_v%u > __tf_v%u)) goto __tf_l%u;\n",
                 step.id, step.id, delta.id, step.id, step.id, delta.id, finished);
            emit("unsigned long long __tf_v%u = (unsigned long long)__tf_v%u + (unsigned long long)__tf_v%u;\n",
                 bits.id, index, step.id);
            emit_signed_bits(body, delimiter, bits);
            assign(loop.index, pop(&body->stack, delimiter));
        } else {
            emit("if (__tf_v%u == 9223372036854775807LL) __tf_v%u = -9223372036854775807LL - 1LL;\n"
                 "else __tf_v%u = __tf_v%u + 1LL;\n", index, index, index, index);
            emit("if (__tf_v%u == __tf_v%u) goto __tf_l%u;\n", index, limit.id, finished);
        }
        cf_tf_loans_branch(finished, delimiter.line);
        emit_back_edge(body, &entry, &return_entry, loop.depth, begin, delimiter);
        flow_enter(body, finished, delimiter);
        body->loop_depth = outer_depth;
        join_stack(body, &loop.exit, delimiter);
    }
    finish_join(body, &loop.exit, delimiter);
    if (!body->reachable) body->loop_depth = outer_depth;
}

static void emit_leave(ForthBody *body, ForthToken token) {
    ForthDoLoop *loop = enclosing_do(body, token);
    body->loop_depth = loop->depth - 1;
    join_stack(body, &loop->exit, token);
    flow_jump(body, loop->exit.label, token);
    body->reachable = false;
}

static void emit_case(ForthBody *body, ForthToken token, unsigned depth) {
    ForthType type = FORTH_VOID;
    if (body->reachable) {
        type = peek(&body->stack, 0, token).type;
        if (type != FORTH_I64 && type != FORTH_I32 && type != FORTH_BOOL)
            cf_die(token.line, "tforth: 'case' expects i64, i32 or bool");
    }
    ForthJoin join = {.label = flow_label(body, token)};
    ForthToken delimiter = emit_sequence(body, depth + 1);
    while (is_token(delimiter, "of")) {
        bool unmatched_reachable = body->reachable;
        unsigned unmatched_loops = body->loop_depth;
        unsigned next = flow_label(body, delimiter);
        ForthStack unmatched, unmatched_returns;
        if (unmatched_reachable) {
            ForthValue match = pop_type(&body->stack, type, delimiter);
            unmatched = body->stack;
            unmatched_returns = body->returns;
            ForthValue selector = pop_type(&body->stack, type, delimiter);
            cf_tf_loans_branch(next, delimiter.line);
            emit("if (__tf_v%u != __tf_v%u) goto __tf_l%u;\n", selector.id, match.id, next);
        }
        delimiter = emit_sequence(body, depth + 1);
        if (!is_token(delimiter, "endof")) cf_die(delimiter.line, "tforth: expected 'endof'");
        if (body->reachable) {
            join_stack(body, &join, delimiter);
            flow_jump(body, join.label, delimiter);
        }
        if (unmatched_reachable) {
            flow_enter(body, next, delimiter);
            body->stack = unmatched;
            body->returns = unmatched_returns;
            body->loop_depth = unmatched_loops;
        }
        body->reachable = unmatched_reachable;
        delimiter = emit_sequence(body, depth + 1);
    }
    if (!is_token(delimiter, "endcase")) cf_die(delimiter.line, "tforth: expected 'endcase'");
    if (body->reachable) (void)pop_type(&body->stack, type, delimiter);
    if (join.reached) {
        if (body->reachable) join_stack(body, &join, delimiter);
        finish_join(body, &join, delimiter);
    }
}

static bool at_script_declaration(const ForthBody *body, ForthToken token) {
    return !body->word && body->next_declaration < forth_word_count &&
           token.text.ptr == forth_words[body->next_declaration].declaration_start;
}

static ForthToken emit_sequence(ForthBody *body, unsigned depth) {
    for (;;) {
        ForthToken token = next_code_token(&body->lexer);
        if (!token.text.len || is_token(token, ";") || is_token(token, "else") ||
            is_token(token, "then") || is_token(token, "while") || is_token(token, "repeat") ||
            is_token(token, "until") || is_token(token, "again") || is_token(token, "loop") ||
            is_token(token, "+loop") ||
            is_token(token, "of") || is_token(token, "endof") || is_token(token, "endcase") ||
            at_script_declaration(body, token))
            return token;
        bool branch = is_token(token, "if"), begin = is_token(token, "begin");
        bool spawn = is_token(token, "spawn-thread"), resume = is_token(token, "task-resume");
        bool do_loop = is_token(token, "do"), conditional_do = is_token(token, "?do");
        if (branch || begin || spawn || resume || do_loop || conditional_do || is_token(token, "case")) {
            if (body->word && body->word->task && (do_loop || conditional_do || is_token(token, "case")))
                cf_die(token.line, "tforth: task words support IF and BEGIN control flow");
            if (body->direct && !branch && !begin) direct_unsupported(token);
            if (depth == FORTH_MAX_NESTING)
                cf_die(token.line, "tforth: control-flow nesting limit exceeded");
            if (branch) emit_if(body, token, depth, (ForthValue){0}, (ForthValue){0});
            else if (spawn) emit_spawn_if(body, token, depth);
            else if (resume) emit_resume_if(body, token, depth);
            else if (begin) emit_begin(body, token, depth);
            else if (do_loop || conditional_do) emit_do(body, token, depth, conditional_do);
            else emit_case(body, token, depth);
        } else if (body->reachable) {
            if (is_token(token, "exit")) emit_return(body, token);
            else if (is_token(token, "leave")) emit_leave(body, token);
            else if (is_token(token, "unloop")) {
                (void)enclosing_do(body, token);
                body->loop_depth--;
            }
            else emit_atom(body, token);
        } else if (is_char_word(token)) {
            (void)next_token(&body->lexer);
        }
    }
}

static void emit_parameter_guards(const ForthWord *word) {
    for (unsigned i = 0; i < word->input_count; i++) {
        ForthType type = word->inputs[i];
        if (type == FORTH_CSTR) {
            require_hosted(word->name);
            emit("if (!__tf_v%u) abort();\n", i);
        } else if (has_extent(type)) {
            require_hosted(word->name);
            if (is_slice(type)) emit_slice_length_guard(i);
            else emit("if (__tf_n%u < 0) abort();\n", i);
            emit("unsigned long long __tf_start%u = (unsigned long long)__tf_p%u;\n", i, i);
            emit("unsigned long long __tf_bytes%u = (unsigned long long)__tf_n%u%s;\n",
                 i, i, is_slice(type) ? " * sizeof(long long)" : "");
            if (is_slice(type)) emit("if (__tf_start%u & (_Alignof(long long) - 1U)) abort();\n", i);
            emit("if ((!__tf_start%u && __tf_bytes%u) || __tf_bytes%u > (~0ULL - __tf_start%u)) abort();\n",
                 i, i, i, i);
            emit("unsigned long long __tf_end%u = __tf_start%u + __tf_bytes%u;\n", i, i, i);
            if (type == FORTH_STR) emit_utf8_guard(i, i, true);
        }
    }
    /* Shared views can overlap. If either argument owns its buffer, the
     * described ranges must be disjoint and nonnull base addresses distinct. */
    for (unsigned i = 0; i < word->input_count; i++) {
        if (!has_extent(word->inputs[i])) continue;
        for (unsigned j = i + 1; j < word->input_count; j++) {
            if (!has_extent(word->inputs[j]) ||
                (!is_owner(word->inputs[i]) && !is_owner(word->inputs[j]))) continue;
            emit("if (__tf_start%u && __tf_start%u && (__tf_start%u == __tf_start%u ||"
                 " (__tf_bytes%u && __tf_bytes%u && __tf_start%u < __tf_end%u && __tf_start%u < __tf_end%u)))"
                 " abort();\n", i, j, i, j, i, j, i, j, j, i);
        }
    }
}

static void emit_word(const ForthWord *word, bool direct) {
    g_cf.diagnostic_file = word->body.source->diagnostic;
    cf_tf_loans_start();
    forth_origin_count = 0;
    ForthBody body = {
        .lexer = word->body, .word = word, .next_value = direct ? 0 : word->input_count,
        .reachable = true, .direct = direct, .frame_slots = 1,
    };
    if (is_slice(word->result)) {
        require_hosted(word->name);
        body.locals++;
        if (direct) body.next_value++;
    }
    for (unsigned i = 0; i < word->input_count; i++) {
        ForthType type = word->inputs[i];
        ForthValue input;
        if (direct) {
            input = new_value(&body, type, word->name);
        } else {
            input = (ForthValue){.type = type, .id = i, .owner = is_owner(type) ? i + 1 : 0};
            body.locals += has_extent(type) ? 5 : 1; /* A bounded address also needs three guard locals. */
        }
        if (word->result == FORTH_SLICE && i == word->result_source) {
            /* Distinguish the declared input from all other inputs and allocations. */
            body.result_origin = input.owner = input.id + 1;
        }
        push(&body.stack, input, word->name);
    }
    if (direct) {
        cf_tf_start(&g_cf.cores[word->core]);
    } else if (word->task) {
        emit("static void __tf_step_task_%u(struct __tf_task *__tf_frame) {\n"
             "struct __tf_task_slot *__tf_slots = __tf_task_slots(__tf_frame);\n"
             "goto __tf_dispatch;\n__tf_entry:;\n"
             "long long *__tf_p0 = __tf_slots[0].data;\nlong long __tf_n0 = __tf_slots[0].value;\n",
             (unsigned)(word - forth_words));
    } else {
        signature(word);
        emit(" {\n");
        emit_parameter_guards(word);
    }
    bind_locals(&body);
    ForthToken end = emit_sequence(&body, 0);
    if (!is_token(end, ";"))
        cf_die(end.line, "tforth: unexpected '%.*s'", CF_STR_FMT(end.text));
    if (body.reachable) emit_return(&body, end);
    cf_tf_loans_verify();
    if (direct) cf_tf_lower();
    else if (word->task) {
        unsigned index = (unsigned)(word - forth_words);
        emit("__tf_dispatch:;\nswitch (__tf_frame->state) {\ncase 1: goto __tf_entry;\n");
        for (unsigned i = 0; i < body.resume_count; i++)
            emit("case %u: goto __tf_l%u;\n", i + 2, body.resume_labels[i]);
        emit("default: abort();\n}\n}\n"
             "static struct __tf_task *__tf_start_task_%u(long long *data, long long length) {\n"
             "return __tf_new_task(__tf_step_task_%u, %u, data, length);\n}\n",
             index, index, body.frame_slots);
    } else emit("}\n");
}

static void emit_script(ForthLexer lexer) {
    cf_tf_loans_start();
    forth_origin_count = 0;
    ForthBody body = {.lexer = lexer, .reachable = true};
    emit("int main(void) {\n");
    ForthToken end;
    for (;;) {
        end = emit_sequence(&body, 0);
        if (at_script_declaration(&body, end)) {
            const ForthWord *word = &forth_words[body.next_declaration++];
            body.lexer = word->after_declaration;
            if (body.reachable && word->kind == FORTH_RADIX_DIRECTIVE) {
                forth_base_used = true;
                emit("__tf_base = %uLL;\n", body.lexer.radix);
            }
        } else if (end.text.len || !resume_source(&body.lexer)) {
            break;
        }
    }
    if (end.text.len)
        cf_die(end.line, "tforth: unexpected '%.*s' in top-level code", CF_STR_FMT(end.text));
    if (body.reachable) emit_return(&body, end);
    cf_tf_loans_verify();
    emit("}\n");
}

static void emit_string_helpers(void) {
    if (forth_byte_compare_used) {
        emit("static int __tf_byte_compare(const char *a, const char *b, long long len) {\n"
             "for (long long i = 0; i < len; ++i) {\n"
             "unsigned int left = (unsigned char)a[i], right = (unsigned char)b[i];\n"
             "if (left != right) return left < right ? -1 : 1;\n"
             "}\nreturn 0;\n}\n");
    }
    if (forth_byte_copy_used) {
        emit("static void __tf_byte_copy(char *dest, const char *src, long long len) {\n"
             "for (long long i = 0; i < len; ++i) dest[i] = src[i];\n"
             "}\n");
    }
    if (forth_utf8_used) {
        emit("static _Bool __tf_valid_utf8(const char *text, long long len) {\n"
             "long long pos = 0;\n"
             "while (pos < len) {\n"
             "unsigned int lead = (unsigned char)text[pos++];\n"
             "if (lead < 128U) continue;\n"
             "unsigned int left, code, minimum;\n"
             "if (lead >= 194U && lead <= 223U) { left = 1U; code = lead & 31U; minimum = 128U; }\n"
             "else if (lead >= 224U && lead <= 239U) { left = 2U; code = lead & 15U; minimum = 2048U; }\n"
             "else if (lead >= 240U && lead <= 244U) { left = 3U; code = lead & 7U; minimum = 65536U; }\n"
             "else return 0;\n"
             "if (left > (unsigned long long)(len - pos)) return 0;\n"
             "for (unsigned int i = 0; i < left; ++i) {\n"
             "unsigned int byte = (unsigned char)text[pos++];\n"
             "if ((byte & 192U) != 128U) return 0;\n"
             "code = (code << 6) | (byte & 63U);\n"
             "}\n"
             "if (code < minimum || code > 1114111U || (code >= 55296U && code <= 57343U)) return 0;\n"
             "}\nreturn 1;\n}\n");
    }
}

static void emit_io_helpers(void) {
    if (forth_input_used) {
        emit("extern int getchar(void);\n"
             "static int __tf_getchar(void) { return getchar(); }\n");
    }
    if (!forth_file_used && !forth_file_management_used) return;
    emit("static char *__tf_file_path(const char *p, long long n) {\n"
         "if (!n || n == 9223372036854775807LL) return 0;\n"
         "char *path = calloc((size_t)n + 1U, 1);\nif (!path) return 0;\n"
         "for (long long i = 0; i < n; ++i) {\n"
         "if (!p[i]) { free(path); return 0; }\npath[i] = p[i];\n}\n"
         "return path;\n}\n");
    if (forth_file_management_used) {
        emit("extern int access(const char *, int);\n"
             "extern int unlink(const char *);\nextern int rename(const char *, const char *);\n"
             "static long long __tf_path_status(const char *p, long long n) {\n"
             "char *path = __tf_file_path(p, n);\nif (!path) return -1LL;\n"
             "int status = access(path, %d);\nfree(path);\nreturn status ? -1LL : 0LL;\n}\n"
             "static long long __tf_delete(const char *p, long long n) {\n"
             "char *path = __tf_file_path(p, n);\nif (!path) return -1LL;\n"
             "int status = unlink(path);\nfree(path);\nreturn status ? -1LL : 0LL;\n}\n"
             "static long long __tf_rename(const char *p, long long n, const char *q, long long m) {\n"
             "char *from = __tf_file_path(p, n);\nif (!from) return -1LL;\n"
             "char *to = __tf_file_path(q, m);\nint status = to ? rename(from, to) : -1;\n"
             "free(to);\nfree(from);\nreturn status ? -1LL : 0LL;\n}\n", F_OK);
    }
    if (!forth_file_used) return;
    emit("extern void *fopen(const char *, const char *);\n"
         "extern int fclose(void *);\nextern int fflush(void *);\n"
         "extern int ferror(void *);\nextern int fgetc(void *);\n"
         "extern int ungetc(int, void *);\nextern int fputc(int, void *);\n"
         "extern int open(const char *, int, ...);\nextern int close(int);\n"
         "extern void *fdopen(int, const char *);\n"
         "extern int fseek(void *, long, int);\n"
         "extern long ftell(void *);\n"
         "extern size_t fread(void *, size_t, size_t, void *);\n"
         "extern size_t fwrite(const void *, size_t, size_t, void *);\n"
         "static int __tf_fclose(void *f) { return fclose(f); }\n"
         "static int __tf_fflush(void *f) { return fflush(f); }\n"
         "static int __tf_ferror(void *f) { return ferror(f); }\n"
         "static long long __tf_ftell(void *f) { return (long long)ftell(f); }\n"
         "static int __tf_fseek(void *f, long long p, int whence) { return fseek(f, (long)p, whence); }\n"
         "static long long __tf_fsize(void *f) {\n"
         "long current = ftell(f);\nif (current < 0 || fseek(f, 0, 2)) return -1LL;\n"
         "long size = ftell(f);\nif (fseek(f, current, 0)) return -1LL;\nreturn (long long)size;\n}\n"
         "static size_t __tf_fread(void *p, size_t s, size_t n, void *f) { return fread(p, s, n, f); }\n");
    emit("static void *__tf_open(const char *p, long long n, int mode, int create) {\n"
         "if (create && !mode) return 0;\n"
         "char *path = __tf_file_path(p, n);\nif (!path) return 0;\n"
         "const char *access = mode == 0 ? \"rb\" : mode == 1 ? \"wb\" : \"w+b\";\n"
         "void *file;\n"
         "if (!create && mode == 1) {\n"
         "int fd = open(path, %d);\nfile = fd >= 0 ? fdopen(fd, \"wb\") : 0;\n"
         "if (fd >= 0 && !file) (void)close(fd);\n"
         "} else {\n"
         "if (!create && mode == 2) access = \"r+b\";\nfile = fopen(path, access);\n"
         "}\nfree(path);\nreturn file;\n}\n", O_WRONLY);
    emit("static long long __tf_write(void *file, const char *p, long long n, int line) {\n"
         "if (n && fwrite(p, 1, (size_t)n, file) != (size_t)n) return -1LL;\n"
         "if (line && fputc(10, file) < 0) return -1LL;\nreturn 0LL;\n}\n"
         "static long long __tf_read_line(void *file, unsigned char *p, long long max, long long *n, _Bool *flag) {\n"
         "long long i = 0;\nint ch = fgetc(file);\n*flag = ch >= 0;\n"
         "while (ch >= 0 && ch != 10 && i < max) {\n"
         "p[i++] = (unsigned char)ch;\nch = fgetc(file);\n}\n*n = i;\n"
         "if (ch >= 0 && ch != 10 && ungetc(ch, file) < 0) return -1LL;\n"
         "return ferror(file) ? -1LL : 0LL;\n}\n");
    if (forth_file_management_used) {
        emit("extern int fileno(void *);\nextern int ftruncate(int, long long);\n"
             "static long long __tf_resize(void *file, long long size) {\n"
             "long pos = ftell(file);\nif (pos < 0 || fflush(file)) return -1LL;\n"
             "int fd = fileno(file);\nif (fd < 0 || ftruncate(fd, size)) return -1LL;\n"
             "return fseek(file, pos, 0) ? -1LL : 0LL;\n}\n");
    }
}

static void emit_format_helpers(void) {
    if (forth_base_used) emit("static long long __tf_base = 10;\n");
    if (forth_print_used) {
        emit("static void __tf_print_number(long long value, int as_unsigned) {\n"
             "if (__tf_base == 10LL) {\n"
             "if (as_unsigned) printf(\"%%llu\\n\", (unsigned long long)value);\n"
             "else printf(\"%%lld\\n\", value);\nreturn;\n}\n"
             "char text[65];\nint pos = 64;\ntext[pos] = 0;\n"
             "unsigned long long magnitude = (unsigned long long)value;\n"
             "_Bool negative = !as_unsigned && value < 0LL;\n"
             "if (negative) magnitude = 0ULL - magnitude;\n"
             "do { text[--pos] = \"%s\"[magnitude %% (unsigned long long)__tf_base];\n"
             "magnitude /= (unsigned long long)__tf_base;\n} while (magnitude);\n"
             "if (negative) text[--pos] = '-';\nprintf(\"%%s\\n\", text + pos);\n}\n", format_digits);
    }
    if (forth_picture_used) {
        emit("static unsigned char __tf_picture[128];\nstatic long long __tf_picture_at = 128;\n"
             "static void __tf_hold(unsigned char ch) {\n"
             "if (!__tf_picture_at) abort();\n__tf_picture[--__tf_picture_at] = ch;\n}\n");
    }
}

static void emit_thread_runtime(void) {
    emit("#include <pthread.h>\n"
         "struct __tf_thread { pthread_t id; long long *data; long long length; };\n"
         "static struct __tf_thread *__tf_spawn(void *(*entry)(void *), long long *data, long long length) {\n"
         "struct __tf_thread *thread = calloc(1, sizeof(struct __tf_thread));\n"
         "if (!thread) return 0;\n"
         "thread->data = data; thread->length = length;\n"
         "if (pthread_create(&thread->id, 0, entry, thread)) { free(thread); return 0; }\n"
         "return thread;\n}\n"
         "static long long *__tf_join(struct __tf_thread *thread, long long *length) {\n"
         "if (pthread_join(thread->id, 0)) abort();\n"
         "long long *data = thread->data; *length = thread->length; free(thread);\n"
         "return data;\n}\n");
    for (unsigned i = 0; i < forth_word_count; i++) {
        const ForthWord *word = &forth_words[i];
        if (!word->worker) continue;
        emit("static void *__tf_worker_%u(void *arg) {\n"
             "struct __tf_thread *thread = arg;\n"
             "thread->data = %.*s(&thread->length, thread->data, thread->length);\n"
             "return 0;\n}\n", i, CF_STR_FMT(word->name.text));
    }
}

static void emit_task_runtime(void) {
    emit("struct __tf_task { void (*step)(struct __tf_task *); unsigned state, count; };\n"
         "struct __tf_task_slot { long long *data; long long value; };\n"
         "static struct __tf_task_slot *__tf_task_slots(struct __tf_task *task) {\n"
         "return (struct __tf_task_slot *)(task + 1);\n}\n"
         "static struct __tf_task *__tf_new_task(void (*step)(struct __tf_task *), unsigned slots, "
         "long long *data, long long length) {\n"
         "struct __tf_task *task = calloc(1, sizeof(struct __tf_task) + slots * sizeof(struct __tf_task_slot));\n"
         "if (!task) abort();\ntask->step = step; task->state = 1; task->count = 1;\n"
         "struct __tf_task_slot *values = __tf_task_slots(task);\n"
         "values[0].data = data; values[0].value = length; return task;\n}\n"
         "static _Bool __tf_resume_task(struct __tf_task *task, long long **data, long long *length) {\n"
         "task->step(task); if (task->state) return 0;\n"
         "struct __tf_task_slot *values = __tf_task_slots(task);\n"
         "*data = values[0].data; *length = values[0].value; free(task); return 1;\n}\n"
         "static void __tf_cancel_task(struct __tf_task *task) {\n"
         "struct __tf_task_slot *values = __tf_task_slots(task);\n"
         "for (unsigned i = task->count; i; i--) free(values[i - 1].data);\nfree(task);\n}\n");
    for (unsigned i = 0; i < forth_word_count; i++)
        if (forth_words[i].task)
            emit("static struct __tf_task *__tf_start_task_%u(long long *, long long);\n", i);
}

static void emit_direct_words(void) {
    cf_reset_ir();
    g_cf.str_used = 0;
    for (unsigned i = 0; i < forth_word_count; i++) {
        ForthWord *word = &forth_words[i];
        if (word->kind == FORTH_RADIX_DIRECTIVE || word->kind == FORTH_SOURCE_DIRECTIVE) continue;
        g_cf.diagnostic_file = word->body.source->diagnostic;
        if (word->kind == FORTH_CONSTANT) {
            if (word->result > FORTH_BOOL) direct_unsupported(word->name);
            continue;
        }
        bool slice_result = is_slice(word->result);
        if (word->kind != FORTH_DEFINITION || (word->result > FORTH_BOOL && !slice_result)) direct_unsupported(word->name);
        word->core = g_cf.core_count++;
        IPCore *core = &g_cf.cores[word->core];
        cf_reset_core(core);
        cf_str_terminate(core->name, word->name.text);
        core->is_defined = true;
        core->is_static = core->private_abi = slice_result;
        bool main = is_token(word->name, "main");
        if (main) g_cf.main_core_id = word->core;
        core->ret_type = (CType){.base = slice_result ? TY_I64 : main ? TY_I32 : scalar_type(word->result), .ptr_depth = slice_result};
        CType params[1 + 2 * FORTH_MAX_INPUTS];
        if (slice_result) params[core->num_params++] = (CType){.base = TY_I64, .ptr_depth = 1};
        for (unsigned param = 0; param < word->input_count; param++) {
            ForthType type = word->inputs[param];
            if (type == FORTH_SLICE || (word->result == FORTH_OWNED_SLICE && type == FORTH_OWNED_SLICE)) {
                require_hosted(word->name);
                params[core->num_params++] = (CType){.base = TY_I64, .ptr_depth = 1};
                params[core->num_params++] = (CType){.base = TY_I64};
            } else {
                if (type > FORTH_BOOL) direct_unsupported(word->name);
                params[core->num_params++] = (CType){.base = scalar_type(type)};
            }
        }
        core->param_offset = cf_reserve_param_types(core->num_params);
        if (core->num_params)
            memcpy(g_cf.param_types + core->param_offset, params, core->num_params * sizeof(*params));
    }
    if (!g_cf.core_count) cf_die(0, "tforth: direct compilation needs a scalar word definition");
    for (unsigned i = 0; i < forth_word_count; i++) {
        if (forth_words[i].kind == FORTH_DEFINITION) emit_word(&forth_words[i], true);
    }
}

static bool direct_object_batch(void *context) {
    bool *pending = context;
    bool ready = *pending;
    *pending = false;
    return ready;
}

void typed_forth_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    const char *previous_file = g_cf.diagnostic_file;
    release_sources();
    if (path) g_cf.diagnostic_file = path;
    forth_length = 0;
    forth_word_count = 0;
    forth_utf8_used = forth_byte_compare_used = forth_byte_copy_used = false;
    forth_input_used = forth_file_used = forth_file_management_used = false;
    forth_base_used = forth_picture_used = forth_print_used = forth_threads_used = forth_tasks_used = false;
    char canonical[PATH_MAX];
    ForthSource *root = save_source(source, path && realpath(path, canonical) ? canonical : path,
                                    (ForthLexer){0}, 0);
    root->diagnostic = path ? path : previous_file;
    ForthLexer lexer = {.cursor = root->text, .line = 1, .radix = 10, .source = root};
    bool has_script = read_words(lexer);
    if (forth_threads_used && (g_cf.target_arch != ARCH_ARM64 || g_cf.target_os == CF_OS_WINDOWS ||
                               (g_cf.cli_flags & (CLI_TFORTH_DIRECT | CLI_BARE_METAL | CLI_VERILOG))))
        cf_die(0, "tforth: checked threads require hosted ARM64 with generated C lowering");
    if (forth_tasks_used && (g_cf.cli_flags & (CLI_TFORTH_DIRECT | CLI_BARE_METAL | CLI_VERILOG)))
        cf_die(0, "tforth: tasks require hosted targets with generated C lowering");
    if (g_cf.cli_flags & CLI_TFORTH_DIRECT) {
        if (!cf_target_checks_overflow() || (g_cf.cli_flags & CLI_BARE_METAL))
            cf_die(0, "tforth: --tforth-direct requires a hosted native or WebAssembly target");
        if (has_script) cf_die(0, "tforth: --tforth-direct requires explicit word definitions");
        int64_t parsed = cf_now_ns();
        emit_direct_words();
        g_cf.diagnostic_file = previous_file;
        release_sources();
        int64_t lowered = cf_now_ns();
        if (cf_batches_object_ir()) {
            cf_function_gc_prepare(false);
            bool pending = true;
            if (!cf_function_gc_discovering()) cf_codegen_object_batches(start, parsed, lowered, direct_object_batch, &pending);
        } else {
            cf_codegen(start, parsed, lowered);
        }
        return;
    }
    emit("#include <stddef.h>\n"
         "extern void abort(void);\nextern void *calloc(size_t, size_t);\nextern void free(void *);\n"
         "extern int printf(const char *, ...);\n"
         "static _Bool __tf_valid_utf8(const char *, long long);\n"
         "static int __tf_byte_compare(const char *, const char *, long long);\n"
         "static void __tf_byte_copy(char *, const char *, long long);\n"
         "static int __tf_getchar(void);\n"
         "static void *__tf_open(const char *, long long, int, int);\n"
         "static int __tf_fclose(void *);\nstatic int __tf_fflush(void *);\nstatic int __tf_ferror(void *);\n"
         "static long long __tf_ftell(void *);\n"
         "static long long __tf_fsize(void *);\n"
         "static long long __tf_resize(void *, long long);\n"
         "static long long __tf_path_status(const char *, long long);\n"
         "static long long __tf_delete(const char *, long long);\n"
         "static long long __tf_rename(const char *, long long, const char *, long long);\n"
         "static int __tf_fseek(void *, long long, int);\n"
         "static size_t __tf_fread(void *, size_t, size_t, void *);\n"
         "static long long __tf_write(void *, const char *, long long, int);\n"
         "static long long __tf_read_line(void *, unsigned char *, long long, long long *, _Bool *);\n"
         "static long long __tf_base, __tf_picture_at;\nstatic unsigned char __tf_picture[128];\n"
         "static void __tf_print_number(long long, int);\nstatic void __tf_hold(unsigned char);\n");
    if (forth_tasks_used) emit_task_runtime();
    for (unsigned i = 0; i < forth_word_count; i++) {
        const ForthWord *word = &forth_words[i];
        if (word->task) continue;
        if (word->kind == FORTH_VARIABLE || word->kind == FORTH_PAIR_VARIABLE) {
            emit("static %s __tf_storage%u%s;\n", value_ctype(word->result), i,
                 word->kind == FORTH_PAIR_VARIABLE ? "[2]" : "");
        } else if (word->kind == FORTH_DEFINITION || word->kind == FORTH_EXTERNAL) {
            if (word->kind == FORTH_EXTERNAL) emit("extern ");
            signature(word);
            emit(";\n");
        }
    }
    if (forth_threads_used) emit_thread_runtime();
    for (unsigned i = 0; i < forth_word_count; i++) {
        if (forth_words[i].kind == FORTH_DEFINITION) emit_word(&forth_words[i], false);
    }
    if (has_script) emit_script(lexer);
    emit_string_helpers();
    emit_io_helpers();
    emit_format_helpers();
    g_cf.diagnostic_file = previous_file;
    release_sources();
    cf_compile_generated_c(forth_output, cf_target_checks_overflow());
}
