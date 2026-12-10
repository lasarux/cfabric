/* ============================================================================
 * CFabric - Universal linker: symbol resolution, layout, relocation driver
 *
 * The driver is target-independent.  Inputs are CfLinkModules (ELF objects or
 * archive members); the per-target CfLinkTarget supplies only the relocation
 * applier.  Output is a static ELF executable image.
 * ========================================================================== */
#include "link.h"
#include "link_private.h"
#include "cfabric_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t align_up(uint64_t v, uint64_t a) {
    return (a > 1) ? (v + a - 1) & ~(a - 1) : v;
}

static bool sec_kept(const CfLinkSection *s) {
    return !s->discarded && (s->flags & CF_LINK_ALLOC);
}
static bool sec_is_text(const CfLinkSection *s) {
    return (s->flags & CF_LINK_EXEC) || !(s->flags & CF_LINK_WRITE);
}

/* --- Global symbol table --------------------------------------------------- */
typedef struct {
    const char *name;
    int         module;
    int         sym;
    int         rank;     /* 0 undef, 1 common, 2 weak def, 3 strong def */
    bool        common;
    bool        is_defsym;
    int         defsym_expr;
    uint64_t    defsym_value;
    uint64_t    size, alignv;
    uint64_t    addr;     /* resolved address */
    bool        resolvable;
} GlobalEnt;

static GlobalEnt *g_glob;
static uint32_t   g_nglob, g_cap;

static int glob_find(const char *name) {
    for (uint32_t i = 0; i < g_nglob; i++)
        if (strcmp(g_glob[i].name, name) == 0) return (int)i;
    return -1;
}
static GlobalEnt *glob_get(const char *name) {
    int i = glob_find(name);
    if (i >= 0) return &g_glob[i];
    if (g_nglob == g_cap) {
        g_cap = g_cap ? g_cap * 2 : 256;
        GlobalEnt *np = realloc(g_glob, g_cap * sizeof(*np));
        if (!np) return NULL;
        g_glob = np;
    }
    GlobalEnt *e = &g_glob[g_nglob];
    memset(e, 0, sizeof(*e));
    e->name = name;
    e->module = -1;
    e->sym = -1;
    return &g_glob[g_nglob++];
}
static void glob_reset(void) { free(g_glob); g_glob = NULL; g_nglob = g_cap = 0; }

/* --- Archive member selection ---------------------------------------------
 * A linker pulls an archive member only when it defines a symbol that is
 * referenced but not yet defined.  Pulling every member (as a naive reader
 * does) links all of libgcc and hits duplicate helpers like
 * __x86.get_pc_thunk.cx.  This fixpoint keeps the standard semantics.
 */
typedef struct { const char **keys; uint32_t cap, used; } NameSet;

static uint32_t nhash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}
static bool nset_has(const NameSet *h, const char *k) {
    if (!h->cap) return false;
    for (uint32_t i = nhash(k) & (h->cap - 1);; i = (i + 1) & (h->cap - 1)) {
        const char *e = h->keys[i];
        if (!e) return false;
        if (strcmp(e, k) == 0) return true;
    }
}
static void nset_add(NameSet *h, const char *k) {
    if (h->cap && (h->used + 1) * 10 < h->cap * 7) {
        for (uint32_t i = nhash(k) & (h->cap - 1);; i = (i + 1) & (h->cap - 1)) {
            if (!h->keys[i]) { h->keys[i] = k; h->used++; return; }
            if (strcmp(h->keys[i], k) == 0) return;
        }
    }
    uint32_t ncap = h->cap ? h->cap * 2 : 256;
    const char **nk = calloc(ncap, sizeof(*nk));
    if (!nk) return;
    for (uint32_t i = 0; i < h->cap; i++) {
        const char *e = h->keys[i];
        if (!e) continue;
        uint32_t j = nhash(e) & (ncap - 1);
        while (nk[j]) j = (j + 1) & (ncap - 1);
        nk[j] = e;
    }
    free(h->keys);
    h->keys = nk; h->cap = ncap;
    nset_add(h, k);
}


