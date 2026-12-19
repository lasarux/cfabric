#include "internal.h"
#include "diag.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static char lex_peek(const RsLexer *lex) {
    return lex->src[lex->pos];
}

static char lex_peek_at(const RsLexer *lex, size_t off) {
    return lex->src[lex->pos + off];
}

static char lex_advance(RsLexer *lex) {
    char c = lex->src[lex->pos];
    if (c == '\0') return '\0';
    lex->pos++;
    if (c == '\n') {
        lex->line++;
        lex->col = 1;
    } else {
        lex->col++;
    }
    return c;
}

static void lex_skip_ws_and_comments(RsLexer *lex) {
    for (;;) {
        char c = lex_peek(lex);
        if (isspace((unsigned char)c)) {
            lex_advance(lex);
            continue;
        }
        if (c == '/' && lex_peek_at(lex, 1) == '/') {
            while (lex_peek(lex) && lex_peek(lex) != '\n') lex_advance(lex);
            continue;
        }
        if (c == '/' && lex_peek_at(lex, 1) == '*') {
            int start_line = lex->line;
            int start_col = lex->col;
            lex_advance(lex);
            lex_advance(lex);
            int depth = 1;
            while (depth > 0) {
                char ch = lex_peek(lex);
                if (!ch) {
                    cf_micro_diag_error_at(start_line, start_col,
                                           "unterminated block comment");
                }
                if (ch == '/' && lex_peek_at(lex, 1) == '*') {
                    lex_advance(lex);
                    lex_advance(lex);
                    depth++;
                } else if (ch == '*' && lex_peek_at(lex, 1) == '/') {
                    lex_advance(lex);
                    lex_advance(lex);
                    depth--;
                } else {
                    lex_advance(lex);
                }
            }
            continue;
        }
        break;
    }
}

static RsTokKind lex_keyword(const char *s, size_t len) {
    switch (len) {
    case 2:
        if (memcmp(s, "fn", 2) == 0) return RS_TOK_FN;
        if (memcmp(s, "if", 2) == 0) return RS_TOK_IF;
        if (memcmp(s, "in", 2) == 0) return RS_TOK_IN;
        if (memcmp(s, "as", 2) == 0) return RS_TOK_AS;
        break;
    case 3:
        if (memcmp(s, "let", 3) == 0) return RS_TOK_LET;
        if (memcmp(s, "mut", 3) == 0) return RS_TOK_MUT;
        if (memcmp(s, "for", 3) == 0) return RS_TOK_FOR;
        if (memcmp(s, "pub", 3) == 0) return RS_TOK_PUB;
        if (memcmp(s, "mod", 3) == 0) return RS_TOK_MOD;
        if (memcmp(s, "use", 3) == 0) return RS_TOK_USE;
        break;
    case 4:
        if (memcmp(s, "else", 4) == 0) return RS_TOK_ELSE;
        if (memcmp(s, "loop", 4) == 0) return RS_TOK_LOOP;
        if (memcmp(s, "true", 4) == 0) return RS_TOK_TRUE;
        if (memcmp(s, "enum", 4) == 0) return RS_TOK_ENUM;
        if (memcmp(s, "impl", 4) == 0) return RS_TOK_IMPL;
        break;
    case 5:
        if (memcmp(s, "while", 5) == 0) return RS_TOK_WHILE;
        if (memcmp(s, "break", 5) == 0) return RS_TOK_BREAK;
        if (memcmp(s, "false", 5) == 0) return RS_TOK_FALSE;
        if (memcmp(s, "match", 5) == 0) return RS_TOK_MATCH;
        if (memcmp(s, "const", 5) == 0) return RS_TOK_CONST;
        if (memcmp(s, "trait", 5) == 0) return RS_TOK_TRAIT;
        break;
    case 6:
        if (memcmp(s, "return", 6) == 0) return RS_TOK_RETURN;
        if (memcmp(s, "struct", 6) == 0) return RS_TOK_STRUCT;
        break;
    case 8:
        if (memcmp(s, "continue", 8) == 0) return RS_TOK_CONTINUE;
        break;
    default:
        break;
    }
    return RS_TOK_ID;
}

