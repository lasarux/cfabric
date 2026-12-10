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
/* Dynamic section indices for .data/.bss, filled in before globals stream. */
static uint16_t s_sec_data, s_sec_bss;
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
        rec->shndx = s_sec_data;
        rec->value = s_data.len;
    } else {
        s_bss_len = (s_bss_len + align - 1) & ~(align - 1);
        rec->shndx = s_sec_bss;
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

    /* Symbol index 0 is reserved by the ELF spec and must be the null
     * symbol.  Without this stub the section symbols start at index 0, and
     * GNU ld resolves any relocation against index 0 to the null symbol:
     * --gc-sections then sees no reference at all, collects .rodata, and
     * every string literal resolves to address 0. */
    sym_add(0, 0, 0, 0, STB_LOCAL_, 0, 0);

    /* 0. Section indices are assigned before anything refers to them: one
     * executable section per function, then .data, .bss and .rodata. */
    {
        uint32_t bodies = 0;
        for (uint32_t c = 0; c < core_count; c++)
            if (cf_core_has_body(&g_cf.cores[c])) bodies++;
        s_sec_data = (uint16_t)(1 + bodies);
        s_sec_bss  = (uint16_t)(s_sec_data + 1);
    }

    /* 1. Stream globals into the .data and .bss images. */
    CfObjectGlobals writer = { g_begin, g_zeros, g_bytes, g_pointer, g_end, g_static_bss };
    if (!cf_object_write_globals(NULL, &writer)) return false;

    /* 2. One executable section per function, so the linker's --gc-sections
     * can drop unreferenced code.  Sections are slices of the single text
     * blob: they are contiguous and therefore never overlap. */
    typedef struct {
        uint32_t name, offset, size, sym;
        Elf32Rel *rels;
        uint32_t nrel, cap;
    } FSec;
    uint32_t *fidx = malloc((core_count ? core_count : 1) * sizeof(*fidx));
    uint16_t *sec_of_core = calloc(core_count ? core_count : 1, sizeof(*sec_of_core));
    FSec *fsec = calloc(core_count ? core_count : 1, sizeof(*fsec));
    if (!fidx || !sec_of_core || !fsec) cf_die(0, "ELF32 object: out of memory");
    uint32_t nfunc = 0;
    for (uint32_t c = 0; c < core_count; c++)
        if (cf_core_has_body(&g_cf.cores[c])) fidx[nfunc++] = c;
    /* Sort by code offset so each section slice is contiguous. */
    for (uint32_t a = 1; a < nfunc; a++) {
        uint32_t v = fidx[a], b = a;
        while (b && g_cf.cores[fidx[b - 1]].jit_offset > g_cf.cores[v].jit_offset) {
            fidx[b] = fidx[b - 1];
            b--;
        }
        fidx[b] = v;
    }
    const uint16_t sec_func0 = 1;
    const uint16_t sec_data  = (uint16_t)(sec_func0 + nfunc);
    const uint16_t sec_bss   = (uint16_t)(sec_data + 1);
    const uint16_t sec_ro    = (uint16_t)(sec_data + 2);
    uint16_t next_sec = (uint16_t)(sec_ro + 1);

    Buf shstr = {0};
    buf_bytes(&shstr, "", 1);
    for (uint32_t i = 0; i < nfunc; i++) {
        IPCore *core = &g_cf.cores[fidx[i]];
        const IPCore *next = NULL;
        for (uint32_t j = 0; j < nfunc; j++)
            if (g_cf.cores[fidx[j]].jit_offset > core->jit_offset &&
                (!next || g_cf.cores[fidx[j]].jit_offset < next->jit_offset))
                next = &g_cf.cores[fidx[j]];
        fsec[i].offset = core->jit_offset;
        fsec[i].size   = (next ? next->jit_offset : g_cf.jit_len) - core->jit_offset;
        core_symbol_name(fidx[i], s_cur_name, sizeof(s_cur_name));
        char secname[CF_IDENT_SIZE + 16];
        snprintf(secname, sizeof(secname), ".text.%s", s_cur_name);
        fsec[i].name = str_intern(&shstr, secname);
        fsec[i].sym  = -1;
        sec_of_core[fidx[i]] = (uint16_t)(sec_func0 + i);
    }

    /* 3. Section symbols (locals come first). */
    buf_bytes(&s_strtab, "", 1);
    int sec_sym_ro = sym_add(str_intern(&s_strtab, ".rodata"), sec_ro, 0, 0,
                             STB_LOCAL_, STT_SECTION_, 0);
    int sec_sym_data = sym_add(str_intern(&s_strtab, ".data"), sec_data, 0, 0,
                               STB_LOCAL_, STT_SECTION_, 0);

    /* 4. Symbols, all locals before any global: static functions, static
     * objects, then global functions, global objects. */
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < nfunc; i++) {
            IPCore *core = &g_cf.cores[fidx[i]];
            bool local = core->is_static || core->is_asm;
            if ((pass == 0) != local) continue;
            core_symbol_name(fidx[i], s_cur_name, sizeof(s_cur_name));
            uint32_t name = str_intern(&s_strtab, s_cur_name);
            uint8_t bind = core->weak ? STB_WEAK_ : (local ? STB_LOCAL_ : STB_GLOBAL_);
            s_core_sym[fidx[i]] = sym_add(name, sec_of_core[fidx[i]], 0, fsec[i].size,
                                          bind, STT_FUNC, (uint8_t)core->visibility);
            fsec[i].sym = s_core_sym[fidx[i]];
        }
        for (uint32_t i = 0; i < global_count; i++) {
            GlobalVar *var = &g_cf.globals[i];
            if (var->replacement) continue;
            bool local = var->is_static;
            if ((pass == 0) != local) continue;
            Grec *rec = NULL;
            for (uint32_t r = 0; r < s_grec_count; r++)
                if (s_grecs[r].data_off == var->data_off && s_grecs[r].size == var->byte_size)
                    rec = &s_grecs[r];
            if (!rec) continue;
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

    /* 5. Text relocations, grouped into one `.rel.text.<name>` per function.
     * The JIT slab is already execute-only here, so REL addends go into a
     * private copy of the text blob. */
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
            sym = sec_sym_ro; addend = target;
            break;
        case CF_X86_FIX_ABS_CORE:
            sym = core_symbol(target);
            break;
        case CF_X86_FIX_ABS_EXTERN:
            sym = extern_sym(target);
            break;
        case CF_X86_FIX_LBL_ABS32: {
            /* A label address is a text address; attribute it to its owner. */
            uint32_t label = cf_x86_label_offset(target);
            uint32_t owner = UINT32_MAX;
            for (uint32_t c = 0; c < core_count; c++)
                if (g_cf.cores[c].is_defined && g_cf.cores[c].jit_offset <= label) owner = c;
            if (owner == UINT32_MAX) cf_die(0, "ELF32 object: label outside a function");
            sym = core_symbol(owner);
            addend = (int32_t)label - (int32_t)g_cf.cores[owner].jit_offset;
            break;
        }
        default:
            cf_die(0, "ELF32 object: unknown IA-32 fixup %u", kind);
        }
        if (off + 4u > g_cf.jit_len) cf_die(0, "ELF32 object: fixup at %u outside text (%u)", off, g_cf.jit_len);
        put_addend(text + off, addend);
        /* Find the section that owns this instruction. */
        uint32_t owner_idx = 0;
        for (uint32_t i = 0; i < nfunc; i++)
            if (off >= fsec[i].offset && off < fsec[i].offset + fsec[i].size) { owner_idx = i; break; }
        FSec *fs = &fsec[owner_idx];
        if (fs->nrel == fs->cap) {
            uint32_t cap = fs->cap ? fs->cap * 2 : 16;
            Elf32Rel *p = realloc(fs->rels, (size_t)cap * sizeof(*p));
            if (!p) cf_die(0, "ELF32 object: out of memory");
            fs->rels = p; fs->cap = cap;
        }
        fs->rels[fs->nrel++] = (Elf32Rel){off - fs->offset, ((uint32_t)sym << 8) | type};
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
            sym = sec_sym_ro;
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

    /* 7. Section headers. */
    uint32_t sn_data = str_intern(&shstr, ".data");
    uint32_t sn_bss  = str_intern(&shstr, ".bss");
    uint32_t sn_ro   = str_intern(&shstr, ".rodata");
    uint32_t sn_sym  = str_intern(&shstr, ".symtab");
    uint32_t sn_str  = str_intern(&shstr, ".strtab");
    uint32_t sn_shstr = str_intern(&shstr, ".shstrtab");
    uint32_t sn_note = str_intern(&shstr, ".note.GNU-stack");
    uint32_t *rel_name = calloc(nfunc ? nfunc : 1, sizeof(uint32_t));
    uint16_t *rel_sec  = calloc(nfunc ? nfunc : 1, sizeof(uint16_t));
    if (!rel_name || !rel_sec) cf_die(0, "ELF32 object: out of memory");
    for (uint32_t i = 0; i < nfunc; i++) {
        rel_sec[i] = 0;
        if (!fsec[i].nrel) continue;
        IPCore *core = &g_cf.cores[fidx[i]];
        core_symbol_name(fidx[i], s_cur_name, sizeof(s_cur_name));
        char secname[CF_IDENT_SIZE + 16];
        snprintf(secname, sizeof(secname), ".rel.text.%s", s_cur_name);
        rel_name[i] = str_intern(&shstr, secname);
        rel_sec[i] = next_sec++;
        (void)core;
    }
    uint16_t sn_symtab_sec = next_sec++;
    uint16_t sn_strtab_sec = next_sec++;
    uint16_t sn_shstr_sec  = next_sec++;
    uint32_t sn_reldata = str_intern(&shstr, ".rel.data");
    uint16_t reldata_sec = next_sec++;
    uint16_t sn_note_sec   = next_sec++;
    uint32_t nsec = next_sec;

    /* 8. Lay out file contents: text blob, per-function rels, data, data
     * rels, rodata, symtab, strtab, shstrtab, section headers. */
    uint32_t off = sizeof(Elf32Ehdr);
    uint32_t o_text = off;    off += (uint32_t)g_cf.jit_len; off = (off + 3) & ~3u;
    uint32_t *o_rel = calloc(nfunc ? nfunc : 1, sizeof(uint32_t));
    if (!o_rel) cf_die(0, "ELF32 object: out of memory");
    for (uint32_t i = 0; i < nfunc; i++) {
        o_rel[i] = 0;
        if (!fsec[i].nrel) continue;
        o_rel[i] = off;
        off += fsec[i].nrel * (uint32_t)sizeof(Elf32Rel);
    }
    uint32_t o_data = off;    off += s_data.len; off = (off + 3) & ~3u;
    uint32_t o_reldata = off; off += s_data_rel_count * (uint32_t)sizeof(Elf32Rel);
    uint32_t o_rodata = off;  off += g_cf.str_used;
    uint32_t o_bss = off;
    uint32_t o_symtab = off;  off += s_sym_count * (uint32_t)sizeof(Elf32Sym); off = (off + 3) & ~3u;
    uint32_t o_strtab = off;  off += s_strtab.len;
    uint32_t o_shstr = off;   off += shstr.len;
    uint32_t o_note = off;
    uint32_t shoff = (off + 3) & ~3u;

    Elf32Shdr *sh = calloc(nsec, sizeof(*sh));
    if (!sh) cf_die(0, "ELF32 object: out of memory");
    for (uint32_t i = 0; i < nfunc; i++) {
        sh[sec_func0 + i] = (Elf32Shdr){ fsec[i].name, SHT_PROGBITS, SHF_ALLOC_WX, 0,
                                         o_text + fsec[i].offset, fsec[i].size, 0, 0, 16, 0 };
    }
    sh[sec_data] = (Elf32Shdr){ sn_data, SHT_PROGBITS, SHF_ALLOC_W, 0, o_data, s_data.len, 0, 0, 16, 0 };
    sh[sec_bss]  = (Elf32Shdr){ sn_bss, SHT_NOBITS, SHF_ALLOC_W, 0, o_bss, s_bss_len, 0, 0, 16, 0 };
    sh[sec_ro]   = (Elf32Shdr){ sn_ro, SHT_PROGBITS, SHF_ALLOC, 0, o_rodata, g_cf.str_used, 0, 0, 1, 0 };
    for (uint32_t i = 0; i < nfunc; i++) {
        if (!rel_sec[i]) continue;
        sh[rel_sec[i]] = (Elf32Shdr){ rel_name[i], SHT_REL_, 0, 0, o_rel[i],
                                      fsec[i].nrel * (uint32_t)sizeof(Elf32Rel),
                                      sn_symtab_sec, (uint32_t)(sec_func0 + i), 4,
                                      (uint32_t)sizeof(Elf32Rel) };
    }
    sh[sn_symtab_sec] = (Elf32Shdr){ sn_sym, 2 /*SHT_SYMTAB*/, 0, 0, o_symtab,
                                     s_sym_count * (uint32_t)sizeof(Elf32Sym),
                                     sn_strtab_sec, first_global, 4,
                                     (uint32_t)sizeof(Elf32Sym) };
    sh[sn_strtab_sec] = (Elf32Shdr){ sn_str, 3, 0, 0, o_strtab, s_strtab.len, 0, 0, 1, 0 };
    sh[sn_shstr_sec]  = (Elf32Shdr){ sn_shstr, 3, 0, 0, o_shstr, shstr.len, 0, 0, 1, 0 };
    sh[reldata_sec]   = (Elf32Shdr){ sn_reldata, SHT_REL_, 0, 0, o_reldata,
                                     s_data_rel_count * (uint32_t)sizeof(Elf32Rel),
                                     sn_symtab_sec, sec_data, 4, (uint32_t)sizeof(Elf32Rel) };
    sh[sn_note_sec]   = (Elf32Shdr){ sn_note, SHT_PROGBITS, 0, 0, o_note, 0, 0, 0, 1, 0 };

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1;
    eh.e_ident[5] = 1;
    eh.e_ident[6] = 1;
    eh.e_type = 1;
    eh.e_machine = 3;
    eh.e_version = 1;
    eh.e_shoff = shoff;
    eh.e_ehsize = sizeof(Elf32Ehdr);
    eh.e_shentsize = sizeof(Elf32Shdr);
    eh.e_shnum = (uint16_t)nsec;
    eh.e_shstrndx = sn_shstr_sec;

    if (fwrite(&eh, 1, sizeof(eh), out) != sizeof(eh)) return false;
    if (fwrite(text, 1, g_cf.jit_len, out) != g_cf.jit_len) return false;
    cf_write_zeros(out, o_text + g_cf.jit_len < o_rel[0] ? 0 : 0);
    {
        /* Pad to the first relocation block, then write each in order. */
        uint32_t pos = o_text + g_cf.jit_len;
        for (uint32_t i = 0; i < nfunc; i++) {
            if (!fsec[i].nrel) continue;
            if (o_rel[i] > pos) { cf_write_zeros(out, o_rel[i] - pos); pos = o_rel[i]; }
            fwrite(fsec[i].rels, sizeof(Elf32Rel), fsec[i].nrel, out);
            pos += fsec[i].nrel * (uint32_t)sizeof(Elf32Rel);
        }
        if (o_data > pos) { cf_write_zeros(out, o_data - pos); pos = o_data; }
        fwrite(s_data.p, 1, s_data.len, out);
        pos += s_data.len;
        if (o_reldata > pos) { cf_write_zeros(out, o_reldata - pos); pos = o_reldata; }
        fwrite(s_data_rels, sizeof(Elf32Rel), s_data_rel_count, out);
        pos += s_data_rel_count * (uint32_t)sizeof(Elf32Rel);
        if (o_rodata > pos) { cf_write_zeros(out, o_rodata - pos); pos = o_rodata; }
        fwrite(g_cf.str_pool, 1, g_cf.str_used, out);
        pos += g_cf.str_used;
        if (o_symtab > pos) { cf_write_zeros(out, o_symtab - pos); pos = o_symtab; }
        fwrite(s_syms, sizeof(Elf32Sym), s_sym_count, out);
        pos += s_sym_count * (uint32_t)sizeof(Elf32Sym);
        if (o_strtab > pos) { cf_write_zeros(out, o_strtab - pos); pos = o_strtab; }
        fwrite(s_strtab.p, 1, s_strtab.len, out);
        pos += s_strtab.len;
        if (o_shstr > pos) { cf_write_zeros(out, o_shstr - pos); pos = o_shstr; }
        fwrite(shstr.p, 1, shstr.len, out);
        pos += shstr.len;
        if (shoff > pos) cf_write_zeros(out, shoff - pos);
    }
    fwrite(sh, sizeof(Elf32Shdr), nsec, out);
    return !ferror(out);
}
