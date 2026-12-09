/* ============================================================================
 * CFabric - Native IA-32 ELF32 Relocatable Object Writer
 *
 * Emits an ET_REL / EM_386 object from the machine code already produced by
 * bitstream_x86.c, so beoslite translation units can be compiled one at a
 * time and linked with the ordinary i686-elf-ld.  i386 uses REL (addends are
 * stored in the relocated field), so every relocation writes its addend into
 * the section bytes before the Rel record is emitted.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "cf_elf.h"
#include "object.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- ELF32 structures ------------------------------------------------------ */
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf32Ehdr;

typedef struct {
    uint32_t sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size;
    uint32_t sh_link, sh_info, sh_addralign, sh_entsize;
} Elf32Shdr;

typedef struct {
    uint32_t st_name, st_value, st_size;
    uint8_t  st_info, st_other;
    uint16_t st_shndx;
} Elf32Sym;

typedef struct { uint32_t r_offset, r_info; } Elf32Rel;

enum {
    SEC_NULL = 0, SEC_TEXT, SEC_DATA, SEC_BSS, SEC_RODATA,
    SEC_RELTEXT, SEC_RELDATA, SEC_SYMTAB, SEC_STRTAB, SEC_SHSTRTAB, SEC_GNU_STACK,
    SEC_COUNT
};

#define SHT_REL_       9
#define SHT_NOTE       7
#define SHF_ALLOC_WX   (SHF_ALLOC | SHF_EXECINSTR)
#define SHF_ALLOC_W    (SHF_ALLOC | SHF_WRITE)

#define STT_SECTION_   3
#define STB_LOCAL_     0
#define STB_GLOBAL_    1
#define STB_WEAK_      2

#define R_386_32_      1
#define R_386_PC32_    2

/* --- Small growable buffers ------------------------------------------------ */
typedef struct { uint8_t *p; uint32_t len, cap; } Buf;

static void buf_need(Buf *b, uint32_t extra) {
    if (b->len + extra <= b->cap) return;
    uint32_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) cf_die(0, "ELF32 object: out of memory");
    b->p = p;
    b->cap = cap;
}

static void buf_bytes(Buf *b, const void *src, uint32_t n) {
    buf_need(b, n);
    memcpy(b->p + b->len, src, n);
    b->len += n;
}

static void buf_zeros(Buf *b, uint32_t n) {
    buf_need(b, n);
    memset(b->p + b->len, 0, n);
    b->len += n;
}

static void buf_pad(Buf *b, uint32_t align) {
    while (align > 1 && (b->len & (align - 1))) buf_zeros(b, 1);
}


static uint32_t str_intern(Buf *tab, const char *s) {
    uint32_t off = tab->len;
    buf_bytes(tab, s, (uint32_t)strlen(s) + 1);
    return off;
}

/* --- Symbols --------------------------------------------------------------- */
typedef struct {
    uint32_t name, value, size;
    uint8_t  info, other;
    uint16_t shndx;
} Osym;

static Osym  *s_syms;
static uint32_t s_sym_count, s_sym_cap;
static Buf   s_strtab;

static int sym_add(uint32_t name, uint16_t shndx, uint32_t value, uint32_t size,
                   uint8_t bind, uint8_t type, uint8_t other) {
    if (s_sym_count == s_sym_cap) {
        uint32_t cap = s_sym_cap ? s_sym_cap * 2 : 256;
        Osym *p = realloc(s_syms, (size_t)cap * sizeof(*p));
        if (!p) cf_die(0, "ELF32 object: out of memory");
        s_syms = p;
        s_sym_cap = cap;
    }
    s_syms[s_sym_count] = (Osym){name, value, size, (uint8_t)((bind << 4) | type), other, shndx};
    return (int)s_sym_count++;
}

/* --- Global layout records -------------------------------------------------- */
typedef struct {
    uint32_t data_off, size, value;
    uint16_t shndx;
    int      sym;
} Grec;

typedef struct {
    uint32_t offset;
    uint8_t  kind;
    uint32_t id;
    int64_t  addend;
} Drel;

