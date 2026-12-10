/* ============================================================================
 * CFabric - Universal linker: static ELF32/ELF64 executable writer
 *
 * Emits an ET_EXEC image with two PT_LOAD segments (RX text and RW data+bss),
 * a symbol table for debugging, and section headers.  The target's ELF class
 * and machine come from the CfLinkTarget descriptor.
 * ========================================================================== */
#include "link.h"
#include "link_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t align_up(uint64_t v, uint64_t a) {
    return (a > 1) ? (v + a - 1) & ~(a - 1) : v;
}

/* --- Growable byte buffer -------------------------------------------------- */
typedef struct { uint8_t *p; size_t len, cap; } Buf;
static bool buf_need(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < b->len + extra) cap *= 2;
    uint8_t *np = realloc(b->p, cap);
    if (!np) return false;
    b->p = np; b->cap = cap;
    return true;
}
static bool buf_bytes(Buf *b, const void *src, size_t n) {
    if (!buf_need(b, n)) return false;
    if (n) memcpy(b->p + b->len, src, n);
    b->len += n;
    return true;
}
static bool buf_zeros(Buf *b, size_t n) {
    if (!buf_need(b, n)) return false;
    memset(b->p + b->len, 0, n);
    b->len += n;
    return true;
}
static bool buf_str(Buf *b, const char *s) { return buf_bytes(b, s, strlen(s) + 1); }

/* --- Little-endian field writers ------------------------------------------ */
static bool f16(FILE *f, uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; return fwrite(b, 1, 2, f) == 2; }
static bool f32(FILE *f, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    return fwrite(b, 1, 4, f) == 4;
}
static bool f64(FILE *f, uint64_t v) { return f32(f, (uint32_t)v) && f32(f, (uint32_t)(v >> 32)); }
static bool fpad(FILE *f, uint64_t *cur, uint64_t target) {
    while (*cur < target) { if (fputc(0, f) == EOF) return false; (*cur)++; }
    return true;
}

static uint16_t sec_for_addr(const CfLinkImage *img, uint64_t a) {
    if (a >= img->text_addr && a < img->text_addr + img->text_size) return 1;
    if (img->data_file_size && a >= img->data_addr && a < img->data_addr + img->data_file_size) return 2;
    if (img->bss_size && a >= img->bss_addr && a < img->bss_addr + img->bss_size) return 3;
    if (a == 0) return 0;
    return 0xfff1; /* SHN_ABS */
}