void cf_link_select_archive_members(CfLinkModule **mods_p, uint32_t *count_p) {
    CfLinkModule *mods = *mods_p;
    uint32_t n = *count_p;
    bool *inc = calloc(n ? n : 1, sizeof(*inc));
    if (!inc) return;
    NameSet defined = {0}, needed = {0};
    for (uint32_t i = 0; i < n; i++) {
        inc[i] = !mods[i].from_archive;
        if (!inc[i]) continue;
        for (uint32_t s = 0; s < mods[i].symbol_count; s++) {
            CfLinkSymbol *y = &mods[i].symbols[s];
            if (y->bind == CF_LINK_LOCAL || !y->name[0]) continue;
            if (y->shndx == CF_LINK_SHN_UNDEF) {
                if (y->bind == CF_LINK_GLOBAL) nset_add(&needed, y->name);
            } else {
                nset_add(&defined, y->name);
            }
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 0; i < n; i++) {
            if (inc[i]) continue;
            bool pull = false;
            for (uint32_t s = 0; s < mods[i].symbol_count && !pull; s++) {
                CfLinkSymbol *y = &mods[i].symbols[s];
                if (y->bind == CF_LINK_LOCAL || y->shndx == CF_LINK_SHN_UNDEF || !y->name[0]) continue;
                if (nset_has(&needed, y->name) && !nset_has(&defined, y->name)) pull = true;
            }
            if (!pull) continue;
            inc[i] = true;
            changed = true;
            for (uint32_t s = 0; s < mods[i].symbol_count; s++) {
                CfLinkSymbol *y = &mods[i].symbols[s];
                if (y->bind == CF_LINK_LOCAL || !y->name[0]) continue;
                if (y->shndx == CF_LINK_SHN_UNDEF) {
                    if (y->bind == CF_LINK_GLOBAL) nset_add(&needed, y->name);
                } else {
                    nset_add(&defined, y->name);
                }
            }
        }
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (inc[i]) { if (w != i) mods[w] = mods[i]; w++; }
        else cf_link_free_module(&mods[i]);
    }
    *count_p = w;
    free(defined.keys);
    free(needed.keys);
    free(inc);
}