static Buf  s_data;
static uint32_t s_bss_len;
static Grec *s_grecs;
static uint32_t s_grec_count, s_grec_cap;
static Drel *s_drels;
static uint32_t s_drel_count, s_drel_cap;

static int *s_core_sym;
static int *s_global_sym;
static int *s_extern_sym;

static char s_cur_name[CF_IDENT_SIZE + 2];

static void core_symbol_name(uint32_t id, char *out, size_t cap) {
    const IPCore *core = &g_cf.cores[id];
    if (core->is_static && !core->is_asm) snprintf(out, cap, "cf.static.fn.%u", id);
    else snprintf(out, cap, "%s", core->name);
}

static void global_symbol_name(const GlobalVar *var, char *out, size_t cap) {
    if (var->is_static) snprintf(out, cap, "cf.static.data.%u", (unsigned)(var - g_cf.globals));
    else snprintf(out, cap, "%s", var->name);
}

static void extern_symbol_name(const ExternFn *sym, char *out, size_t cap) {
    const char *spelling = sym->name;
    if (sym->asm_label) spelling = g_cf.str_pool + sym->asm_label - 1;
    snprintf(out, cap, "%s", spelling);
}

static int extern_sym(uint32_t id) {
    if (s_extern_sym[id] >= 0) return s_extern_sym[id];
    const ExternFn *ef = &g_cf.externs[id];
    extern_symbol_name(ef, s_cur_name, sizeof(s_cur_name));
    uint32_t name = str_intern(&s_strtab, s_cur_name);
    int sym = sym_add(name, SHN_UNDEF, 0, 0, ef->weak ? STB_WEAK_ : STB_GLOBAL_,
                      ef->is_var ? STT_OBJECT : STT_FUNC, 0);
    s_extern_sym[id] = sym;
    return sym;
}

/* --- Global data / bss streaming -------------------------------------------- */
static void g_begin(void *ctx, const GlobalVar *var, bool initialized) {
    (void)ctx;
    uint32_t align = var->alignment ? var->alignment : cf_type_align(var->type);
    if (align < 1) align = 1;
    if (s_grec_count == s_grec_cap) {
        uint32_t cap = s_grec_cap ? s_grec_cap * 2 : 128;
        Grec *p = realloc(s_grecs, (size_t)cap * sizeof(*p));
        if (!p) cf_die(0, "ELF32 object: out of memory");
        s_grecs = p;
        s_grec_cap = cap;
    }
    Grec *rec = &s_grecs[s_grec_count++];
    memset(rec, 0, sizeof(*rec));
    rec->data_off = var->data_off;
    rec->size     = var->byte_size;
    rec->sym      = -1;
    if (initialized) {
        buf_pad(&s_data, align);
        rec->shndx = SEC_DATA;
        rec->value = s_data.len;
    } else {
        s_bss_len = (s_bss_len + align - 1) & ~(align - 1);
        rec->shndx = SEC_BSS;
        rec->value = s_bss_len;
        s_bss_len += var->byte_size;
    }
}

static void g_zeros(void *ctx, uint32_t count) { (void)ctx; buf_zeros(&s_data, count); }

static void g_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    (void)ctx;
    buf_bytes(&s_data, bytes, count);
}

static void g_pointer(void *ctx, const GlobalInit *init) {
    (void)ctx;
    if (s_drel_count == s_drel_cap) {
        uint32_t cap = s_drel_cap ? s_drel_cap * 2 : 128;
        Drel *p = realloc(s_drels, (size_t)cap * sizeof(*p));
        if (!p) cf_die(0, "ELF32 object: out of memory");
        s_drels = p;
        s_drel_cap = cap;
    }
    s_drels[s_drel_count++] = (Drel){s_data.len, init->sym_kind, init->sym_id, init->val};
    buf_zeros(&s_data, cf_mem_width(init->mem_kind));
}

static void g_end(void *ctx, const GlobalVar *var) { (void)ctx; (void)var; }
static void g_static_bss(void *ctx, uint32_t size) { (void)ctx; s_bss_len = size; }

