#include "micro_common.h"
#include <ctype.h>
#include <string.h>

/* MicroRust (.rs) -> C99 translator:
 * Supports: fn name(a: i32, b: i32) -> i32 { ... }, let [mut] x [: T] = expr;,
 * for i in a..b { ... }, while cond { ... }, if / else, println!("{}"), return,
 * #[hw] / #[pipeline] attributes. */

static const char *rs_map_type(const char *t, size_t n) {
    return micro_map_scalar_type(t, n, "int64_t");
}

void micro_rust_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0 || (len >= 2 && line[0] == '/' && line[1] == '/')) {
            if (len >= 2 && line[0] == '/' && line[1] == '/') mb_printf(out, "%.*s\n", (int)len, line);
            continue;
        }
        if (len >= 3 && line[0] == '#' && line[1] == '[') {
            const char *rb = memchr(line + 2, ']', len - 2);
            if (rb) micro_emit_hls_directive(out, line + 2, (size_t)(rb - (line + 2)));
            continue;
        }

        if (len > 3 && strncmp(line, "fn ", 3) == 0) {
            const char *lp = memchr(line + 3, '(', len - 3);
            const char *rp = lp ? memchr(lp, ')', (size_t)(line + len - lp)) : NULL;
            if (lp && rp) {
                char fname[64];
                size_t fnlen = (size_t)(lp - (line + 3));
                if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                memcpy(fname, line + 3, fnlen);
                fname[fnlen] = '\0';
                const char *ret_type = (strcmp(fname, "main") == 0) ? "int" : "void";
                const char *arrow = strstr(rp, "->");
                if (arrow && arrow < line + len) {
                    const char *rt = arrow + 2;
                    while (rt < line + len && isspace((unsigned char)*rt)) rt++;
                    const char *re = rt;
                    while (re < line + len && (isalnum((unsigned char)*re) || *re == '_')) re++;
                    ret_type = rs_map_type(rt, (size_t)(re - rt));
                }
                mb_printf(out, "%s %s(", ret_type, fname);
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
                        at = rs_map_type(ts, (size_t)(ap - ts));
                    }
                    if (!first) mb_puts(out, ", ");
                    first = false;
                    mb_printf(out, "%s %.*s", at, (int)alen, an);
                    while (ap < rp && *ap != ',') ap++;
                }
                if (first) mb_puts(out, "void");
                mb_puts(out, ") {\n");
            }
        } else if (len > 4 && strncmp(line, "let ", 4) == 0) {
            const char *vp = line + 4;
            if (strncmp(vp, "mut ", 4) == 0) vp += 4;
            while (vp < line + len && isspace((unsigned char)*vp)) vp++;
            const char *vn = vp;
            while (vp < line + len && (isalnum((unsigned char)*vp) || *vp == '_')) vp++;
            size_t vlen = (size_t)(vp - vn);
            const char *vt = "int64_t";
            while (vp < line + len && isspace((unsigned char)*vp)) vp++;
            if (vp < line + len && *vp == ':') {
                vp++;
                while (vp < line + len && isspace((unsigned char)*vp)) vp++;
                const char *ts = vp;
                while (vp < line + len && (isalnum((unsigned char)*vp) || *vp == '_')) vp++;
                vt = rs_map_type(ts, (size_t)(vp - ts));
            }
            const char *eq = memchr(vp, '=', (size_t)(line + len - vp));
            if (eq) {
                mb_printf(out, "    %s %.*s = %.*s\n", vt, (int)vlen, vn, (int)(line + len - (eq + 1)), eq + 1);
            } else {
                mb_printf(out, "    %s %.*s;\n", vt, (int)vlen, vn);
            }
        } else if (len > 4 && strncmp(line, "for ", 4) == 0) {
            const char *in_kw = strstr(line, " in ");
            const char *dots = in_kw ? strstr(in_kw + 4, "..") : NULL;
            const char *lb = dots ? memchr(dots, '{', (size_t)(line + len - dots)) : NULL;
            if (in_kw && dots && lb) {
                const char *vn = line + 4;
                size_t vlen = (size_t)(in_kw - vn);
                while (vlen > 0 && isspace((unsigned char)vn[vlen - 1])) vlen--;
                const char *s0 = in_kw + 4;
                const char *e0 = dots + 2;
                mb_printf(out, "    for (int64_t %.*s = %.*s; %.*s < %.*s; %.*s++) {\n",
                          (int)vlen, vn, (int)(dots - s0), s0, (int)vlen, vn, (int)(lb - e0), e0, (int)vlen, vn);
            }
        } else if (len > 9 && strncmp(line, "println!(", 9) == 0) {
            const char *comma = memchr(line + 9, ',', len - 9);
            const char *endp = line + len;
            while (endp > line && (endp[-1] == ';' || endp[-1] == ')' || isspace((unsigned char)endp[-1]))) endp--;
            if (comma && comma < endp) {
                mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(endp - (comma + 1)), comma + 1);
            } else {
                mb_printf(out, "    printf(%.*s \"\\n\");\n", (int)(endp - (line + 9)), line + 9);
            }
        } else {
            mb_printf(out, "    %.*s\n", (int)len, line);
        }
    }
}