static int digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void rs_lex_init(RsLexer *lex, const char *src) {
    lex->src = src ? src : "";
    lex->pos = 0;
    lex->line = 1;
    lex->col = 1;
    memset(&lex->cur, 0, sizeof(lex->cur));
    rs_lex_next(lex);
}

int rs_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void rs_lex_next(RsLexer *lex) {
    lex_skip_ws_and_comments(lex);

    RsTok tok;
    memset(&tok, 0, sizeof(tok));
    tok.span.line = lex->line;
    tok.span.col = lex->col;
    tok.span.pos = lex->pos;
    tok.text = lex->src + lex->pos;

    char c = lex_peek(lex);
    if (!c) {
        tok.kind = RS_TOK_EOF;
        lex->cur = tok;
        return;
    }

    if (c == '\'' || (c == 'b' && lex_peek_at(lex, 1) == '\'')) {
        bool is_byte = (c == 'b');
        if (!is_byte && (isalpha((unsigned char)lex_peek_at(lex, 1)) || lex_peek_at(lex, 1) == '_') &&
            lex_peek_at(lex, 2) != '\'') {
            lex_advance(lex);
            size_t lstart = lex->pos;
            while (isalnum((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') lex_advance(lex);
            tok.text = lex->src + lstart;
            tok.text_len = lex->pos - lstart;
            tok.span.len = lex->pos - tok.span.pos;
            tok.kind = RS_TOK_LABEL;
            lex->cur = tok;
            return;
        }
        if (is_byte) lex_advance(lex);
        lex_advance(lex);
        uint64_t ch_val = 0;
        if (lex_peek(lex) == '\\') {
            lex_advance(lex);
            char esc = lex_advance(lex);
            switch (esc) {
            case 'n': ch_val = '\n'; break;
            case 'r': ch_val = '\r'; break;
            case 't': ch_val = '\t'; break;
            case '0': ch_val = 0; break;
            case '\\': ch_val = '\\'; break;
            case '\'': ch_val = '\''; break;
            case 'x': {
                int h1 = rs_hex_val(lex_advance(lex));
                int h2 = rs_hex_val(lex_advance(lex));
                if (h1 < 0 || h2 < 0) {
                    cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                           "invalid hex escape in char literal");
                }
                ch_val = (uint64_t)((h1 << 4) | h2);
                break;
            }
            default: ch_val = (uint64_t)(unsigned char)esc; break;
            }
        } else {
            ch_val = (uint64_t)(unsigned char)lex_advance(lex);
        }
        if (lex_peek(lex) != '\'') {
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unterminated char literal");
        }
        lex_advance(lex);
        tok.span.len = lex->pos - tok.span.pos;
        tok.kind = RS_TOK_INT;
        tok.int_val = ch_val;
        tok.suffix_type = is_byte ? RS_TY_U8 : RS_TY_INFER;
        lex->cur = tok;
        return;
    }

    if (c == 'b' && lex_peek_at(lex, 1) == '"') {
        lex_advance(lex);
        lex_advance(lex);
        size_t str_start = lex->pos;
        size_t byte_len = 0;
        while (lex_peek(lex) && lex_peek(lex) != '"') {
            if (lex_peek(lex) == '\\' && lex_peek_at(lex, 1)) {
                lex_advance(lex);
                lex_advance(lex);
            } else {
                lex_advance(lex);
            }
            byte_len++;
        }
        if (lex_peek(lex) != '"') {
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unterminated byte string literal");
        }
        tok.text = lex->src + str_start;
        tok.text_len = lex->pos - str_start;
        tok.int_val = byte_len;
        lex_advance(lex);
        tok.span.len = lex->pos - tok.span.pos;
        tok.kind = RS_TOK_BSTR;
        lex->cur = tok;
        return;
    }

    if (isalpha((unsigned char)c) || c == '_') {
        while (isalnum((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') {
            lex_advance(lex);
        }
        tok.text_len = lex->pos - tok.span.pos;
        tok.span.len = tok.text_len;
        tok.kind = lex_keyword(tok.text, tok.text_len);
        lex->cur = tok;
        return;
    }

    if (isdigit((unsigned char)c)) {
        int base = 10;
        if (c == '0') {
            char next = lex_peek_at(lex, 1);
            if (next == 'x' || next == 'X') { base = 16; lex_advance(lex); lex_advance(lex); }
            else if (next == 'b' || next == 'B') { base = 2; lex_advance(lex); lex_advance(lex); }
            else if (next == 'o' || next == 'O') { base = 8; lex_advance(lex); lex_advance(lex); }
        }
        bool is_float = false;
        uint64_t val = 0;
        while (lex_peek(lex)) {
            char ch = lex_peek(lex);
            if (ch == '_') { lex_advance(lex); continue; }
            int d = digit_val(ch);
            if (d >= 0 && d < base) {
                val = val * (uint64_t)base + (uint64_t)d;
                lex_advance(lex);
            } else {
                break;
            }
        }
        if (base == 10 && lex_peek(lex) == '.' && isdigit((unsigned char)lex_peek_at(lex, 1))) {
            is_float = true;
            lex_advance(lex);
            while (isdigit((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') lex_advance(lex);
        }
        if (base == 10 && (lex_peek(lex) == 'e' || lex_peek(lex) == 'E')) {
            is_float = true;
            lex_advance(lex);
            if (lex_peek(lex) == '+' || lex_peek(lex) == '-') lex_advance(lex);
            while (isdigit((unsigned char)lex_peek(lex))) lex_advance(lex);
        }
        size_t num_end = lex->pos;
        if (isalpha((unsigned char)lex_peek(lex))) {
            size_t suf_start = lex->pos;
            while (isalnum((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') lex_advance(lex);
            RsTypeKind suf = rs_parse_type_name(lex->src + suf_start, lex->pos - suf_start);
            if (suf == RS_TY_INFER) {
                cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                       "unknown numeric suffix '%.*s'",
                                       (int)(lex->pos - suf_start), lex->src + suf_start);
            }
            tok.suffix_type = suf;
            if (suf == RS_TY_F32 || suf == RS_TY_F64) is_float = true;
        }
        tok.text_len = lex->pos - tok.span.pos;
        tok.span.len = tok.text_len;
        if (is_float) {
            char buf[64];
            size_t j = 0;
            for (size_t i = tok.span.pos; i < num_end && j + 1 < sizeof(buf); i++) {
                if (lex->src[i] != '_') buf[j++] = lex->src[i];
            }
            buf[j] = '\0';
            tok.kind = RS_TOK_FLOAT;
            tok.float_val = strtod(buf, NULL);
        } else {
            tok.kind = RS_TOK_INT;
            tok.int_val = val;
        }
        lex->cur = tok;
        return;
    }

    if (c == '"') {
        lex_advance(lex);
        size_t str_start = lex->pos;
        while (lex_peek(lex) && lex_peek(lex) != '"') {
            if (lex_peek(lex) == '\\' && lex_peek_at(lex, 1)) lex_advance(lex);
            lex_advance(lex);
        }
        if (lex_peek(lex) != '"') {
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unterminated string literal");
        }
        tok.text = lex->src + str_start;
        tok.text_len = lex->pos - str_start;
        lex_advance(lex);
        tok.span.len = lex->pos - tok.span.pos;
        tok.kind = RS_TOK_STR;
        lex->cur = tok;
        return;
    }

    lex_advance(lex);
    char n = lex_peek(lex);
    switch (c) {
    case '(': tok.kind = RS_TOK_LPAREN; break;
    case ')': tok.kind = RS_TOK_RPAREN; break;
    case '{': tok.kind = RS_TOK_LBRACE; break;
    case '}': tok.kind = RS_TOK_RBRACE; break;
    case '[': tok.kind = RS_TOK_LBRACKET; break;
    case ']': tok.kind = RS_TOK_RBRACKET; break;
    case ',': tok.kind = RS_TOK_COMMA; break;
    case ':':
        if (n == ':') { lex_advance(lex); tok.kind = RS_TOK_COLONCOLON; }
        else tok.kind = RS_TOK_COLON;
        break;
    case ';': tok.kind = RS_TOK_SEMI; break;
    case '#': tok.kind = RS_TOK_HASH; break;
    case '~': tok.kind = RS_TOK_TILDE; break;
    case '?': tok.kind = RS_TOK_QUESTION; break;
    case '.':
        if (n == '.') {
            lex_advance(lex);
            if (lex_peek(lex) == '=') { lex_advance(lex); tok.kind = RS_TOK_DOTDOTEQ; }
            else tok.kind = RS_TOK_DOTDOT;
        } else {
            tok.kind = RS_TOK_DOT;
        }
        break;
    case '-':
        if (n == '>') { lex_advance(lex); tok.kind = RS_TOK_ARROW; }
        else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_MINUSEQ; }
        else tok.kind = RS_TOK_MINUS;
        break;
    case '+':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_PLUSEQ; }
        else tok.kind = RS_TOK_PLUS;
        break;
    case '*':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_STAREQ; }
        else tok.kind = RS_TOK_STAR;
        break;
    case '/':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_SLASHEQ; }
        else tok.kind = RS_TOK_SLASH;
        break;
    case '%':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_PERCENTEQ; }
        else tok.kind = RS_TOK_PERCENT;
        break;
    case '=':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_EQEQ; }
        else if (n == '>') { lex_advance(lex); tok.kind = RS_TOK_FATARROW; }
        else tok.kind = RS_TOK_EQ;
        break;
    case '!':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_NEQ; }
        else tok.kind = RS_TOK_BANG;
        break;
    case '<':
        if (n == '<') {
            lex_advance(lex);
            if (lex_peek(lex) == '=') { lex_advance(lex); tok.kind = RS_TOK_SHLEQ; }
            else tok.kind = RS_TOK_SHL;
        } else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_LE; }
        else tok.kind = RS_TOK_LT;
        break;
    case '>':
        if (n == '>') {
            lex_advance(lex);
            if (lex_peek(lex) == '=') { lex_advance(lex); tok.kind = RS_TOK_SHREQ; }
            else tok.kind = RS_TOK_SHR;
        } else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_GE; }
        else tok.kind = RS_TOK_GT;
        break;
    case '&':
        if (n == '&') { lex_advance(lex); tok.kind = RS_TOK_ANDAND; }
        else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_AMPEQ; }
        else tok.kind = RS_TOK_AMP;
        break;
    case '|':
        if (n == '|') { lex_advance(lex); tok.kind = RS_TOK_OROR; }
        else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_PIPEEQ; }
        else tok.kind = RS_TOK_PIPE;
        break;
    case '^':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_CARETEQ; }
        else tok.kind = RS_TOK_CARET;
        break;
    default:
        cf_micro_diag_error_at(tok.span.line, tok.span.col,
                               "unexpected character '%c'", c);
    }

    tok.text_len = lex->pos - tok.span.pos;
    tok.span.len = tok.text_len;
    lex->cur = tok;
}