/* --- Relocation builders ---------------------------------------------------- */
static Elf32Rel *s_text_rels;
static uint32_t s_text_rel_count, s_text_rel_cap;
static Elf32Rel *s_data_rels;
static uint32_t s_data_rel_count, s_data_rel_cap;

static void rel_add(Elf32Rel **list, uint32_t *count, uint32_t *cap,
                    uint32_t offset, uint32_t sym, uint32_t type) {
    if (*count == *cap) {
        uint32_t c = *cap ? *cap * 2 : 128;
        Elf32Rel *p = realloc(*list, (size_t)c * sizeof(*p));
        if (!p) cf_die(0, "ELF32 object: out of memory");
        *list = p;
        *cap = c;
    }
    (*list)[(*count)++] = (Elf32Rel){offset, ((uint32_t)sym << 8) | type};
}

static void put_addend(uint8_t *at, int64_t addend) {
    uint32_t v = (uint32_t)addend;
    memcpy(at, &v, 4);
}

/* Find the global record containing a data-arena offset. */
static Grec *grec_at(uint32_t off) {
    Grec *best = NULL;
    for (uint32_t i = 0; i < s_grec_count; i++) {
        Grec *r = &s_grecs[i];
        if (off >= r->data_off && off - r->data_off < r->size) {
            if (!best || r->data_off > best->data_off) best = r;
        }
    }
    return best;
}

static int core_symbol(uint32_t id) { return s_core_sym[id]; }
static int global_symbol(uint32_t id) {
    id = cf_global_definition(id);
    return s_global_sym[id];
}

