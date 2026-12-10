/* ============================================================================
 * CFabric - Universal linker: ELF32/ELF64 object and ar archive reader
 * ========================================================================== */
#include "link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- Bounds-checked little-endian reads ------------------------------------ */
static bool need(size_t off, size_t len, size_t size) {
    return off <= size && len <= size - off;
}
static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static char *dup_range(const char *p, size_t n) {
    char *s = malloc(n + 1);
    if (!s) return NULL;
    memcpy(s, p, n);
    s[n] = '\0';
    return s;
}
static char *dup_str(const char *s) { return s ? dup_range(s, strlen(s)) : NULL; }

/* --- ELF section/symbol/reloc parsing -------------------------------------- */
#define SHT_NULL     0
#define SHT_PROGBITS 1
#define SHT_SYMTAB   2
#define SHT_STRTAB   3
#define SHT_RELA     4
#define SHT_NOBITS   8
#define SHT_REL      9

#define SHF_WRITE     0x1u
#define SHF_ALLOC     0x2u
#define SHF_EXECINSTR 0x4u
#define SHF_TLS       0x400u

#define STB_LOCAL  0
#define STB_GLOBAL 1
#define STB_WEAK   2

#define SHN_UNDEF_  0
#define SHN_ABS_    0xfff1
#define SHN_COMMON_ 0xfff2

typedef struct {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
} SecHdr;

typedef struct {
    uint32_t name;
    uint64_t value, size;
    uint8_t  info, other;
    uint16_t shndx;
} Sym;