const char *rs_tok_name(RsTokKind kind) {
    switch (kind) {
    case RS_TOK_EOF: return "end of file";
    case RS_TOK_ID: return "identifier";
    case RS_TOK_INT: return "integer";
    case RS_TOK_FLOAT: return "float";
    case RS_TOK_STR: return "string";
    case RS_TOK_BSTR: return "byte string";
    case RS_TOK_FN: return "'fn'";
    case RS_TOK_LET: return "'let'";
    case RS_TOK_MUT: return "'mut'";
    case RS_TOK_IF: return "'if'";
    case RS_TOK_ELSE: return "'else'";
    case RS_TOK_WHILE: return "'while'";
    case RS_TOK_FOR: return "'for'";
    case RS_TOK_IN: return "'in'";
    case RS_TOK_LOOP: return "'loop'";
    case RS_TOK_BREAK: return "'break'";
    case RS_TOK_CONTINUE: return "'continue'";
    case RS_TOK_RETURN: return "'return'";
    case RS_TOK_TRUE: return "'true'";
    case RS_TOK_FALSE: return "'false'";
    case RS_TOK_AS: return "'as'";
    case RS_TOK_STRUCT: return "'struct'";
    case RS_TOK_ENUM: return "'enum'";
    case RS_TOK_MATCH: return "'match'";
    case RS_TOK_IMPL: return "'impl'";
    case RS_TOK_CONST: return "'const'";
    case RS_TOK_TRAIT: return "'trait'";
    case RS_TOK_PUB: return "'pub'";
    case RS_TOK_MOD: return "'mod'";
    case RS_TOK_USE: return "'use'";
    case RS_TOK_LPAREN: return "'('";
    case RS_TOK_RPAREN: return "')'";
    case RS_TOK_LBRACE: return "'{'";
    case RS_TOK_RBRACE: return "'}'";
    case RS_TOK_LBRACKET: return "'['";
    case RS_TOK_RBRACKET: return "']'";
    case RS_TOK_COMMA: return "','";
    case RS_TOK_COLON: return "':'";
    case RS_TOK_COLONCOLON: return "'::'";
    case RS_TOK_SEMI: return "';'";
    case RS_TOK_DOT: return "'.'";
    case RS_TOK_ARROW: return "'->'";
    case RS_TOK_FATARROW: return "'=>'";
    case RS_TOK_DOTDOT: return "'..'";
    case RS_TOK_DOTDOTEQ: return "'..='";
    case RS_TOK_HASH: return "'#'";
    case RS_TOK_BANG: return "'!'";
    case RS_TOK_QUESTION: return "'?'";
    case RS_TOK_LABEL: return "label";
    case RS_TOK_EQ: return "'='";
    case RS_TOK_PLUSEQ: return "'+='";
    case RS_TOK_MINUSEQ: return "'-='";
    case RS_TOK_STAREQ: return "'*='";
    case RS_TOK_SLASHEQ: return "'/='";
    case RS_TOK_PERCENTEQ: return "'%='";
    case RS_TOK_AMPEQ: return "'&='";
    case RS_TOK_PIPEEQ: return "'|='";
    case RS_TOK_CARETEQ: return "'^='";
    case RS_TOK_SHLEQ: return "'<<='";
    case RS_TOK_SHREQ: return "'>>='";
    case RS_TOK_EQEQ: return "'=='";
    case RS_TOK_NEQ: return "'!='";
    case RS_TOK_LT: return "'<'";
    case RS_TOK_LE: return "'<='";
    case RS_TOK_GT: return "'>'";
    case RS_TOK_GE: return "'>='";
    case RS_TOK_PLUS: return "'+'";
    case RS_TOK_MINUS: return "'-'";
    case RS_TOK_STAR: return "'*'";
    case RS_TOK_SLASH: return "'/'";
    case RS_TOK_PERCENT: return "'%'";
    case RS_TOK_AMP: return "'&'";
    case RS_TOK_PIPE: return "'|'";
    case RS_TOK_CARET: return "'^'";
    case RS_TOK_SHL: return "'<<'";
    case RS_TOK_SHR: return "'>>'";
    case RS_TOK_ANDAND: return "'&&'";
    case RS_TOK_OROR: return "'||'";
    case RS_TOK_TILDE: return "'~'";
    }
    return "token";
}