/* --- Writer ---------------------------------------------------------------- */
bool cf_elf32_x86_write(FILE *out) {
    uint32_t core_count = g_cf.core_count;
    uint32_t global_count = g_cf.global_count;
    uint32_t extern_count = g_cf.extern_count;

    s_core_sym   = malloc((core_count ? core_count : 1) * sizeof(int));
    s_global_sym = malloc((global_count ? global_count : 1) * sizeof(int));
    s_extern_sym = malloc((extern_count ? extern_count : 1) * sizeof(int));
    if (!s_core_sym || !s_global_sym || !s_extern_sym) cf_die(0, "ELF32 object: out of memory");
    for (uint32_t i = 0; i < core_count; i++) s_core_sym[i] = -1;
    for (uint32_t i = 0; i < global_count; i++) s_global_sym[i] = -1;
    for (uint32_t i = 0; i < extern_count; i++) s_extern_sym[i] = -1;

    /* 1. Stream globals into the .data and .bss images. */
    CfObjectGlobals writer = { g_begin, g_zeros, g_bytes, g_pointer, g_end, g_static_bss };
    if (!cf_object_write_globals(NULL, &writer)) return false;

    /* 2. Section symbols (locals come first). */
    buf_bytes(&s_strtab, "", 1);
    int sec_sym[SEC_COUNT] = {0};
    static const struct { int sec; const char *name; } sec_syms[] = {
        { SEC_TEXT, ".text" }, { SEC_DATA, ".data" }, { SEC_BSS, ".bss" }, { SEC_RODATA, ".rodata" },
    };
    for (unsigned i = 0; i < sizeof(sec_syms) / sizeof(sec_syms[0]); i++)
        sec_sym[sec_syms[i].sec] = sym_add(str_intern(&s_strtab, sec_syms[i].name),
                                          (uint16_t)sec_syms[i].sec, 0, 0, STB_LOCAL_, STT_SECTION_, 0);

    /* 3. Symbols, all locals before any global: static functions, static
     * objects, then global functions, global objects. */
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t c = 0; c < core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (!cf_core_has_body(core)) continue;
            bool local = core->is_static || core->is_asm;
            if ((pass == 0) != local) continue;
            uint32_t end = g_cf.jit_len;
            for (uint32_t o = 0; o < core_count; o++) {
                IPCore *other = &g_cf.cores[o];
                if (!cf_core_has_body(other)) continue;
                if (other->jit_offset > core->jit_offset && other->jit_offset < end)
                    end = other->jit_offset;
            }
            core_symbol_name(c, s_cur_name, sizeof(s_cur_name));
            uint32_t name = str_intern(&s_strtab, s_cur_name);
            uint8_t bind = core->weak ? STB_WEAK_ : (local ? STB_LOCAL_ : STB_GLOBAL_);
            s_core_sym[c] = sym_add(name, SEC_TEXT, core->jit_offset,
                                    end > core->jit_offset ? end - core->jit_offset : 0,
                                    bind, STT_FUNC, (uint8_t)core->visibility);
        }
        /* All locals (functions and objects) must precede the first global. */
        for (uint32_t i = 0; i < global_count; i++) {
            GlobalVar *var = &g_cf.globals[i];
            if (var->replacement) continue;
            bool local = var->is_static;
            if ((pass == 0) != local) continue;
            Grec *rec = NULL;
            for (uint32_t r = 0; r < s_grec_count; r++)
                if (s_grecs[r].data_off == var->data_off && s_grecs[r].size == var->byte_size)
                    rec = &s_grecs[r];
            if (!rec) continue; /* not emitted (replacement / empty) */
            if (var->thread_local)
                cf_die(0, "IA-32 ELF32 object: thread-local '%s' is not implemented yet", var->name);
            global_symbol_name(var, s_cur_name, sizeof(s_cur_name));
            uint32_t name = str_intern(&s_strtab, s_cur_name);
            uint8_t bind = var->weak ? STB_WEAK_ : (local ? STB_LOCAL_ : STB_GLOBAL_);
            s_global_sym[i] = sym_add(name, rec->shndx, rec->value, var->byte_size, bind,
                                     STT_OBJECT, (uint8_t)var->visibility);
            rec->sym = s_global_sym[i];
        }
    }
    uint32_t first_global = 0;
    for (uint32_t i = 0; i < s_sym_count; i++)
        if ((s_syms[i].info >> 4) != STB_LOCAL_) { first_global = i; break; }

    /* 5. Text relocations from the backend fixups.  The JIT slab is already
     * execute-only here, so REL addends go into a private copy of .text. */
    uint8_t *text = malloc(g_cf.jit_len ? g_cf.jit_len : 1u);
    if (!text) cf_die(0, "ELF32 object: out of memory");
    memcpy(text, g_cf.jit_buf, g_cf.jit_len);
    uint32_t nfix = cf_x86_fixup_count();
    for (uint32_t f = 0; f < nfix; f++) {
        uint32_t off, kind, target;
        cf_x86_fixup_get(f, &off, &kind, &target);
        int sym = -1;
        uint32_t type = R_386_32_;
        int64_t addend = 0;
        switch (kind) {
        case CF_X86_FIX_LBL_REL32:
            continue; /* resolved inside the backend */
        case CF_X86_FIX_CORE_REL32:
            sym = core_symbol(target); type = R_386_PC32_; addend = -4;
            break;
        case CF_X86_FIX_EXTERN_REL32:
            sym = extern_sym(target); type = R_386_PC32_; addend = -4;
            break;
        case CF_X86_FIX_ABS_DATA: {
            Grec *rec = grec_at(target);
            if (!rec || rec->sym < 0) cf_die(0, "ELF32 object: no global for data offset %u", target);
            sym = rec->sym; addend = (int32_t)(target - rec->data_off);
            break;
        }
        case CF_X86_FIX_ABS_STRING:
            sym = sec_sym[SEC_RODATA]; addend = target;
            break;
        case CF_X86_FIX_ABS_CORE:
            sym = core_symbol(target);
            break;
        case CF_X86_FIX_ABS_EXTERN:
            sym = extern_sym(target);
            break;
        case CF_X86_FIX_LBL_ABS32:
            sym = sec_sym[SEC_TEXT]; addend = cf_x86_label_offset(target);
            break;
        default:
            cf_die(0, "ELF32 object: unknown IA-32 fixup %u", kind);
        }
        if (off + 4u > g_cf.jit_len) cf_die(0, "ELF32 object: fixup at %u outside text (%u)", off, g_cf.jit_len);
        put_addend(text + off, addend);
        rel_add(&s_text_rels, &s_text_rel_count, &s_text_rel_cap, off, (uint32_t)sym, type);
    }

    /* 6. Data relocations from symbolic initializers. */
    for (uint32_t i = 0; i < s_drel_count; i++) {
        Drel *d = &s_drels[i];
        int sym = -1;
        int64_t addend = d->addend;
        switch (d->kind) {
        case INIT_CORE:
            sym = core_symbol(d->id);
            break;
        case INIT_GLOBAL:
            sym = global_symbol(d->id);
            break;
        case INIT_EXTERN:
            sym = extern_sym(d->id);
            break;
        case INIT_STRING:
            sym = sec_sym[SEC_RODATA];
            break;
        case INIT_LABEL: {
            uint32_t label = cf_x86_label_offset(d->id);
            uint32_t owner = UINT32_MAX;
            for (uint32_t c = 0; c < core_count; c++)
                if (g_cf.cores[c].is_defined && g_cf.cores[c].jit_offset <= label) owner = c;
            if (owner == UINT32_MAX) cf_die(0, "ELF32 object: label outside a function");
            sym = core_symbol(owner);
            addend += (int64_t)label - (int64_t)g_cf.cores[owner].jit_offset;
            break;
        }
        default:
            cf_die(0, "ELF32 object: invalid symbolic initializer");
        }
        if (sym < 0) cf_die(0, "ELF32 object: unresolved initializer symbol");
        if (!s_data.p || d->offset + 4u > s_data.len)
            cf_die(0, "ELF32 object: data relocation at %u outside .data (%u)", d->offset, s_data.len);
        put_addend(s_data.p + d->offset, addend);
        rel_add(&s_data_rels, &s_data_rel_count, &s_data_rel_cap, d->offset, (uint32_t)sym, R_386_32_);
    }

    /* 7. Section name table. */
    Buf shstr = {0};
    buf_bytes(&shstr, "", 1);
    uint32_t sn_text  = str_intern(&shstr, ".text");
    uint32_t sn_data  = str_intern(&shstr, ".data");
    uint32_t sn_bss   = str_intern(&shstr, ".bss");
    uint32_t sn_ro    = str_intern(&shstr, ".rodata");
    uint32_t sn_rt    = str_intern(&shstr, ".rel.text");
    uint32_t sn_rd    = str_intern(&shstr, ".rel.data");
    uint32_t sn_sym   = str_intern(&shstr, ".symtab");
    uint32_t sn_str   = str_intern(&shstr, ".strtab");
    uint32_t sn_shstr = str_intern(&shstr, ".shstrtab");
    uint32_t sn_note  = str_intern(&shstr, ".note.GNU-stack");

    /* 8. Lay out file contents. */
    uint32_t off = sizeof(Elf32Ehdr);
    uint32_t o_text = off;      off += (uint32_t)g_cf.jit_len; off = (off + 3) & ~3u;
    uint32_t o_reltext = off;   off += s_text_rel_count * (uint32_t)sizeof(Elf32Rel);
    uint32_t o_data = off;      off += s_data.len; off = (off + 3) & ~3u;
    uint32_t o_reldata = off;   off += s_data_rel_count * (uint32_t)sizeof(Elf32Rel);
    uint32_t o_rodata = off;    off += g_cf.str_used;
    uint32_t o_bss = off;
    uint32_t o_symtab = off;    off += s_sym_count * (uint32_t)sizeof(Elf32Sym); off = (off + 3) & ~3u;
    uint32_t o_strtab = off;    off += s_strtab.len;
    uint32_t o_shstrtab = off;  off += shstr.len;
    uint32_t o_note = off;

    Elf32Shdr sh[SEC_COUNT];
    memset(sh, 0, sizeof(sh));
    sh[SEC_TEXT] = (Elf32Shdr){sn_text, SHT_PROGBITS, SHF_ALLOC_WX, 0, o_text, (uint32_t)g_cf.jit_len, 0, 0, 16, 0};
    sh[SEC_DATA] = (Elf32Shdr){sn_data, SHT_PROGBITS, SHF_ALLOC_W, 0, o_data, s_data.len, 0, 0, 16, 0};
    sh[SEC_BSS]  = (Elf32Shdr){sn_bss, SHT_NOBITS, SHF_ALLOC_W, 0, o_bss, s_bss_len, 0, 0, 16, 0};
    sh[SEC_RODATA] = (Elf32Shdr){sn_ro, SHT_PROGBITS, SHF_ALLOC, 0, o_rodata, g_cf.str_used, 0, 0, 1, 0};
    sh[SEC_RELTEXT] = (Elf32Shdr){sn_rt, SHT_REL_, 0, 0, o_reltext, s_text_rel_count * (uint32_t)sizeof(Elf32Rel),
                                  SEC_SYMTAB, SEC_TEXT, 4, (uint32_t)sizeof(Elf32Rel)};
    sh[SEC_RELDATA] = (Elf32Shdr){sn_rd, SHT_REL_, 0, 0, o_reldata, s_data_rel_count * (uint32_t)sizeof(Elf32Rel),
                                  SEC_SYMTAB, SEC_DATA, 4, (uint32_t)sizeof(Elf32Rel)};
    sh[SEC_SYMTAB] = (Elf32Shdr){sn_sym, 2 /*SHT_SYMTAB*/, 0, 0, o_symtab,
                                 s_sym_count * (uint32_t)sizeof(Elf32Sym), SEC_STRTAB, first_global,
                                 4, (uint32_t)sizeof(Elf32Sym)};
    sh[SEC_STRTAB] = (Elf32Shdr){sn_str, 3 /*SHT_STRTAB*/, 0, 0, o_strtab, s_strtab.len, 0, 0, 1, 0};
    sh[SEC_SHSTRTAB] = (Elf32Shdr){sn_shstr, 3, 0, 0, o_shstrtab, shstr.len, 0, 0, 1, 0};
    sh[SEC_GNU_STACK] = (Elf32Shdr){sn_note, SHT_PROGBITS, 0, 0, o_note, 0, 0, 0, 1, 0};

    uint32_t shoff = (off + 3) & ~3u;

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1; /* ELFCLASS32 */
    eh.e_ident[5] = 1; /* ELFDATA2LSB */
    eh.e_ident[6] = 1; /* EV_CURRENT */
    eh.e_type = 1;    /* ET_REL */
    eh.e_machine = 3; /* EM_386 */
    eh.e_version = 1;
    eh.e_shoff = shoff;
    eh.e_ehsize = sizeof(Elf32Ehdr);
    eh.e_shentsize = sizeof(Elf32Shdr);
    eh.e_shnum = SEC_COUNT;
    eh.e_shstrndx = SEC_SHSTRTAB;

    if (fwrite(&eh, 1, sizeof(eh), out) != sizeof(eh)) return false;
    if (fwrite(text, 1, g_cf.jit_len, out) != g_cf.jit_len) return false;
    cf_write_zeros(out, o_reltext - (o_text + g_cf.jit_len));
    fwrite(s_text_rels, sizeof(Elf32Rel), s_text_rel_count, out);
    fwrite(s_data.p, 1, s_data.len, out);
    cf_write_zeros(out, o_reldata - (o_data + s_data.len));
    fwrite(s_data_rels, sizeof(Elf32Rel), s_data_rel_count, out);
    fwrite(g_cf.str_pool, 1, g_cf.str_used, out);
    fwrite(s_syms, sizeof(Elf32Sym), s_sym_count, out);
    cf_write_zeros(out, o_strtab - (o_symtab + s_sym_count * sizeof(Elf32Sym)));
    fwrite(s_strtab.p, 1, s_strtab.len, out);
    fwrite(shstr.p, 1, shstr.len, out);
    cf_write_zeros(out, shoff - (o_shstrtab + shstr.len));
    fwrite(sh, sizeof(Elf32Shdr), SEC_COUNT, out);
    return !ferror(out);
}
