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
        {"struct", V_STRUCT}, {"union", V_UNION}, {"type", V_TYPE}, {"enum", V_ENUM},
        {"const", V_CONST}, {"mut", V_MUT},
        {"if", V_IF}, {"else", V_ELSE}, {"match", V_MATCH}, {"for", V_FOR}, {"in", V_IN}, {"or", V_OR_BLOCK},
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
    } else if (*start == '\'' || *start == '"' || *start == '`' ||
               (*start == 'c' && (start[1] == '\'' || start[1] == '"'))) {
        bool c_string = *start == 'c';
        const char *quote = start + c_string;
        kind = *start == '`' ? V_RUNE : (c_string ? V_CSTRING : V_STRING);
        end = quote + 1;
        while (*end != *quote) {
            if (*end == '\\' && end[1]) end++;
            if (!*end || *end == '\n' || *end == '\r')
                cf_die(lex->token.line, "V: expected a single-line %s literal", kind == V_RUNE ? "rune" : "string");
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
    } else if (*start == '@' && !strncmp(start, "@VMOD_FILE", sizeof("@VMOD_FILE") - 1) &&
               !v_name_char((unsigned char)start[sizeof("@VMOD_FILE") - 1])) {
        end = start + sizeof("@VMOD_FILE") - 1;
        kind = V_CT_VMOD_FILE;
    } else if (*start == '$' && v_name_char((unsigned char)start[1])) {
        end = start + 2;
        while (v_name_char((unsigned char)*end)) end++;
        CfStr text = cf_str_between(start, end);
        if (cf_str_eq(text, CF_STR_LIT("$if"))) kind = V_CT_IF;
        else if (cf_str_eq(text, CF_STR_LIT("$else"))) kind = V_CT_ELSE;
        else if (cf_str_eq(text, CF_STR_LIT("$pkgconfig"))) kind = V_CT_PKGCONFIG;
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

static int digit_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static unsigned rune_byte(const char **cursor, const char *end, int line, bool *unicode) {
    const char *p = *cursor;
    if (p == end) cf_die(line, "V: expected a single rune");
    unsigned value = (unsigned char)*p++;
    if (value == '\\') {
        const char *escapes = "abefnrtv\\`'\"$";
        const char *values = "\a\b\033\f\n\r\t\v\\`'\"$";
        char ch = *p++;
        const char *escape = strchr(escapes, ch);
        if (escape) {
            value = (unsigned char)values[escape - escapes];
        } else {
            bool octal = ch >= '0' && ch <= '7';
            unsigned digits = 0;
            switch (ch) {
            case 'x': digits = 2; break;
            case 'u': digits = 4; break;
            case 'U': digits = 8; break;
            default:
                if (!octal) cf_die(line, "V: unsupported rune escape \\%c", ch);
                digits = 3;
                p--;
                break;
            }
            *unicode = ch == 'u' || ch == 'U';
            unsigned base = octal ? 8 : 16;
            value = 0;
            for (unsigned i = 0; i < digits; i++) {
                int digit = p < end ? digit_value(*p++) : -1;
                if (digit < 0 || (unsigned)digit >= base) cf_die(line, "V: invalid rune escape");
                value = value * base + (unsigned)digit;
            }
            if (!*unicode && value > 255) cf_die(line, "V: rune byte escape is out of range");
        }
    }
    *cursor = p;
    return value;
}

uint32_t v_rune_value(VToken token) {
    const char *p = token.text.ptr + 1, *end = token.text.ptr + token.text.len - 1;
    bool unicode = false;
    uint32_t code = rune_byte(&p, end, token.line, &unicode);
    if (!unicode && code >= 0x80) {
        unsigned extra;
        if (code >= 0xc2 && code <= 0xdf) extra = 1;
        else if (code >= 0xe0 && code <= 0xef) extra = 2;
        else if (code >= 0xf0 && code <= 0xf4) extra = 3;
        else cf_die(token.line, "V: invalid UTF-8 in rune literal");
        code &= 0x3f >> extra;
        for (unsigned i = 0; i < extra; i++) {
            unsigned byte = rune_byte(&p, end, token.line, &unicode);
            if (unicode || (byte & 0xc0) != 0x80) cf_die(token.line, "V: invalid UTF-8 in rune literal");
            code = (code << 6) | (byte & 0x3f);
        }
        static const uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
        if (code < minimum[extra]) cf_die(token.line, "V: invalid UTF-8 in rune literal");
    }
    if (p != end) cf_die(token.line, "V: expected a single rune");
    if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
        cf_die(token.line, "V: invalid Unicode code point in rune literal");
    return code;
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