static bool parse_elf(const uint8_t *d, size_t size, const char *label, CfLinkModule *m,
                      char *err, size_t errcap) {
    if (!need(0, 16, size) || d[0] != 0x7f || d[1] != 'E' || d[2] != 'L' || d[3] != 'F') {
        snprintf(err, errcap, "%s: not an ELF file", label);
        return false;
    }
    if (d[4] != 1 && d[4] != 2) { snprintf(err, errcap, "%s: bad ELF class", label); return false; }
    if (d[5] != 1) { snprintf(err, errcap, "%s: only little-endian ELF is supported", label); return false; }
    bool is64 = d[4] == 2;

    uint16_t machine;
    uint64_t shoff, shentsize;
    uint32_t shnum, shstrndx;
    if (is64) {
        if (!need(0, 64, size)) { snprintf(err, errcap, "%s: truncated ELF header", label); return false; }
        machine  = rd16(d + 18);
        shoff    = rd64(d + 40);
        shentsize = rd16(d + 58);
        shnum    = rd16(d + 60);
        shstrndx = rd16(d + 62);
    } else {
        if (!need(0, 52, size)) { snprintf(err, errcap, "%s: truncated ELF header", label); return false; }
        machine  = rd16(d + 18);
        shoff    = rd32(d + 32);
        shentsize = rd16(d + 46);
        shnum    = rd16(d + 48);
        shstrndx = rd16(d + 50);
    }
    if (shentsize < (is64 ? 64u : 40u) || shnum == 0) {
        snprintf(err, errcap, "%s: unsupported ELF section table", label);
        return false;
    }
    m->machine = machine;
    m->is64 = is64;
    if (!need((size_t)shoff, (size_t)shentsize * shnum, size)) {
        snprintf(err, errcap, "%s: truncated section table", label);
        return false;
    }

    SecHdr *sh = calloc(shnum, sizeof(*sh));
    if (!sh) { snprintf(err, errcap, "%s: out of memory", label); return false; }
    for (uint32_t i = 0; i < shnum; i++) {
        const uint8_t *p = d + shoff + (size_t)i * shentsize;
        if (is64) {
            sh[i].name = rd32(p); sh[i].type = rd32(p + 4);
            sh[i].flags = rd64(p + 8); sh[i].addr = rd64(p + 16);
            sh[i].offset = rd64(p + 24); sh[i].size = rd64(p + 32);
            sh[i].link = rd32(p + 40); sh[i].info = rd32(p + 44);
            sh[i].addralign = rd64(p + 48); sh[i].entsize = rd64(p + 56);
        } else {
            sh[i].name = rd32(p); sh[i].type = rd32(p + 4);
            sh[i].flags = rd32(p + 8); sh[i].addr = rd32(p + 12);
            sh[i].offset = rd32(p + 16); sh[i].size = rd32(p + 20);
            sh[i].link = rd32(p + 24); sh[i].info = rd32(p + 28);
            sh[i].addralign = rd32(p + 32); sh[i].entsize = rd32(p + 36);
        }
    }

    const uint8_t *shstr = NULL; uint64_t shstr_size = 0;
    if (shstrndx < shnum) {
        const SecHdr *s = &sh[shstrndx];
        if (need((size_t)s->offset, (size_t)s->size, size)) {
            shstr = d + s->offset; shstr_size = s->size;
        }
    }
    #define SECNAME(i) ((i) < shnum && shstr && sh[i].name < shstr_size ? (const char *)(shstr + sh[i].name) : "")

    /* Section table: index-preserving, non-allocated sections discarded. */
    m->sections = calloc(shnum, sizeof(*m->sections));
    if (!m->sections) { free(sh); snprintf(err, errcap, "%s: out of memory", label); return false; }
    m->section_count = shnum;
    for (uint32_t i = 0; i < shnum; i++) {
        CfLinkSection *o = &m->sections[i];
        const SecHdr *s = &sh[i];
        o->name = dup_str(SECNAME(i));
        if (!o->name) { free(sh); snprintf(err, errcap, "%s: out of memory", label); return false; }
        o->align = s->addralign ? s->addralign : 1;
        o->size  = s->size;
        if (s->type == SHT_NOBITS) {
            o->type = CF_LINK_SEC_NOBITS;
        } else {
            o->type = CF_LINK_SEC_PROGBITS;
        }
        if (s->flags & SHF_ALLOC) o->flags |= CF_LINK_ALLOC;
        if (s->flags & SHF_WRITE) o->flags |= CF_LINK_WRITE;
        if (s->flags & SHF_EXECINSTR) o->flags |= CF_LINK_EXEC;
        if (s->flags & SHF_TLS) o->flags |= CF_LINK_TLS;
        bool loadable = (s->flags & SHF_ALLOC) != 0 && s->type != SHT_NULL &&
                        s->type != SHT_SYMTAB && s->type != SHT_STRTAB &&
                        s->type != SHT_REL && s->type != SHT_RELA;
        if (!loadable) { o->discarded = true; continue; }
        if (s->type == SHT_NOBITS) {
            o->data = NULL;
        } else {
            if (!need((size_t)s->offset, (size_t)s->size, size)) {
                free(sh); snprintf(err, errcap, "%s: truncated section %u", label, i); return false;
            }
            o->data = malloc(s->size ? (size_t)s->size : 1);
            if (!o->data) { free(sh); snprintf(err, errcap, "%s: out of memory", label); return false; }
            memcpy(o->data, d + s->offset, (size_t)s->size);
        }
    }

    /* Symbol table: the first SYMTAB.  Relocation symbol indices refer to it. */
    int symtab = -1;
    for (uint32_t i = 0; i < shnum; i++) if (sh[i].type == SHT_SYMTAB) { symtab = (int)i; break; }
    if (symtab >= 0) {
        const SecHdr *st = &sh[symtab];
        const uint8_t *str = NULL; uint64_t strsize = 0;
        if (st->link < shnum && need((size_t)sh[st->link].offset, (size_t)sh[st->link].size, size)) {
            str = d + sh[st->link].offset; strsize = sh[st->link].size;
        }
        uint64_t entsz = is64 ? 24 : 16;
        if (st->entsize) entsz = st->entsize;
        if (entsz == 0 || !need((size_t)st->offset, (size_t)st->size, size)) {
            free(sh); snprintf(err, errcap, "%s: bad symbol table", label); return false;
        }
        uint32_t count = (uint32_t)(st->size / entsz);
        m->symbols = calloc(count ? count : 1, sizeof(*m->symbols));
        if (!m->symbols) { free(sh); snprintf(err, errcap, "%s: out of memory", label); return false; }
        m->symbol_count = count;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *p = d + st->offset + (size_t)i * entsz;
            Sym s;
            if (is64) {
                s.name = rd32(p); s.info = p[4]; s.other = p[5]; s.shndx = rd16(p + 6);
                s.value = rd64(p + 8); s.size = rd64(p + 16);
            } else {
                s.name = rd32(p); s.value = rd32(p + 4); s.size = rd32(p + 8);
                s.info = p[12]; s.other = p[13]; s.shndx = rd16(p + 14);
            }
            CfLinkSymbol *o = &m->symbols[i];
            o->name = (str && s.name < strsize) ? dup_str((const char *)str + s.name) : dup_str("");
            if (!o->name) { free(sh); snprintf(err, errcap, "%s: out of memory", label); return false; }
            o->bind = (uint8_t)(s.info >> 4);
            o->type = (uint8_t)(s.info & 0xf);
            o->shndx = s.shndx;
            o->value = s.value;
            o->size = s.size;
        }
    }

    /* Relocations from every REL/RELA section. */
    uint32_t relcap = 0, relcount = 0;
    CfLinkReloc *rels = NULL;
    for (uint32_t i = 0; i < shnum; i++) {
        const SecHdr *rs = &sh[i];
        if (rs->type != SHT_REL && rs->type != SHT_RELA) continue;
        bool rela = rs->type == SHT_RELA;
        uint64_t entsz = is64 ? (rela ? 24 : 16) : (rela ? 12 : 8);
        if (rs->entsize) entsz = rs->entsize;
        if (entsz == 0 || !need((size_t)rs->offset, (size_t)rs->size, size)) continue;
        uint32_t target = rs->info;   /* section the relocs apply to */
        uint32_t n = (uint32_t)(rs->size / entsz);
        for (uint32_t r = 0; r < n; r++) {
            const uint8_t *p = d + rs->offset + (size_t)r * entsz;
            CfLinkReloc rel;
            memset(&rel, 0, sizeof(rel));
            rel.sect = (uint16_t)target;
            if (is64) {
                rel.offset = rd64(p);
                uint64_t info = rd64(p + 8);
                rel.sym = (uint32_t)(info >> 32);
                rel.type = (uint32_t)(info & 0xffffffffu);
                rel.addend = rela ? (int64_t)rd64(p + 16) : 0;
            } else {
                rel.offset = rd32(p);
                uint32_t info = rd32(p + 4);
                rel.sym = info >> 8;
                rel.type = info & 0xffu;
                rel.addend = rela ? (int32_t)rd32(p + 8) : 0;
            }
            /* REL addends live in the relocated field. */
            if (!rela && target < shnum && sh[target].type == SHT_PROGBITS &&
                need((size_t)sh[target].offset, (size_t)sh[target].size, size) &&
                rel.offset + (is64 ? 8u : 4u) <= sh[target].size) {
                const uint8_t *f = d + sh[target].offset + rel.offset;
                rel.addend = is64 ? (int64_t)rd64(f) : (int64_t)(int32_t)rd32(f);
            }
            if (relcount == relcap) {
                relcap = relcap ? relcap * 2 : 256;
                CfLinkReloc *np = realloc(rels, relcap * sizeof(*np));
                if (!np) { free(sh); free(rels); snprintf(err, errcap, "%s: out of memory", label); return false; }
                rels = np;
            }
            rels[relcount++] = rel;
        }
    }
    m->relocs = rels;
    m->reloc_count = relcount;
    free(sh);
    #undef SECNAME
    return true;
}