/* --- Driver ---------------------------------------------------------------- */
bool cf_link_run(CfLinkModule *mods, uint32_t count, const CfLinkOptions *opts,
                 const char *out_path, char *err, size_t errcap) {
    bool ok = false;
    if (!count) { snprintf(err, errcap, "link: no input objects"); return false; }

    uint16_t machine = mods[0].machine;
    bool is64 = mods[0].is64;
    for (uint32_t i = 1; i < count; i++) {
        if (mods[i].machine != machine) {
            snprintf(err, errcap, "link: mixed architectures (%u vs %u)",
                     machine, mods[i].machine);
            return false;
        }
    }
    const CfLinkTarget *target = cf_link_target_for_machine(machine);
    if (!target || !target->apply) {
        snprintf(err, errcap, "link: no relocation support for ELF machine %u", machine);
        return false;
    }
    (void)is64;

    glob_reset();

    /* 1. Collect global definitions.  Strong beats weak beats common. */
    for (uint32_t mi = 0; mi < count; mi++) {
        CfLinkModule *m = &mods[mi];
        for (uint32_t si = 0; si < m->symbol_count; si++) {
            CfLinkSymbol *s = &m->symbols[si];
            if (s->bind == CF_LINK_LOCAL || !s->name[0]) continue;
            if (s->shndx == CF_LINK_SHN_UNDEF) continue;
            int rank;
            if (s->shndx == CF_LINK_SHN_COMMON) rank = 1;
            else if (s->bind == CF_LINK_GLOBAL) rank = 3;
            else rank = 2;
            GlobalEnt *e = glob_get(s->name);
            if (!e) { snprintf(err, errcap, "link: out of memory"); return false; }
            if (e->module < 0) {
                e->module = (int)mi; e->sym = (int)si; e->rank = rank;
                e->common = rank == 1; e->size = s->size; e->alignv = s->value ? s->value : 1;
            } else if (rank > e->rank) {
                e->module = (int)mi; e->sym = (int)si; e->rank = rank;
                e->common = rank == 1; e->size = s->size; e->alignv = s->value ? s->value : 1;
            } else if (rank == 1 && e->common) {
                if (s->size > e->size) e->size = s->size;
                if (s->value > e->alignv) e->alignv = s->value;
            } else if (rank == e->rank && rank >= 2) {
                snprintf(err, errcap, "link: multiple definition of '%s'", s->name);
                glob_reset();
                return false;
            }
        }
    }

    /* 2. Optional garbage collection: drop sections unreachable from the entry. */
    if (opts->gc) {
        const char *entry = opts->entry_name ? opts->entry_name : "_start";
        int start_m = -1, start_s = -1;
        for (uint32_t mi = 0; mi < count && start_m < 0; mi++)
            for (uint32_t si = 0; si < mods[mi].symbol_count; si++)
                if (strcmp(mods[mi].symbols[si].name, entry) == 0 &&
                    mods[mi].symbols[si].shndx != CF_LINK_SHN_UNDEF) {
                    start_m = (int)mi; start_s = (int)si; break;
                }
        if (start_m >= 0) {
            /* worklist of (module, section) */
            uint32_t cap = 64, n = 0;
            uint64_t *wl = malloc(cap * sizeof(*wl));
            #define MARK(mi, sec) do { \
                if (wl && !mods[mi].sections[sec].discarded) { \
                    mods[mi].sections[sec].discarded = true; /* temporarily: marked */ \
                    if (n == cap) { cap *= 2; wl = realloc(wl, cap * sizeof(*wl)); } \
                    wl[n++] = ((uint64_t)(mi) << 32) | (uint32_t)(sec); \
                } } while (0)
            /* Explicit roots: sections the caller asked to keep by name. */
            for (uint32_t mi = 0; mi < count; mi++)
                for (uint32_t s = 0; s < mods[mi].section_count; s++) {
                    if (!(mods[mi].sections[s].flags & CF_LINK_ALLOC)) continue;
                    for (uint32_t k = 0; k < opts->nkeep; k++) {
                        const char *want = opts->keep_sections[k];
                        if (strncmp(mods[mi].sections[s].name, want, strlen(want)) == 0) {
                            MARK(mi, s);
                            break;
                        }
                    }
                }
            /* Use a separate "keep" pass: first mark entry section. */
            uint16_t es = mods[start_m].symbols[start_s].shndx;
            if (es < mods[start_m].section_count && (mods[start_m].sections[es].flags & CF_LINK_ALLOC))
                MARK(start_m, es);
            while (n) {
                uint64_t item = wl[--n];
                uint32_t mi = (uint32_t)(item >> 32), sec = (uint32_t)item;
                CfLinkModule *m = &mods[mi];
                for (uint32_t r = 0; r < m->reloc_count; r++) {
                    CfLinkReloc *rl = &m->relocs[r];
                    if (rl->sect != sec) continue;
                    if (rl->sym >= m->symbol_count) continue;
                    CfLinkSymbol *sy = &m->symbols[rl->sym];
                    uint16_t ts = sy->shndx;
                    if (ts == CF_LINK_SHN_COMMON || ts == CF_LINK_SHN_ABS) continue;
                    if (ts != CF_LINK_SHN_UNDEF) {
                        if (ts < m->section_count && (m->sections[ts].flags & CF_LINK_ALLOC))
                            MARK(mi, ts);
                    } else if (sy->bind != CF_LINK_LOCAL) {
                        int gi = glob_find(sy->name);
                        if (gi >= 0 && g_glob[gi].module >= 0 && !g_glob[gi].common) {
                            int tm = g_glob[gi].module;
                            uint16_t tsec = mods[tm].symbols[g_glob[gi].sym].shndx;
                            if (tsec < mods[tm].section_count && (mods[tm].sections[tsec].flags & CF_LINK_ALLOC))
                                MARK(tm, tsec);
                        }
                    }
                }
            }
            #undef MARK
            /* Everything marked had discarded flipped to true; everything else
             * alloc is unreachable. */
            for (uint32_t mi = 0; mi < count; mi++)
                for (uint32_t s = 0; s < mods[mi].section_count; s++) {
                    CfLinkSection *sc = &mods[mi].sections[s];
                    if (!(sc->flags & CF_LINK_ALLOC)) continue;
                    /* Reachable sections were marked (discarded=true); flip the
                     * convention back: keep marked, drop unmarked. */
                    sc->discarded = !sc->discarded;
                }
            free(wl);
        }
    }

    /* 3. Layout: RX then RW (PROGBITS, then NOBITS, then COMMON). */
    uint64_t text_base = opts->text_base ? opts->text_base : 0x100000;
    text_base = align_up(text_base, 0x1000);
    uint64_t tcur = text_base;
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || !sec_is_text(sc) || sc->type == CF_LINK_SEC_NOBITS) continue;
            tcur = align_up(tcur, sc->align ? sc->align : 1);
            sc->out_addr = tcur;
            tcur += sc->size;
        }
    uint64_t text_end = tcur;
    uint64_t data_base = opts->data_base ? opts->data_base : align_up(text_end, 0x1000);
    data_base = align_up(data_base, 0x1000);
    uint64_t dcur = data_base;
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || sec_is_text(sc) || sc->type == CF_LINK_SEC_NOBITS) continue;
            dcur = align_up(dcur, sc->align ? sc->align : 1);
            sc->out_addr = dcur;
            dcur += sc->size;
        }
    uint64_t data_progbits_end = dcur;
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || sec_is_text(sc) || sc->type != CF_LINK_SEC_NOBITS) continue;
            dcur = align_up(dcur, sc->align ? sc->align : 1);
            sc->out_addr = dcur;
            dcur += sc->size;
        }
    /* Common symbols go after the bss sections. */
    for (uint32_t i = 0; i < g_nglob; i++) {
        GlobalEnt *e = &g_glob[i];
        if (!e->common) continue;
        dcur = align_up(dcur, e->alignv ? e->alignv : 1);
        e->addr = dcur;
        dcur += e->size;
    }
    uint64_t bss_start = data_progbits_end;
    uint64_t image_end = dcur;
    /* If bss sections/commons left a gap after the progbits, the segment's
     * file image ends at data_progbits_end and the rest is zero-fill. */
    uint64_t data_file_size = data_progbits_end - data_base;
    uint64_t bss_size = image_end > bss_start ? image_end - bss_start : 0;

    /* 3b. Linker-defined symbols (--defsym), resolved after layout. */
    for (uint32_t i = 0; i < opts->ndefsyms; i++) {
        const CfLinkDefSym *ds = &opts->defsyms[i];
        int gi = glob_find(ds->name);
        if (gi >= 0 && g_glob[gi].module >= 0 && !g_glob[gi].is_defsym) {
            snprintf(err, errcap, "link: multiple definition of '%s' (--defsym)", ds->name);
            glob_reset();
            return false;
        }
        GlobalEnt *e = glob_get(ds->name);
        if (!e) { snprintf(err, errcap, "link: out of memory"); glob_reset(); return false; }
        e->module = -2;
        e->is_defsym = true;
        e->defsym_expr = ds->expr;
        e->defsym_value = ds->value;
        e->rank = 4;
    }

    /* 4. Resolve every symbol. */
    for (uint32_t i = 0; i < g_nglob; i++) {
        GlobalEnt *e = &g_glob[i];
        if (e->is_defsym) {
            switch (e->defsym_expr) {
            case CF_LINK_DEFSYM_TEXT: e->addr = text_base; break;
            case CF_LINK_DEFSYM_DATA: e->addr = data_base; break;
            case CF_LINK_DEFSYM_BSS:  e->addr = bss_start; break;
            case CF_LINK_DEFSYM_END:  e->addr = image_end; break;
            default:                  e->addr = e->defsym_value; break;
            }
            e->resolvable = true;
            continue;
        }
        if (e->common) { e->resolvable = true; continue; }
        CfLinkSymbol *s = &mods[e->module].symbols[e->sym];
        CfLinkSection *sc = (s->shndx < mods[e->module].section_count)
                          ? &mods[e->module].sections[s->shndx] : NULL;
        if (!sc || sc->discarded) { e->resolvable = false; continue; }
        e->addr = sc->out_addr + s->value;
        e->resolvable = true;
    }
    for (uint32_t mi = 0; mi < count; mi++) {
        CfLinkModule *m = &mods[mi];
        for (uint32_t si = 0; si < m->symbol_count; si++) {
            CfLinkSymbol *s = &m->symbols[si];
            s->defined = false;
            s->resolved = 0;
            if (s->shndx == CF_LINK_SHN_ABS) { s->defined = true; s->resolved = s->value; continue; }
            if (s->bind == CF_LINK_LOCAL) {
                if (s->shndx == CF_LINK_SHN_UNDEF) continue;
                if (s->shndx >= m->section_count) continue;
                CfLinkSection *sc = &m->sections[s->shndx];
                if (sc->discarded) continue;
                s->defined = true;
                s->resolved = sc->out_addr + s->value;
                continue;
            }
            int gi = glob_find(s->name);
            if (gi >= 0 && g_glob[gi].resolvable) {
                s->defined = true;
                s->resolved = g_glob[gi].addr;
            } else if (s->shndx != CF_LINK_SHN_UNDEF && s->shndx != CF_LINK_SHN_COMMON &&
                       s->shndx < m->section_count && !m->sections[s->shndx].discarded) {
                s->defined = true;
                s->resolved = m->sections[s->shndx].out_addr + s->value;
            }
            /* weak undefined stays zero; strong undefined is caught at reloc. */
        }
    }

    /* 5. Materialize segment images. */
    uint64_t text_size = text_end - text_base;
    uint8_t *text = calloc(text_size ? (size_t)text_size : 1, 1);
    uint8_t *data = calloc(data_file_size ? (size_t)data_file_size : 1, 1);
    if (!text || !data) { snprintf(err, errcap, "link: out of memory"); free(text); free(data); glob_reset(); return false; }
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || sc->type == CF_LINK_SEC_NOBITS || !sc->size) continue;
            uint8_t *dst = sec_is_text(sc) ? text + (sc->out_addr - text_base)
                                          : data + (sc->out_addr - data_base);
            memcpy(dst, sc->data, (size_t)sc->size);
        }

    /* 6. Apply relocations. */
    for (uint32_t mi = 0; mi < count; mi++) {
        CfLinkModule *m = &mods[mi];
        for (uint32_t r = 0; r < m->reloc_count; r++) {
            CfLinkReloc *rl = &m->relocs[r];
            if (rl->sect >= m->section_count) continue;
            CfLinkSection *sc = &m->sections[rl->sect];
            if (!sec_kept(sc)) continue;
            if (rl->sym >= m->symbol_count) {
                snprintf(err, errcap, "link: %s: relocation references symbol %u out of range",
                         m->name, rl->sym);
                goto done;
            }
            CfLinkSymbol *sy = &m->symbols[rl->sym];
            if (!sy->defined) {
                if (sy->bind == CF_LINK_WEAK) continue;
                snprintf(err, errcap, "link: %s: undefined symbol '%s'",
                         m->name, sy->name[0] ? sy->name : "?");
                goto done;
            }
            uint64_t need = target->is64 ? 8u : 4u;
            if (rl->offset + need > sc->size) {
                snprintf(err, errcap, "link: %s: relocation at %llu outside section",
                         m->name, (unsigned long long)rl->offset);
                goto done;
            }
            uint64_t P = sc->out_addr + rl->offset;
            uint8_t *loc = (sec_is_text(sc) ? text + (sc->out_addr - text_base)
                                           : data + (sc->out_addr - data_base)) + rl->offset;
            if (getenv("CF_LINK_DEBUG"))
                fprintf(stderr, "[rel] %s sec=%u off=%llu sym=%u(%s) type=%u addend=%lld P=0x%llx S=0x%llx\n",
                        m->name, rl->sect, (unsigned long long)rl->offset, rl->sym,
                        sy->name, rl->type, (long long)rl->addend,
                        (unsigned long long)P, (unsigned long long)sy->resolved);
            if (!target->apply(loc, rl->type, sy->resolved, rl->addend, P)) {
                snprintf(err, errcap, "link: %s: unsupported %s relocation type %u",
                         m->name, target->name, rl->type);
                goto done;
            }
        }
    }

    /* 7. Entry point. */
    uint64_t entry = 0;
    {
        const char *cands[5]; int nc = 0;
        if (opts->entry_name) cands[nc++] = opts->entry_name;
        cands[nc++] = "_start"; cands[nc++] = "kmain"; cands[nc++] = "main";
        for (int c = 0; c < nc && !entry; c++) {
            int gi = glob_find(cands[c]);
            if (gi >= 0 && g_glob[gi].resolvable) entry = g_glob[gi].addr;
        }
        if (!entry && opts->entry_name) {
            snprintf(err, errcap, "link: entry symbol '%s' not found", opts->entry_name);
            goto done;
        }
    }

    /* 8. Symbol table for the output (locals first, then globals). */
    CfLinkOutSym *outs = NULL; uint32_t nouts = 0, couts = 0;
    #define ADD_OUT(nm, ad, sz, bd, ty) do { \
        if (nouts == couts) { couts = couts ? couts * 2 : 64; outs = realloc(outs, couts * sizeof(*outs)); } \
        outs[nouts].name = (nm); outs[nouts].addr = (ad); outs[nouts].size = (sz); \
        outs[nouts].bind = (bd); outs[nouts].type = (ty); nouts++; } while (0)
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t si = 0; si < mods[mi].symbol_count; si++) {
            CfLinkSymbol *s = &mods[mi].symbols[si];
            if (s->bind != CF_LINK_LOCAL || !s->defined || !s->name[0]) continue;
            if (s->type == CF_LINK_SECTION || s->type == CF_LINK_FILE) continue;
            ADD_OUT(s->name, s->resolved, s->size, s->bind, s->type);
        }
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t si = 0; si < mods[mi].symbol_count; si++) {
            CfLinkSymbol *s = &mods[mi].symbols[si];
            if (s->bind == CF_LINK_LOCAL || !s->defined || !s->name[0]) continue;
            bool dup = false;
            for (uint32_t k = 0; k < nouts; k++)
                if (strcmp(outs[k].name, s->name) == 0) { dup = true; break; }
            if (!dup) ADD_OUT(s->name, s->resolved, s->size, s->bind, s->type);
        }
    for (uint32_t i = 0; i < opts->ndefsyms; i++) {
        int gi = glob_find(opts->defsyms[i].name);
        if (gi >= 0 && g_glob[gi].resolvable)
            ADD_OUT(opts->defsyms[i].name, g_glob[gi].addr, 0, CF_LINK_GLOBAL, CF_LINK_NOTYPE);
    }
    #undef ADD_OUT

    CfLinkImage img;
    memset(&img, 0, sizeof(img));
    img.target = target;
    img.entry = entry;
    img.text_addr = text_base; img.text = text; img.text_size = text_size;
    img.data_addr = data_base; img.data = data; img.data_file_size = data_file_size;
    img.bss_addr = bss_start; img.bss_size = bss_size;
    img.syms = outs; img.nsyms = nouts;
    ok = cf_link_write_elf_image(&img, out_path, err, errcap);
    free(outs);

