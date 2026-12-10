#include "frontend/frontend.h"
#include "cfabric_ir.h"

#include <ctype.h>

typedef struct {
    const char *next;
    int line;
} VParser;

static void v_skip_trivia(VParser *p) {
    for (;;) {
        const char *s = p->next;
        if (isspace((unsigned char)*s)) {
            p->line += *s == '\n' || (*s == '\r' && s[1] != '\n');
            p->next++;
        } else if (s[0] == '/' && s[1] == '/') {
            do { s++; } while (*s && *s != '\n' && *s != '\r');
            p->next = s;
        } else if (s[0] == '/' && s[1] == '*') {
            int start_line = p->line;
            size_t depth = 1;
            s += 2;
            while (depth) {
                if (!*s) cf_die(start_line, "V: unterminated block comment");
                if (s[0] == '/' && s[1] == '*') {
                    depth++;
                    s += 2;
                } else if (s[0] == '*' && s[1] == '/') {
                    depth--;
                    s += 2;
                } else {
                    p->line += *s == '\n' || (*s == '\r' && s[1] != '\n');
                    s++;
                }
            }
            p->next = s;
        } else {
            return;
        }
    }
}

static bool v_take_word(VParser *p, const char *word) {
    v_skip_trivia(p);
    size_t length = strlen(word);
    if (strncmp(p->next, word, length) != 0) return false;
    unsigned char next = (unsigned char)p->next[length];
    if (isalnum(next) || next == '_') return false;
    p->next += length;
    return true;
}

static void v_expect_word(VParser *p, const char *word) {
    if (!v_take_word(p, word)) cf_die(p->line, "V: expected '%s'", word);
}

static bool v_take(VParser *p, char token) {
    v_skip_trivia(p);
    if (*p->next != token) return false;
    p->next++;
    return true;
}

static void v_expect(VParser *p, char token) {
    if (!v_take(p, token)) cf_die(p->line, "V: expected '%c'", token);
}

static uint32_t v_string_literal(VParser *p) {
    v_skip_trivia(p);
    char quote = *p->next;
    if (quote != '\'' && quote != '"')
        cf_die(p->line, "V: println expects a string literal");
    const char *start = ++p->next;
    const char *end = start;
    while (*end != quote) {
        if (*end == '\\' && end[1]) end++;
        if (!*end || *end == '\n' || *end == '\r')
            cf_die(p->line, "V: expected a single-line string literal");
        end++;
    }
    p->next = end + 1;

    /* Reserve space for the literal and its terminating NUL. */
    uint32_t offset = cf_reserve_literal((size_t)(end - start) + 1);
    char *out = g_cf.str_pool + offset;
    for (const char *s = start; s < end; s++) {
        char ch = *s;
        if (ch == '$' && (isalpha((unsigned char)s[1]) || s[1] == '_' || s[1] == '{'))
            cf_die(p->line, "V: string interpolation is unsupported");
        if (ch == '\\') {
            switch (ch = *++s) {
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case '\\': case '\'': case '"': case '$': break;
            default: cf_die(p->line, "V: unsupported string escape \\%c", ch);
            }
        }
        *out++ = ch;
    }
    *out = '\0';
    g_cf.str_used = (uint32_t)(out - g_cf.str_pool) + 1;
    return offset;
}

static void v_emit_println(uint32_t offset, int line) {
    /* Leave room for the implicit return after the final statement. */
    if (g_cf.node_count > MAX_NODES - 5u) cf_die(line, "V: netlist node limit exceeded");
    CType pointer = {.base = TY_I8, .ptr_depth = 1};
    if (!g_cf.extern_count) {
        uint32_t param = cf_reserve_param_types(1);
        g_cf.param_types[param] = pointer;
        g_cf.externs[g_cf.extern_count++] = (ExternFn){
            .name = "puts", .ret_type = {.base = TY_I32}, .num_params = 1, .param_offset = param,
        };
    }
    uint16_t address = cf_ir_append(OP_STR_ADDR, FLAG_PURE, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
    uint16_t arg = cf_ir_append(OP_ARG, 0, 0, address, WIRE_NONE, WIRE_NONE, (int32_t)cf_type_size(pointer));
    g_cf.nodes[arg].next = UINT16_MAX;
    cf_ir_append(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
}

void v_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)))
        cf_die(0, "V: the frontend requires a hosted ARM64 or x86-64 target");

    VParser p = {.next = source, .line = 1};
    if (v_take_word(&p, "module")) v_expect_word(&p, "main");
    v_expect_word(&p, "fn");
    v_expect_word(&p, "main");
    v_expect(&p, '(');
    v_expect(&p, ')');
    v_expect(&p, '{');
    int64_t parsed = cf_now_ns();

    IPCore *main = &g_cf.cores[0];
    cf_reset_core(main);
    strcpy(main->name, "main");
    main->ret_type = (CType){.base = TY_I32};
    main->is_defined = true;
    g_cf.main_core_id = 0;
    g_cf.core_count = 1;

    while (!v_take(&p, '}')) {
        v_expect_word(&p, "println");
        int line = p.line;
        v_expect(&p, '(');
        uint32_t literal = v_string_literal(&p);
        v_expect(&p, ')');
        v_emit_println(literal, line);
        v_take(&p, ';');
    }
    v_skip_trivia(&p);
    if (*p.next) cf_die(p.line, "V: expected end of source after main");

    main->has_calls = g_cf.extern_count != 0;
    uint16_t status = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    cf_ir_append(OP_RET, 0, 0, status, WIRE_NONE, WIRE_NONE, 0);
    main->end_node = g_cf.node_count;
    cf_codegen(start, parsed, cf_now_ns());
    g_cf.diagnostic_file = NULL;
}
