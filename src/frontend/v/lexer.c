#include "lexer.h"
#include "cfabric_ir.h"

#include <ctype.h>

static void v_skip_trivia(VLexer *p) {
    for (;;) {
        const char *s = p->next;
        if (isspace((unsigned char)*s)) {
            p->token.line += *s == '\n' || (*s == '\r' && s[1] != '\n');
            p->next++;
        } else if (s[0] == '/' && s[1] == '/') {
            do { s++; } while (*s && *s != '\n' && *s != '\r');
            p->next = s;
        } else if (s[0] == '/' && s[1] == '*') {
            int start_line = p->token.line;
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
                    p->token.line += *s == '\n' || (*s == '\r' && s[1] != '\n');
                    s++;
                }
            }
            p->next = s;
        } else {
            return;
        }
    }
}

static bool v_name_char(unsigned char ch) { return isalnum(ch) || ch == '_'; }

static const char *scan_number(const char *s, int *kind) {
    *kind = V_INTEGER;
    if (*s == '0' && s[1] && strchr("xXoObB", s[1])) {
        s += 2;
    } else {
        while (isdigit((unsigned char)*s) || *s == '_') s++;
        if (s[0] == '.' && s[1] != '.') {
            *kind = V_FLOAT;
            s++;
            while (isdigit((unsigned char)*s) || *s == '_') s++;
        }
        if (*s == 'e' || *s == 'E') {
            *kind = V_FLOAT;
            s++;
            if (*s == '+' || *s == '-') s++;
        }
    }
    while (v_name_char((unsigned char)*s)) s++;
    return s;
}

void v_advance(VLexer *lex) {
    static const struct { const char *text; int kind; } words[] = {
        {"module", V_MODULE}, {"import", V_IMPORT}, {"pub", V_PUB}, {"fn", V_FN},
        {"struct", V_STRUCT}, {"mut", V_MUT},
        {"if", V_IF}, {"else", V_ELSE}, {"match", V_MATCH}, {"for", V_FOR}, {"in", V_IN},
        {"return", V_RETURN}, {"break", V_BREAK}, {"continue", V_CONTINUE}, {"defer", V_DEFER},
        {"unsafe", V_UNSAFE}, {"goto", V_GOTO}, {"assert", V_ASSERT}, {"true", V_TRUE}, {"false", V_FALSE},
    };
    static const struct { const char *text; int kind; } operators[] = {
        {">>>=", V_USHR_ASSIGN}, {">>>", V_USHR}, {">>=", V_SHR_ASSIGN}, {"<<=", V_SHL_ASSIGN},
        {"...", V_INCLUSIVE}, {"..", V_RANGE}, {":=", V_DECLARE}, {"==", V_EQ}, {"!=", V_NE},
        {"<=", V_LE}, {">=", V_GE}, {"&&", V_AND}, {"||", V_OR}, {"++", V_INC}, {"--", V_DEC},
        {"<<", V_SHL}, {">>", V_SHR}, {"+=", V_ADD_ASSIGN}, {"-=", V_SUB_ASSIGN}, {"*=", V_MUL_ASSIGN},
        {"/=", V_DIV_ASSIGN}, {"%=", V_MOD_ASSIGN}, {"&=", V_AND_ASSIGN}, {"|=", V_OR_ASSIGN}, {"^=", V_XOR_ASSIGN},
    };
    v_skip_trivia(lex);
    const char *start = lex->next, *end = start;
    int kind = (unsigned char)*start;
    if (isdigit((unsigned char)*start) || (*start == '.' && isdigit((unsigned char)start[1]))) {
        end = scan_number(start, &kind);
    } else if (*start == '\'' || *start == '"' || (*start == 'c' && (start[1] == '\'' || start[1] == '"'))) {
        bool c_string = *start == 'c';
        const char *quote = start + c_string;
        kind = c_string ? V_CSTRING : V_STRING;
        end = quote + 1;
        while (*end != *quote) {
            if (*end == '\\' && end[1]) end++;
            if (!*end || *end == '\n' || *end == '\r')
                cf_die(lex->token.line, "V: expected a single-line string literal");
            end++;
        }
        end++;
    } else if (v_name_char((unsigned char)*start)) {
        kind = V_NAME;
        do { end++; } while (v_name_char((unsigned char)*end));
        CfStr text = cf_str_between(start, end);
        for (size_t i = 0; i < sizeof(words) / sizeof(*words); i++) {
            if (!cf_str_eq(text, cf_str_cstr(words[i].text))) continue;
            kind = words[i].kind;
            break;
        }
    } else if (*start == '$' && v_name_char((unsigned char)start[1])) {
        end = start + 2;
        while (v_name_char((unsigned char)*end)) end++;
        CfStr text = cf_str_between(start, end);
        if (cf_str_eq(text, CF_STR_LIT("$if"))) kind = V_CT_IF;
        else if (cf_str_eq(text, CF_STR_LIT("$else"))) kind = V_CT_ELSE;
    } else if (*start) {
        end++;
        if (strncmp(start, "!in", 3) == 0 && !v_name_char((unsigned char)start[3])) {
            kind = V_NOT_IN;
            end = start + 3;
        } else {
            for (size_t i = 0; i < sizeof(operators) / sizeof(*operators); i++) {
                size_t len = strlen(operators[i].text);
                if (strncmp(start, operators[i].text, len) != 0) continue;
                kind = operators[i].kind;
                end = start + len;
                break;
            }
        }
    }
    lex->next = end;
    lex->token = (VToken){cf_str_between(start, end), kind, lex->token.line};
}

uint32_t v_store_string(VToken token) {
    const char *start = token.text.ptr + 1, *end = start + token.text.len - 2;
    /* Reserve space for the literal and its terminating NUL. */
    uint32_t offset = cf_reserve_literal((size_t)(end - start) + 1);
    char *out = g_cf.str_pool + offset;
    for (const char *s = start; s < end; s++) {
        char ch = *s;
        if (ch == '$' && (isalpha((unsigned char)s[1]) || s[1] == '_' || s[1] == '{'))
            cf_die(token.line, "V: string interpolation is unsupported");
        if (ch == '\\') {
            switch (ch = *++s) {
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case '\\': case '\'': case '"': case '$': break;
            default: cf_die(token.line, "V: unsupported string escape \\%c", ch);
            }
        }
        *out++ = ch;
    }
    *out = '\0';
    g_cf.str_used = (uint32_t)(out - g_cf.str_pool) + 1;
    return offset;
}
