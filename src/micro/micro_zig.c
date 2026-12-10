#include "micro_common.h"
#include <ctype.h>
#include <string.h>

/* MicroZig (.zig) -> C99 translator:
 * Supports: const std = @import("std"); stripping, pub fn main() void -> int main(void),
 * var/const name: type = val; -> long long name = val;,
 * while (cond) : (step) { ... } -> for (; cond; step) { ... },
 * std.debug.print("{d}\n", .{expr}); -> printf("%lld\n", (long long)(expr)); */

void micro_zig_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        char lbuf[1024];
        size_t clen = len < sizeof(lbuf) - 1 ? len : sizeof(lbuf) - 1;
        memcpy(lbuf, line, clen);
        lbuf[clen] = '\0';

        if (len == 0 || strstr(lbuf, "@import(") != NULL) {
            continue;
        }
        if (strncmp(lbuf, "//", 2) == 0) {
            const char *hls = strstr(lbuf + 2, "@hls");
            if (hls) {
                micro_emit_hls_directive(out, hls + 4, strlen(hls + 4));
            }
            continue;
        }
        if (strncmp(lbuf, "pub fn main()", 13) == 0 || strncmp(lbuf, "fn main()", 9) == 0) {
            mb_puts(out, "int main(void) {\n");
        } else if (strncmp(lbuf, "pub fn ", 7) == 0 || strncmp(lbuf, "fn ", 3) == 0) {
            const char *fn_start = (strncmp(lbuf, "pub fn ", 7) == 0) ? lbuf + 7 : lbuf + 3;
            const char *lp = strchr(fn_start, '(');
            const char *rp = lp ? strchr(lp, ')') : NULL;
            const char *lb = rp ? strchr(rp, '{') : NULL;
            if (lp && rp && lb) {
                const char *rt = rp + 1;
                while (rt < lb && isspace((unsigned char)*rt)) rt++;
                const char *re = lb;
                while (re > rt && isspace((unsigned char)re[-1])) re--;
                const char *ret_c = (re > rt) ? micro_map_scalar_type(rt, (size_t)(re - rt), "int64_t") : "void";
                mb_printf(out, "%s %.*s(", ret_c, (int)(lp - fn_start), fn_start);
                const char *ap = lp + 1;
                bool first = true;
                while (ap < rp) {
                    while (ap < rp && (isspace((unsigned char)*ap) || *ap == ',')) ap++;
                    if (ap >= rp) break;
                    const char *an = ap;
                    while (ap < rp && (isalnum((unsigned char)*ap) || *ap == '_')) ap++;
                    size_t alen = (size_t)(ap - an);
                    const char *at = "int64_t";
                    while (ap < rp && isspace((unsigned char)*ap)) ap++;
                    if (ap < rp && *ap == ':') {
                        ap++;
                        while (ap < rp && isspace((unsigned char)*ap)) ap++;
                        const char *ts = ap;
                        while (ap < rp && (isalnum((unsigned char)*ap) || *ap == '_')) ap++;
                        at = micro_map_scalar_type(ts, (size_t)(ap - ts), "int64_t");
                    }
                    if (!first) mb_puts(out, ", ");
                    first = false;
                    mb_printf(out, "%s %.*s", at, (int)alen, an);
                    while (ap < rp && *ap != ',') ap++;
                }
                if (first) mb_puts(out, "void");
                mb_puts(out, ") {\n");
            } else {
                mb_printf(out, "%s\n", lbuf);
            }
        } else if (strncmp(lbuf, "var ", 4) == 0 || strncmp(lbuf, "const ", 6) == 0) {
            const char *rest = (strncmp(lbuf, "var ", 4) == 0) ? lbuf + 4 : lbuf + 6;
            const char *colon = strchr(rest, ':');
            const char *eq = strchr(rest, '=');
            if (colon && eq && colon < eq) {
                const char *nend = colon;
                while (nend > rest && isspace((unsigned char)nend[-1])) nend--;
                const char *ts = colon + 1;
                while (ts < eq && isspace((unsigned char)*ts)) ts++;
                const char *te = ts;
                while (te < eq && (isalnum((unsigned char)*te) || *te == '_')) te++;
                const char *ct = micro_map_scalar_type(ts, (size_t)(te - ts), "long long");
                const char *rhs = eq + 1;
                while (*rhs && isspace((unsigned char)*rhs)) rhs++;
                mb_printf(out, "    %s %.*s = %s\n", ct, (int)(nend - rest), rest, rhs);
            } else if (colon && !eq) {
                const char *nend = colon;
                while (nend > rest && isspace((unsigned char)nend[-1])) nend--;
                const char *ts = colon + 1;
                while (*ts && isspace((unsigned char)*ts)) ts++;
                const char *te = ts;
                while (*te && (isalnum((unsigned char)*te) || *te == '_')) te++;
                const char *ct = micro_map_scalar_type(ts, (size_t)(te - ts), "long long");
                mb_printf(out, "    %s %.*s;\n", ct, (int)(nend - rest), rest);
            } else {
                mb_printf(out, "    long long %s\n", rest);
            }
        } else if (strncmp(lbuf, "while (", 7) == 0 && strstr(lbuf, ") : (") != NULL) {
            const char *cond_start = lbuf + 7;
            const char *sep = strstr(cond_start, ") : (");
            const char *step_start = sep + 5;
            const char *step_end = strchr(step_start, ')');
            if (sep && step_end) {
                mb_printf(out, "    for (; %.*s; %.*s) {\n",
                          (int)(sep - cond_start), cond_start,
                          (int)(step_end - step_start), step_start);
            } else {
                mb_printf(out, "%s\n", lbuf);
            }
        } else if (strstr(lbuf, "std.debug.print(") != NULL) {
            const char *dot_brace = strstr(lbuf, ".{");
            if (dot_brace) {
                const char *arg = dot_brace + 2;
                while (*arg && isspace((unsigned char)*arg)) arg++;
                const char *endp = strchr(arg, '}');
                if (endp) {
                    while (endp > arg && isspace((unsigned char)endp[-1])) endp--;
                    mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(endp - arg), arg);
                }
            }
        } else {
            mb_printf(out, "%s\n", lbuf);
        }
    }
}