bool cf_link_write_elf_image(const CfLinkImage *img, const char *out_path,
                             char *err, size_t errcap) {
    const CfLinkTarget *t = img->target;
    bool is64 = t->is64;
    uint32_t ehsize    = is64 ? 64u : 52u;
    uint32_t phentsize = is64 ? 56u : 32u;
    uint32_t shentsize = is64 ? 64u : 40u;
    uint32_t nph = 2;
    uint32_t nsections = 7;

    /* String tables and symbol table first, so their sizes are known. */
    Buf strtab = {0}, shstr = {0}, symtab = {0};
    uint32_t *name_off = calloc(img->nsyms ? img->nsyms : 1, sizeof(*name_off));
    if (!name_off) { snprintf(err, errcap, "link: out of memory"); return false; }
    buf_str(&strtab, "");
    buf_str(&shstr, "");
    /* shstrtab: index order must match section header indices. */
    buf_str(&shstr, ".text");
    buf_str(&shstr, ".data");
    buf_str(&shstr, ".bss");
    buf_str(&shstr, ".symtab");
    buf_str(&shstr, ".strtab");
    buf_str(&shstr, ".shstrtab");

    /* Null symbol. */
    if (is64) { for (int i = 0; i < 24; i++) buf_zeros(&symtab, 1); }
    else      { for (int i = 0; i < 16; i++) buf_zeros(&symtab, 1); }

    uint32_t first_global = 0;
    /* Locals first (the outs array is already ordered locals-then-globals). */
    uint32_t nlocals = 0;
    for (uint32_t i = 0; i < img->nsyms; i++) if (img->syms[i].bind == CF_LINK_LOCAL) nlocals++;
    first_global = 1 + nlocals;

    for (uint32_t i = 0; i < img->nsyms; i++) {
        const CfLinkOutSym *s = &img->syms[i];
        name_off[i] = (uint32_t)strtab.len;
        if (!buf_str(&strtab, s->name)) { snprintf(err, errcap, "link: out of memory"); goto fail; }
        uint8_t info = (uint8_t)((s->bind << 4) | (s->type & 0xf));
        uint16_t shndx = sec_for_addr(img, s->addr);
        if (is64) {
            if (!buf_need(&symtab, 24)) goto oom;
            uint8_t e[24] = {0};
            memcpy(e, &name_off[i], 4);
            e[4] = info;
            e[6] = (uint8_t)shndx; e[7] = (uint8_t)(shndx >> 8);
            memcpy(e + 8, &s->addr, 8);
            memcpy(e + 16, &s->size, 8);
            buf_bytes(&symtab, e, 24);
        } else {
            uint32_t v32 = (uint32_t)s->addr, sz32 = (uint32_t)s->size;
            if (!buf_need(&symtab, 16)) goto oom;
            uint8_t e[16] = {0};
            memcpy(e, &name_off[i], 4);
            memcpy(e + 4, &v32, 4);
            memcpy(e + 8, &sz32, 4);
            e[12] = info;
            e[14] = (uint8_t)shndx; e[15] = (uint8_t)(shndx >> 8);
            buf_bytes(&symtab, e, 16);
        }
    }
    free(name_off);
    name_off = NULL;

    /* File layout. */
    uint64_t text_off = align_up(ehsize + (uint64_t)nph * phentsize, 0x1000);
    uint64_t data_off = align_up(text_off + img->text_size, 0x1000);
    uint64_t cur = data_off + img->data_file_size;
    uint64_t strtab_off = cur;  cur += strtab.len;
    uint64_t symtab_off = align_up(cur, is64 ? 8 : 4); cur = symtab_off + symtab.len;
    uint64_t shstr_off = cur;   cur += shstr.len;
    uint64_t shoff = align_up(cur, is64 ? 8 : 4);

    FILE *f = fopen(out_path, "wb");
    if (!f) { snprintf(err, errcap, "link: cannot open '%s' for writing", out_path); goto fail; }
    uint64_t pos = 0;
    bool ok = true;

    /* ELF header. */
    uint8_t ident[16] = {0x7f, 'E', 'L', 'F', is64 ? 2 : 1, 1, 1, 0};
    ok = ok && fwrite(ident, 1, 16, f) == 16; pos = 16;
    ok = ok && f16(f, 2);                       pos += 2;  /* ET_EXEC */
    ok = ok && f16(f, t->machine);              pos += 2;
    ok = ok && f32(f, 1);                       pos += 4;  /* e_version */
    ok = ok && (is64 ? f64(f, img->entry) : f32(f, (uint32_t)img->entry)); pos += is64 ? 8 : 4;
    ok = ok && (is64 ? f64(f, ehsize) : f32(f, ehsize)); pos += is64 ? 8 : 4;  /* e_phoff */
    ok = ok && (is64 ? f64(f, shoff) : f32(f, (uint32_t)shoff)); pos += is64 ? 8 : 4; /* e_shoff */
    ok = ok && f32(f, 0);                       pos += 4;  /* e_flags */
    ok = ok && f16(f, (uint16_t)ehsize);        pos += 2;
    ok = ok && f16(f, (uint16_t)phentsize);     pos += 2;
    ok = ok && f16(f, (uint16_t)nph);           pos += 2;
    ok = ok && f16(f, (uint16_t)shentsize);     pos += 2;
    ok = ok && f16(f, (uint16_t)nsections);     pos += 2;
    ok = ok && f16(f, 6);                       pos += 2;  /* e_shstrndx */

    /* Program headers: RX text, RW data+bss. */
    uint64_t data_memsz = (img->bss_size ? (img->bss_addr + img->bss_size) : (img->data_addr + img->data_file_size)) - img->data_addr;
    if (is64) {
        ok = ok && f32(f, 1); ok = ok && f32(f, 5);          /* PT_LOAD, R|X */
        ok = ok && f64(f, text_off); ok = ok && f64(f, img->text_addr); ok = ok && f64(f, img->text_addr);
        ok = ok && f64(f, img->text_size); ok = ok && f64(f, img->text_size); ok = ok && f64(f, 0x1000);
        pos += 56;
        ok = ok && f32(f, 1); ok = ok && f32(f, 6);          /* PT_LOAD, R|W */
        ok = ok && f64(f, data_off); ok = ok && f64(f, img->data_addr); ok = ok && f64(f, img->data_addr);
        ok = ok && f64(f, img->data_file_size); ok = ok && f64(f, data_memsz); ok = ok && f64(f, 0x1000);
        pos += 56;
    } else {
        ok = ok && f32(f, 1); ok = ok && f32(f, (uint32_t)text_off);
        ok = ok && f32(f, (uint32_t)img->text_addr); ok = ok && f32(f, (uint32_t)img->text_addr);
        ok = ok && f32(f, (uint32_t)img->text_size); ok = ok && f32(f, (uint32_t)img->text_size);
        ok = ok && f32(f, 5); ok = ok && f32(f, 0x1000);
        pos += 32;
        ok = ok && f32(f, 1); ok = ok && f32(f, (uint32_t)data_off);
        ok = ok && f32(f, (uint32_t)img->data_addr); ok = ok && f32(f, (uint32_t)img->data_addr);
        ok = ok && f32(f, (uint32_t)img->data_file_size); ok = ok && f32(f, (uint32_t)data_memsz);
        ok = ok && f32(f, 6); ok = ok && f32(f, 0x1000);
        pos += 32;
    }

    /* Segment contents. */
    ok = ok && fpad(f, &pos, text_off);
    if (img->text_size) { ok = ok && fwrite(img->text, 1, (size_t)img->text_size, f) == img->text_size; pos += img->text_size; }
    ok = ok && fpad(f, &pos, data_off);
    if (img->data_file_size) { ok = ok && fwrite(img->data, 1, (size_t)img->data_file_size, f) == img->data_file_size; pos += img->data_file_size; }
    if (strtab.len) { ok = ok && fwrite(strtab.p, 1, strtab.len, f) == strtab.len; pos += strtab.len; }
    ok = ok && fpad(f, &pos, symtab_off);
    if (symtab.len) { ok = ok && fwrite(symtab.p, 1, symtab.len, f) == symtab.len; pos += symtab.len; }
    if (shstr.len) { ok = ok && fwrite(shstr.p, 1, shstr.len, f) == shstr.len; pos += shstr.len; }
    ok = ok && fpad(f, &pos, shoff);

    /* Section headers. */
    #define SH32(name, type, flags, addr, off, size, link, info, align, ent) \
        do { ok = ok && f32(f,(name)); ok = ok && f32(f,(type)); ok = ok && f32(f,(flags)); \
             ok = ok && f32(f,(addr)); ok = ok && f32(f,(off)); ok = ok && f32(f,(size)); \
             ok = ok && f32(f,(link)); ok = ok && f32(f,(info)); ok = ok && f32(f,(align)); \
             ok = ok && f32(f,(ent)); } while (0)
    #define SH64(name, type, flags, addr, off, size, link, info, align, ent) \
        do { ok = ok && f32(f,(name)); ok = ok && f32(f,(type)); ok = ok && f64(f,(flags)); \
             ok = ok && f64(f,(addr)); ok = ok && f64(f,(off)); ok = ok && f64(f,(size)); \
             ok = ok && f32(f,(link)); ok = ok && f32(f,(info)); ok = ok && f64(f,(align)); \
             ok = ok && f64(f,(ent)); } while (0)
    uint32_t n_text = 1, n_data = 7, n_bss = 13, n_sym = 19, n_str = 26, n_shstr = 34;
    if (is64) {
        SH64(0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        SH64(n_text, 1, 0x6, img->text_addr, text_off, img->text_size, 0, 0, 16, 0);
        SH64(n_data, 1, 0x3, img->data_addr, data_off, img->data_file_size, 0, 0, 16, 0);
        SH64(n_bss, 8, 0x3, img->bss_addr, data_off + img->data_file_size, img->bss_size, 0, 0, 16, 0);
        SH64(n_sym, 2, 0, 0, symtab_off, symtab.len, 5, first_global, 8, 24);
        SH64(n_str, 3, 0, 0, strtab_off, strtab.len, 0, 0, 1, 0);
        SH64(n_shstr, 3, 0, 0, shstr_off, shstr.len, 0, 0, 1, 0);
    } else {
        SH32(0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        SH32(n_text, 1, 0x6, img->text_addr, text_off, img->text_size, 0, 0, 16, 0);
        SH32(n_data, 1, 0x3, img->data_addr, data_off, img->data_file_size, 0, 0, 16, 0);
        SH32(n_bss, 8, 0x3, img->bss_addr, data_off + img->data_file_size, img->bss_size, 0, 0, 16, 0);
        SH32(n_sym, 2, 0, 0, symtab_off, symtab.len, 5, first_global, 4, 16);
        SH32(n_str, 3, 0, 0, strtab_off, strtab.len, 0, 0, 1, 0);
        SH32(n_shstr, 3, 0, 0, shstr_off, shstr.len, 0, 0, 1, 0);
    }
    #undef SH32
    #undef SH64
    if (!ok) { snprintf(err, errcap, "link: write error on '%s'", out_path); }
    if (fclose(f) != 0) ok = false;
    free(strtab.p); free(shstr.p); free(symtab.p);
    return ok;

oom:
    snprintf(err, errcap, "link: out of memory");
fail:
    free(name_off);
    free(strtab.p); free(shstr.p); free(symtab.p);
    return false;
}