/* --- ar archive ------------------------------------------------------------ */
static bool parse_archive(const uint8_t *d, size_t size, const char *label,
                          CfLinkModule **mods, uint32_t *count, char *err, size_t errcap) {
    if (size < 8 || memcmp(d, "!<arch>\n", 8) != 0) {
        snprintf(err, errcap, "%s: not an archive", label);
        return false;
    }
    size_t pos = 8;
    const char *longnames = NULL; size_t longnames_size = 0;
    int members = 0;
    while (need(pos, 60, size)) {
        const uint8_t *h = d + pos;
        if (h[58] != '`' || h[59] != '\n') { snprintf(err, errcap, "%s: bad archive member header", label); return false; }
        char hname[17];
        memcpy(hname, h, 16); hname[16] = '\0';
        for (int i = 15; i >= 0 && (hname[i] == ' ' || hname[i] == '\0'); i--) hname[i] = '\0';
        size_t msize = (size_t)strtoul((const char *)h + 48, NULL, 10);
        pos += 60;
        if (!need(pos, msize, size)) { snprintf(err, errcap, "%s: truncated archive member", label); return false; }

        const uint8_t *body = d + pos;
        const char *member = hname;
        char resolved[256];
        const uint8_t *mdata = body;
        size_t mlen = msize;
        if (hname[0] == '/' && hname[1] >= '0' && hname[1] <= '9') {
            size_t off = (size_t)strtoul(hname + 1, NULL, 10);
            if (longnames && off < longnames_size) {
                size_t n = 0;
                while (off + n < longnames_size && longnames[off + n] != '\n' && longnames[off + n] != '/') n++;
                if (n >= sizeof(resolved)) n = sizeof(resolved) - 1;
                memcpy(resolved, longnames + off, n);
                resolved[n] = '\0';
                member = resolved;
            }
        } else if (hname[0] == '/') {
            /* "/" symbol table, "//" long-name table */
            if (hname[1] == '/') { longnames = (const char *)body; longnames_size = msize; }
            pos += msize + (msize & 1);
            continue;
        } else if (hname[0] == '#' && hname[1] == '1' && hname[2] == '/') {
            /* BSD ar: the member name is stored inline at the start of the
             * member data, padded to a 4-byte boundary. */
            size_t pre = (size_t)strtoul(hname + 3, NULL, 10);
            if (pre > msize) { snprintf(err, errcap, "%s: bad BSD archive member", label); return false; }
            size_t n = 0;
            while (n < pre && body[n]) n++;
            if (n >= sizeof(resolved)) n = sizeof(resolved) - 1;
            memcpy(resolved, body, n);
            resolved[n] = '\0';
            member = resolved;
            mdata = body + pre;
            mlen = msize - pre;
        }

        /* Trim a trailing '/' from the member name. */
        char name[256];
        snprintf(name, sizeof(name), "%s", member);
        size_t nl = strlen(name);
        if (nl && name[nl - 1] == '/') name[nl - 1] = '\0';

        if (strncmp(name, "__.SYMDEF", 9) == 0) {
            pos += msize + (msize & 1);
            continue;
        }

        if (mlen >= 4 && mdata[0] == 0x7f && mdata[1] == 'E' && mdata[2] == 'L' && mdata[3] == 'F') {
            char mlabel[320];
            snprintf(mlabel, sizeof(mlabel), "%s(%s)", label, name);
            CfLinkModule m;
            memset(&m, 0, sizeof(m));
            m.from_archive = true;
            m.name = dup_str(mlabel);
            if (!parse_elf(mdata, mlen, mlabel, &m, err, errcap)) return false;
            CfLinkModule *np = realloc(*mods, (*count + 1) * sizeof(*np));
            if (!np) { snprintf(err, errcap, "%s: out of memory", label); return false; }
            *mods = np; (*mods)[(*count)++] = m;
            members++;
        }
        pos += msize + (msize & 1);
    }
    if (!members) { snprintf(err, errcap, "%s: archive has no object members", label); return false; }
    return true;
}