done:
    free(text); free(data);
    glob_reset();
    return ok;
}

/* --- Developer CLI --------------------------------------------------------- */
int cf_link_objects_cli(char *const inputs[], int count, const char *out_path) {
    char err[512] = {0};
    CfLinkModule *mods = NULL; uint32_t nmods = 0;
    CfLinkDefSym defs[32];
    char defnames[32][128];
    uint32_t ndefs = 0;
    const char *keeps[32];
    char keepnames[32][128];
    uint32_t nkeeps = 0;
    bool gc_sections = false;
    for (int i = 0; i < count; i++) {
        if (!inputs[i]) continue;
        if (!strcmp(inputs[i], "--gc-sections")) { gc_sections = true; continue; }
        if (strncmp(inputs[i], "--keep-section=", 15) == 0 && nkeeps < 32) {
            snprintf(keepnames[nkeeps], sizeof(keepnames[nkeeps]), "%s", inputs[i] + 15);
            keeps[nkeeps] = keepnames[nkeeps];
            nkeeps++;
            continue;
        }
        if (strncmp(inputs[i], "--defsym=", 9) == 0) {
            const char *spec = inputs[i] + 9;
            const char *eq = strchr(spec, '=');
            if (!eq || ndefs >= 32) continue;
            size_t nlen = (size_t)(eq - spec);
            if (nlen >= sizeof(defnames[0])) nlen = sizeof(defnames[0]) - 1;
            memcpy(defnames[ndefs], spec, nlen);
            defnames[ndefs][nlen] = '\0';
            const char *v = eq + 1;
            CfLinkDefSym *d = &defs[ndefs];
            d->name = defnames[ndefs];
            if (!strcmp(v, ".text"))      d->expr = CF_LINK_DEFSYM_TEXT;
            else if (!strcmp(v, ".data")) d->expr = CF_LINK_DEFSYM_DATA;
            else if (!strcmp(v, ".bss"))  d->expr = CF_LINK_DEFSYM_BSS;
            else if (!strcmp(v, ".end"))  d->expr = CF_LINK_DEFSYM_END;
            else { d->expr = CF_LINK_DEFSYM_VALUE; d->value = strtoull(v, NULL, 0); }
            ndefs++;
            continue;
        }
        if (inputs[i][0] == '-') continue;
        size_t ilen = strlen(inputs[i]);
        if ((ilen > 3 && !strcmp(inputs[i] + ilen - 3, ".ld")) ||
            (ilen > 4 && !strcmp(inputs[i] + ilen - 4, ".lds")) ||
            (ilen > 4 && !strcmp(inputs[i] + ilen - 4, ".map"))) continue;
        if (!cf_link_read_file(inputs[i], &mods, &nmods, err, sizeof(err))) {
            fprintf(stderr, "cfabric: %s\n", err);
            cf_link_free_modules(mods, nmods);
            return 1;
        }
    }
    if (!nmods) {
        fprintf(stderr, "cfabric: --linker=cfabric: no object inputs\n");
        return 1;
    }
    cf_link_select_archive_members(&mods, &nmods);
    if (!nmods) {
        fprintf(stderr, "cfabric: --linker=cfabric: no object inputs after archive selection\n");
        return 1;
    }
    if (getenv("CF_LINK_DEBUG"))
        for (uint32_t i = 0; i < nmods; i++)
            fprintf(stderr, "[mod] %s: sections=%u symbols=%u relocs=%u\n",
                    mods[i].name, mods[i].section_count, mods[i].symbol_count, mods[i].reloc_count);
    CfLinkOptions opts;
    memset(&opts, 0, sizeof(opts));
    switch (mods[0].machine) {
    case 3:   opts.text_base = 0x00100000; break;   /* EM_386   */
    case 183: opts.text_base = 0x40000000; break;   /* EM_AARCH64 */
    case 243: opts.text_base = 0x80000000; break;   /* EM_RISCV */
    default:
        fprintf(stderr, "cfabric: --linker=cfabric: unsupported ELF machine %u\n", mods[0].machine);
        cf_link_free_modules(mods, nmods);
        return 1;
    }
    opts.gc = gc_sections || (g_cf.cli_flags & CLI_GC_FUNCTIONS) != 0;
    opts.defsyms = defs;
    opts.ndefsyms = ndefs;
    opts.keep_sections = keeps;
    opts.nkeep = nkeeps;
    bool ok = cf_link_run(mods, nmods, &opts, out_path, err, sizeof(err));
    if (!ok) fprintf(stderr, "cfabric: %s\n", err);
    cf_link_free_modules(mods, nmods);
    return ok ? 0 : 1;
}
