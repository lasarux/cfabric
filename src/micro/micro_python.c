#include "micro_common.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* MicroPython (.py) -> C99 translator:
 * Supports: def f(a: int, b: int) -> int:, if/elif/else:, while cond:,
 * for i in range(n): / range(a, b):, print(...), return, = / += / -=,
 * int/i32/u32/f32/f64/bool type hints, and @hw / @pipeline decorators. */

static const char *py_map_type(const char *t, size_t n) {
    return micro_map_scalar_type(t, n, "int64_t");
}

static void py_emit_expr(MicroBuf *out, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (i + 4 <= n && strncmp(s + i, "True", 4) == 0 && (i == 0 || !isalnum((unsigned char)s[i-1])) && (i + 4 == n || !isalnum((unsigned char)s[i+4]))) {
            mb_puts(out, "1"); i += 3;
        } else if (i + 5 <= n && strncmp(s + i, "False", 5) == 0 && (i == 0 || !isalnum((unsigned char)s[i-1])) && (i + 5 == n || !isalnum((unsigned char)s[i+5]))) {
            mb_puts(out, "0"); i += 4;
        } else if (i + 3 <= n && strncmp(s + i, "and", 3) == 0 && (i == 0 || isspace((unsigned char)s[i-1])) && (i + 3 == n || isspace((unsigned char)s[i+3]))) {
            mb_puts(out, "&&"); i += 2;
        } else if (i + 2 <= n && strncmp(s + i, "or", 2) == 0 && (i == 0 || isspace((unsigned char)s[i-1])) && (i + 2 == n || isspace((unsigned char)s[i+2]))) {
            mb_puts(out, "||"); i += 1;
        } else if (i + 3 <= n && strncmp(s + i, "not", 3) == 0 && (i == 0 || isspace((unsigned char)s[i-1])) && (i + 3 == n || isspace((unsigned char)s[i+3]))) {
            mb_puts(out, "!"); i += 2;
        } else if (i + 2 <= n && s[i] == '/' && s[i+1] == '/') {
            mb_putc(out, '/'); i += 1;
        } else {
            mb_putc(out, s[i]);
        }
    }
}