bool cf_link_read_file(const char *path, CfLinkModule **mods, uint32_t *count,
                       char *err, size_t errcap) {
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errcap, "%s: cannot open", path); return false; }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) { fclose(f); snprintf(err, errcap, "%s: cannot stat", path); return false; }
    uint8_t *buf = malloc((size_t)len ? (size_t)len : 1);
    if (!buf) { fclose(f); snprintf(err, errcap, "%s: out of memory", path); return false; }
    if (len && fread(buf, 1, (size_t)len, f) != (size_t)len) {
        fclose(f); free(buf); snprintf(err, errcap, "%s: read error", path); return false;
    }
    fclose(f);

    bool ok;
    if (len >= 8 && memcmp(buf, "!<arch>\n", 8) == 0) {
        ok = parse_archive(buf, (size_t)len, path, mods, count, err, errcap);
    } else {
        CfLinkModule m;
        memset(&m, 0, sizeof(m));
        m.name = dup_str(path);
        ok = parse_elf(buf, (size_t)len, path, &m, err, errcap);
        if (ok) {
            CfLinkModule *np = realloc(*mods, (*count + 1) * sizeof(*np));
            if (!np) { ok = false; snprintf(err, errcap, "%s: out of memory", path); }
            else { *mods = np; (*mods)[(*count)++] = m; }
        }
    }
    free(buf);
    return ok;
}

void cf_link_free_module(CfLinkModule *m) {
    free(m->name);
    for (uint32_t s = 0; s < m->section_count; s++) { free(m->sections[s].name); free(m->sections[s].data); }
    free(m->sections);
    for (uint32_t s = 0; s < m->symbol_count; s++) free(m->symbols[s].name);
    free(m->symbols);
    free(m->relocs);
    memset(m, 0, sizeof(*m));
}

void cf_link_free_modules(CfLinkModule *mods, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) cf_link_free_module(&mods[i]);
    free(mods);
}
