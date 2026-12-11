#include "lexer.h"
#include "cfabric_ir.h"
#include "cf_utf8.h"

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

static void scan_token(VLexer *lex, unsigned depth);

static const char *scan_interpolation(const char *start, int *line, unsigned depth) {
    if (depth >= 128) cf_die(*line, "V: string interpolation is nested too deeply");
    VLexer inner = {.next = start, .token.line = *line};
    unsigned braces = 1;
    while (braces) {
        scan_token(&inner, depth + 1);
        if (!inner.token.kind) cf_die(*line, "V: unterminated string interpolation");
        if (inner.token.kind == '{') braces++;
        if (inner.token.kind == '}') braces--;
    }
    *line = inner.token.line;
    return inner.next;
}

static const char *scan_quote(const char *quote, int *line, unsigned depth, bool raw, bool *interpolated) {
    int start_line = *line;
    for (const char *s = quote + 1; *s; s++) {
        if (*s == *quote) return s + 1;
        if (!raw && *s == '\\' && s[1]) {
            s++;
        } else if (interpolated && *s == '$' && s[1] == '{') {
            *interpolated = true;
            s = scan_interpolation(s + 2, line, depth) - 1;
        }
        if (*s == '\n' || (*s == '\r' && s[1] != '\n')) {
            if (*quote == '`') cf_die(start_line, "V: expected a single-line rune literal");
            (*line)++;
        }
    }
    cf_die(start_line, *quote == '`' ? "V: unterminated rune literal" : "V: unterminated string literal");
}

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

