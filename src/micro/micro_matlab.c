#include "micro_common.h"
#include <ctype.h>
#include <string.h>

/* MicroMATLAB (.m) -> C99 translator:
 * Supports: % comments, for i = start:end ... end, while cond ... end,
 * if cond / elseif cond / else / end, disp(expr) -> printf,
 * scalar assignments (declared on first use as long long). */

void micro_matlab_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    mb_puts(out, "int main(void) {\n");
    char vars[64][32];
    int nvars = 0;

    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        char lbuf[1024];
        size_t clen = len < sizeof(lbuf) - 1 ? len : sizeof(lbuf) - 1;
        memcpy(lbuf, line, clen);
        lbuf[clen] = '\0';

        if (len == 0) continue;
        if (lbuf[0] == '%') {
            const char *hls = strstr(lbuf + 1, "@hls");
            if (hls) micro_emit_hls_directive(out, hls + 4, strlen(hls + 4));
            continue;
        }
        if (clen > 0 && lbuf[clen - 1] == ';') lbuf[--clen] = '\0';

        if (strcmp(lbuf, "end") == 0) {
            mb_puts(out, "    }\n");
        } else if (strcmp(lbuf, "else") == 0) {
            mb_puts(out, "    } else {\n");
        } else if (strncmp(lbuf, "elseif ", 7) == 0) {
            mb_printf(out, "    } else if (%s) {\n", lbuf + 7);
        } else if (strncmp(lbuf, "if ", 3) == 0) {
            mb_printf(out, "    if (%s) {\n", lbuf + 3);
        } else if (strncmp(lbuf, "while ", 6) == 0) {
            mb_printf(out, "    while (%s) {\n", lbuf + 6);
        } else if (strncmp(lbuf, "for ", 4) == 0) {
            const char *eq = strchr(lbuf + 4, '=');
            const char *colon = eq ? strchr(eq + 1, ':') : NULL;
            if (eq && colon) {
                const char *var = lbuf + 4;
                const char *vend = eq;
                while (vend > var && isspace((unsigned char)vend[-1])) vend--;
                const char *start = eq + 1;
                while (*start && isspace((unsigned char)*start)) start++;
                const char *end = colon + 1;
                while (*end && isspace((unsigned char)*end)) end++;
                mb_printf(out, "    for (long long %.*s = %.*s; %.*s <= %s; %.*s++) {\n",
                          (int)(vend - var), var,
                          (int)(colon - start), start,
                          (int)(vend - var), var,
                          end,
                          (int)(vend - var), var);
            }
        } else if (strncmp(lbuf, "disp(", 5) == 0 && lbuf[clen - 1] == ')') {
            mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(clen - 6), lbuf + 5);
        } else {
            const char *eq = strchr(lbuf, '=');
            if (eq && eq[1] != '=' && eq > lbuf && eq[-1] != '<' && eq[-1] != '>' && eq[-1] != '~') {
                const char *vend = eq;
                while (vend > lbuf && isspace((unsigned char)vend[-1])) vend--;
                char vname[32];
                size_t vnlen = (size_t)(vend - lbuf);
                if (vnlen < sizeof(vname)) {
                    memcpy(vname, lbuf, vnlen);
                    vname[vnlen] = '\0';
                    int seen = 0;
                    for (int i = 0; i < nvars; i++) {
                        if (strcmp(vars[i], vname) == 0) { seen = 1; break; }
                    }
                    if (!seen && nvars < 64) {
                        strcpy(vars[nvars++], vname);
                        const char *rhs = eq + 1;
                        while (*rhs && isspace((unsigned char)*rhs)) rhs++;
                        const char *vtype = "long long";
                        const char *cast_inner = NULL;
                        static const struct { const char *m; const char *c; } casts[] = {
                            {"int8(", "int8_t"}, {"uint8(", "uint8_t"},
                            {"int16(", "int16_t"}, {"uint16(", "uint16_t"},
                            {"int32(", "int32_t"}, {"uint32(", "uint32_t"},
                        };
                        for (size_t ci = 0; ci < sizeof(casts) / sizeof(casts[0]); ci++) {
                            size_t ml = strlen(casts[ci].m);
                            if (strncmp(rhs, casts[ci].m, ml) == 0 && rhs[strlen(rhs) - 1] == ')') {
                                vtype = casts[ci].c;
                                cast_inner = rhs + ml;
                                break;
                            }
                        }
                        if (cast_inner) {
                            mb_printf(out, "    %s %s = (%s)(%.*s);\n", vtype, vname, vtype,
                                      (int)(strlen(cast_inner) - 1), cast_inner);
                        } else {
                            mb_printf(out, "    %s %s;\n", vtype, lbuf);
                        }
                    } else {
                        mb_printf(out, "    %s;\n", lbuf);
                    }
                }
            } else {
                mb_printf(out, "    %s;\n", lbuf);
            }
        }
    }
    mb_puts(out, "    return 0;\n}\n");
}