void micro_python_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    int indent_stack[64];
    int sp = 0;
    indent_stack[0] = 0;

    char locals[128][64];
    int nlocals = 0;
    int in_func = 0;

    const char *cursor = src;
    while (*cursor) {
        CfStr raw = micro_next_line(&cursor);
        const char *p = raw.ptr;
        size_t linelen = raw.len;
        if (linelen > 0 && p[linelen - 1] == '\r') linelen--;

        int ind = 0;
        size_t pos = 0;
        while (pos < linelen && (p[pos] == ' ' || p[pos] == '\t')) {
            ind += (p[pos] == '\t') ? 4 : 1;
            pos++;
        }

        /* Strip trailing # comment (outside strings) */
        size_t code_end = linelen;
        bool in_str = false;
        for (size_t k = pos; k < linelen; k++) {
            if (p[k] == '"' || p[k] == '\'') in_str = !in_str;
            else if (p[k] == '#' && !in_str) { code_end = k; break; }
        }
        while (code_end > pos && isspace((unsigned char)p[code_end - 1])) code_end--;

        if (code_end > pos) {
            /* Translate @hw, @pipeline(N), @unroll(N) decorators into HLS pragmas */
            if (p[pos] == '@') {
                micro_emit_hls_directive(out, p + pos + 1, code_end - pos - 1);
                continue;
            }
            while (sp > 0 && ind < indent_stack[sp]) {
                sp--;
                for (int t = 0; t < sp; t++) mb_puts(out, "    ");
                mb_puts(out, "}\n");
                if (sp == 0) { in_func = 0; nlocals = 0; }
            }

            const char *line = p + pos;
            size_t len = code_end - pos;

            for (int t = 0; t < sp; t++) mb_puts(out, "    ");

            if (len > 4 && strncmp(line, "def ", 4) == 0) {
                const char *lp = memchr(line + 4, '(', len - 4);
                const char *rp = lp ? memchr(lp, ')', (size_t)(line + len - lp)) : NULL;
                if (lp && rp) {
                    const char *ret_type = "int64_t";
                    const char *arrow = strstr(rp, "->");
                    if (arrow && arrow < line + len) {
                        const char *rt = arrow + 2;
                        while (rt < line + len && isspace((unsigned char)*rt)) rt++;
                        const char *re = rt;
                        while (re < line + len && (isalnum((unsigned char)*re) || *re == '_')) re++;
                        ret_type = py_map_type(rt, (size_t)(re - rt));
                    }
                    char fname[64];
                    size_t fnlen = (size_t)(lp - (line + 4));
                    if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                    memcpy(fname, line + 4, fnlen);
                    fname[fnlen] = '\0';
                    if (strcmp(fname, "main") == 0) ret_type = "int";

                    mb_printf(out, "%s %s(", ret_type, fname);
                    /* Parse parameters */
                    const char *ap = lp + 1;
                    bool first = true;
                    while (ap < rp) {
                        while (ap < rp && (isspace((unsigned char)*ap) || *ap == ',')) ap++;
                        if (ap >= rp) break;
                        const char *aname = ap;
                        while (ap < rp && (isalnum((unsigned char)*ap) || *ap == '_')) ap++;
                        size_t alen = (size_t)(ap - aname);
                        const char *atype = "int64_t";
                        while (ap < rp && isspace((unsigned char)*ap)) ap++;
                        if (ap < rp && *ap == ':') {
                            ap++;
                            while (ap < rp && isspace((unsigned char)*ap)) ap++;
                            const char *ts = ap;
                            while (ap < rp && (isalnum((unsigned char)*ap) || *ap == '_')) ap++;
                            atype = py_map_type(ts, (size_t)(ap - ts));
                        }
                        if (!first) mb_puts(out, ", ");
                        first = false;
                        mb_printf(out, "%s %.*s", atype, (int)alen, aname);
                        if (nlocals < 128) {
                            size_t cl = alen < 63 ? alen : 63;
                            memcpy(locals[nlocals], aname, cl);
                            locals[nlocals][cl] = '\0';
                            nlocals++;
                        }
                        while (ap < rp && *ap != ',') ap++;
                    }
                    if (first) mb_puts(out, "void");
                    mb_puts(out, ") {\n");
                    in_func = 1;
                    indent_stack[++sp] = ind + 1;
                }
            } else if (len > 3 && strncmp(line, "if ", 3) == 0 && line[len - 1] == ':') {
                mb_puts(out, "if (");
                py_emit_expr(out, line + 3, len - 4);
                mb_puts(out, ") {\n");
                indent_stack[++sp] = ind + 1;
            } else if (len > 5 && strncmp(line, "elif ", 5) == 0 && line[len - 1] == ':') {
                mb_puts(out, "else if (");
                py_emit_expr(out, line + 5, len - 6);
                mb_puts(out, ") {\n");
                indent_stack[++sp] = ind + 1;
            } else if (len >= 5 && strncmp(line, "else:", 5) == 0) {
                mb_puts(out, "else {\n");
                indent_stack[++sp] = ind + 1;
            } else if (len > 6 && strncmp(line, "while ", 6) == 0 && line[len - 1] == ':') {
                mb_puts(out, "while (");
                py_emit_expr(out, line + 6, len - 7);
                mb_puts(out, ") {\n");
                indent_stack[++sp] = ind + 1;
            } else if (len > 4 && strncmp(line, "for ", 4) == 0 && line[len - 1] == ':') {
                /* for i in range(N): or for i in range(a, b): */
                const char *in_kw = strstr(line, " in range(");
                if (in_kw && in_kw < line + len) {
                    const char *vn = line + 4;
                    size_t vlen = (size_t)(in_kw - vn);
                    while (vlen > 0 && isspace((unsigned char)vn[vlen - 1])) vlen--;
                    const char *args = in_kw + 10;
                    const char *rp = memchr(args, ')', (size_t)(line + len - args));
                    const char *comma = rp ? memchr(args, ',', (size_t)(rp - args)) : NULL;
                    if (comma) {
                        mb_printf(out, "for (int64_t %.*s = %.*s; %.*s < %.*s; %.*s++) {\n",
                                  (int)vlen, vn, (int)(comma - args), args,
                                  (int)vlen, vn, (int)(rp - (comma + 1)), comma + 1,
                                  (int)vlen, vn);
                    } else if (rp) {
                        mb_printf(out, "for (int64_t %.*s = 0; %.*s < %.*s; %.*s++) {\n",
                                  (int)vlen, vn, (int)vlen, vn, (int)(rp - args), args, (int)vlen, vn);
                    }
                    indent_stack[++sp] = ind + 1;
                }
            } else if (len >= 6 && strncmp(line, "print(", 6) == 0 && line[len - 1] == ')') {
                const char *arg = line + 6;
                size_t alen = len - 7;
                if (alen >= 2 && arg[0] == '"') {
                    mb_printf(out, "printf(%.*s \"\\n\");\n", (int)alen, arg);
                } else {
                    mb_puts(out, "printf(\"%lld\\n\", (long long)(");
                    py_emit_expr(out, arg, alen);
                    mb_puts(out, "));\n");
                }
            } else if (len >= 6 && strncmp(line, "return", 6) == 0 && (len == 6 || isspace((unsigned char)line[6]))) {
                mb_puts(out, "return");
                if (len > 6) { mb_putc(out, ' '); py_emit_expr(out, line + 7, len - 7); }
                mb_puts(out, ";\n");
            } else {
                /* Check for simple assignment: x = expr (not ==, !=, <=, >=, +=, -=) */
                const char *eq = NULL;
                for (size_t k = 0; k < len; k++) {
                    if (line[k] == '=' && (k == 0 || (line[k-1] != '=' && line[k-1] != '!' && line[k-1] != '<' && line[k-1] != '>' && line[k-1] != '+' && line[k-1] != '-' && line[k-1] != '*')) && (k + 1 >= len || line[k+1] != '=')) {
                        eq = line + k;
                        break;
                    }
                }
                if (eq && in_func) {
                    const char *colon = memchr(line, ':', (size_t)(eq - line));
                    size_t lhs_len = (size_t)((colon ? colon : eq) - line);
                    while (lhs_len > 0 && isspace((unsigned char)line[lhs_len - 1])) lhs_len--;
                    bool is_simple_ident = lhs_len > 0 && lhs_len < 64;
                    for (size_t k = 0; k < lhs_len && is_simple_ident; k++) {
                        if (!isalnum((unsigned char)line[k]) && line[k] != '_') is_simple_ident = false;
                    }
                    if (is_simple_ident && colon) {
                        const char *ts = colon + 1;
                        while (ts < eq && isspace((unsigned char)*ts)) ts++;
                        const char *te = ts;
                        while (te < eq && (isalnum((unsigned char)*te) || *te == '_')) te++;
                        const char *ct = py_map_type(ts, (size_t)(te - ts));
                        if (nlocals < 128) {
                            memcpy(locals[nlocals], line, lhs_len);
                            locals[nlocals][lhs_len] = '\0';
                            nlocals++;
                        }
                        mb_printf(out, "%s %.*s = ", ct, (int)lhs_len, line);
                        const char *rhs = eq + 1;
                        while (rhs < line + len && isspace((unsigned char)*rhs)) rhs++;
                        py_emit_expr(out, rhs, (size_t)(line + len - rhs));
                        mb_puts(out, ";\n");
                        continue;
                    }
                    if (is_simple_ident) {
                        bool known = false;
                        for (int l = 0; l < nlocals; l++) {
                            if (strlen(locals[l]) == lhs_len && strncmp(locals[l], line, lhs_len) == 0) {
                                known = true; break;
                            }
                        }
                        if (!known) {
                            mb_puts(out, "int64_t ");
                            if (nlocals < 128) {
                                memcpy(locals[nlocals], line, lhs_len);
                                locals[nlocals][lhs_len] = '\0';
                                nlocals++;
                            }
                        }
                    }
                }
                py_emit_expr(out, line, len);
                mb_puts(out, ";\n");
            }
        }
    }
    while (sp > 0) {
        sp--;
        for (int t = 0; t < sp; t++) mb_puts(out, "    ");
        mb_puts(out, "}\n");
    }
}