static void scan_token(VLexer *lex, unsigned depth) {
    static const struct { const char *text; int kind; } words[] = {
        {"module", V_MODULE}, {"import", V_IMPORT}, {"pub", V_PUB}, {"fn", V_FN},
        {"struct", V_STRUCT}, {"union", V_UNION}, {"type", V_TYPE}, {"enum", V_ENUM},
        {"interface", V_INTERFACE}, {"is", V_IS}, {"as", V_AS}, {"chan", V_CHAN},
        {"const", V_CONST}, {"mut", V_MUT},
        {"if", V_IF}, {"else", V_ELSE}, {"match", V_MATCH}, {"for", V_FOR}, {"in", V_IN}, {"or", V_OR_BLOCK},
        {"return", V_RETURN}, {"break", V_BREAK}, {"continue", V_CONTINUE}, {"defer", V_DEFER},
        {"spawn", V_SPAWN}, {"unsafe", V_UNSAFE}, {"goto", V_GOTO}, {"assert", V_ASSERT}, {"true", V_TRUE}, {"false", V_FALSE},
    };
    static const struct { const char *text; int kind; } operators[] = {
        {">>>=", V_USHR_ASSIGN}, {">>>", V_USHR}, {">>=", V_SHR_ASSIGN}, {"<<=", V_SHL_ASSIGN},
        {"...", V_INCLUSIVE}, {"..", V_RANGE}, {":=", V_DECLARE}, {"==", V_EQ}, {"!=", V_NE},
        {"<-", V_ARROW},
        {"<=", V_LE}, {">=", V_GE}, {"&&", V_AND}, {"||", V_OR}, {"++", V_INC}, {"--", V_DEC},
        {"<<", V_SHL}, {">>", V_SHR}, {"+=", V_ADD_ASSIGN}, {"-=", V_SUB_ASSIGN}, {"*=", V_MUL_ASSIGN},
        {"/=", V_DIV_ASSIGN}, {"%=", V_MOD_ASSIGN}, {"&=", V_AND_ASSIGN}, {"|=", V_OR_ASSIGN}, {"^=", V_XOR_ASSIGN},
    };
    lex->token.line += lex->trailing_lines;
    lex->trailing_lines = 0;
    v_skip_trivia(lex);
    const char *start = lex->next, *end = start;
    int kind = (unsigned char)*start;
    if (isdigit((unsigned char)*start) || (*start == '.' && isdigit((unsigned char)start[1]))) {
        end = scan_number(start, &kind);
    } else if (*start == '\'' || *start == '"' || *start == '`' ||
               ((*start == 'c' || *start == 'r') && (start[1] == '\'' || start[1] == '"'))) {
        bool c_string = *start == 'c', raw = *start == 'r';
        const char *quote = start + (c_string || raw);
        kind = *start == '`' ? V_RUNE : (c_string ? V_CSTRING : raw ? V_RAWSTRING : V_STRING);
        bool interpolated = false;
        int end_line = lex->token.line;
        end = scan_quote(quote, &end_line, depth, raw, kind == V_STRING ? &interpolated : NULL);
        if (interpolated) kind = V_INTERPOLATED_STRING;
        lex->trailing_lines = end_line - lex->token.line;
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
    } else if (*start == '@' && !strncmp(start, "@VEXEROOT", sizeof("@VEXEROOT") - 1) &&
               !v_name_char((unsigned char)start[sizeof("@VEXEROOT") - 1])) {
        end = start + sizeof("@VEXEROOT") - 1;
        kind = V_CT_VEXEROOT;
    } else if (*start == '@' && !strncmp(start, "@FN", 3) && !v_name_char((unsigned char)start[3])) {
        end = start + 3;
        kind = V_CT_FN;
    } else if (*start == '@' && !strncmp(start, "@METHOD", sizeof("@METHOD") - 1) &&
               !v_name_char((unsigned char)start[sizeof("@METHOD") - 1])) {
        end = start + sizeof("@METHOD") - 1;
        kind = V_CT_METHOD;
    } else if (*start == '$' && v_name_char((unsigned char)start[1])) {
        end = start + 2;
        while (v_name_char((unsigned char)*end)) end++;
        CfStr text = cf_str_between(start, end);
        if (cf_str_eq(text, CF_STR_LIT("$if"))) kind = V_CT_IF;
        else if (cf_str_eq(text, CF_STR_LIT("$else"))) kind = V_CT_ELSE;
        else if (cf_str_eq(text, CF_STR_LIT("$for"))) kind = V_CT_FOR;
        else if (cf_str_eq(text, CF_STR_LIT("$match"))) kind = V_CT_MATCH;
        else if (cf_str_eq(text, CF_STR_LIT("$pkgconfig"))) kind = V_CT_PKGCONFIG;
        else if (cf_str_eq(text, CF_STR_LIT("$d"))) kind = V_CT_DEFINE;
        else if (cf_str_eq(text, CF_STR_LIT("$zero"))) kind = V_CT_ZERO;
    } else if (*start) {
        end++;
        if (strncmp(start, "!in", 3) == 0 && !v_name_char((unsigned char)start[3])) {
            kind = V_NOT_IN;
            end = start + 3;
        } else if (strncmp(start, "!is", 3) == 0 && !v_name_char((unsigned char)start[3])) {
            kind = V_NOT_IS;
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

void v_advance(VLexer *lex) {
    scan_token(lex, 0);
}

static int digit_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static unsigned escape_digits(const char **cursor, const char *end, unsigned digits,
                              unsigned base, int line, const char *literal) {
    const char *p = *cursor;
    unsigned value = 0;
    for (unsigned i = 0; i < digits; i++) {
        int digit = p < end ? digit_value(*p++) : -1;
        if (digit < 0 || (unsigned)digit >= base) cf_die(line, "V: invalid %s escape", literal);
        value = value * base + (unsigned)digit;
    }
    *cursor = p;
    return value;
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
        } else if (p == end && ch >= '0' && ch <= '7') {
            value = (unsigned)(ch - '0');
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
            value = escape_digits(&p, end, digits, octal ? 8 : 16, line, "rune");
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

static uint32_t store_string_bytes(CfStr text, int line, bool c_string, uint32_t *embedded_size) {
    const char *start = text.ptr, *end = start + text.len;
    /* Reserve space for the literal and its terminating NUL. */
    uint32_t offset = cf_reserve_literal((size_t)(end - start) + 1);
    char *out = g_cf.str_pool + offset;
    bool embedded_nul = false;
    for (const char *s = start; s < end;) {
        char ch = *s++;
        if (ch == '$' && s < end && *s == '{')
            cf_die(line, "V: string interpolation is unsupported here");
        if (ch == '\\') {
            if (s == end) cf_die(line, "V: incomplete string escape");
            switch (ch = *s++) {
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'e':
                if (!c_string) *out++ = '\\';
                else ch = '\x1b';
                break;
            case 'u': case 'U': {
                uint32_t code = escape_digits(&s, end, ch == 'u' ? 4 : 8, 16, line, "Unicode string");
                if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
                    cf_die(line, "V: invalid Unicode code point in string literal");
                embedded_nul |= code == 0;
                out += cf_utf8_encode(out, code);
                continue;
            }
            case 'x':
                ch = (char)escape_digits(&s, end, 2, 16, line, "hexadecimal string");
                break;
            case '\\': case '\'': case '"': case '$': break;
            default: cf_die(line, "V: unsupported string escape \\%c", ch);
            }
        }
        embedded_nul |= ch == 0;
        *out++ = ch;
    }
    if (embedded_nul && !c_string && !embedded_size)
        cf_die(line, "V: embedded NUL is unsupported in this constant string context");
    if (embedded_size) *embedded_size = embedded_nul ? (uint32_t)(out - g_cf.str_pool) - offset : 0;
    *out = '\0';
    g_cf.str_used = (uint32_t)(out - g_cf.str_pool) + 1;
    return offset;
}

uint32_t v_store_string_text(CfStr text, int line) {
    return store_string_bytes(text, line, false, NULL);
}

uint32_t v_store_string(VToken token) {
    if (token.kind == V_RAWSTRING) {
        CfStr bytes = cf_str(token.text.ptr + 2, token.text.len - 3);
        uint32_t offset = cf_reserve_literal(bytes.len + 1);
        memcpy(g_cf.str_pool + offset, bytes.ptr, bytes.len);
        g_cf.str_pool[offset + bytes.len] = '\0';
        return offset;
    }
    return store_string_bytes(cf_str(token.text.ptr + 1, token.text.len - 2), token.line, token.kind == V_CSTRING, NULL);
}

uint32_t v_store_sized_string(CfStr text, int line, uint32_t *embedded_size) {
    return store_string_bytes(text, line, false, embedded_size);
}
