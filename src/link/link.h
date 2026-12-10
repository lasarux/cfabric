/* ============================================================================
 * CFabric - Universal static linker (neutral model)
 *
 * One link model, one driver, one ELF image writer; per-target code is a
 * relocation applier.  Inputs are ELF32/ELF64 relocatable objects and ar
 * archives, so CFabric's own objects and system objects (nasm stubs, libgcc)
 * link through the same path.
 *
 * This is a *static* linker: it produces ET_EXEC images (Multiboot kernels,
 * bare-metal and userland executables).  Dynamic linking / shared objects are
 * out of scope for now and keep using the system linker.
 * ========================================================================== */
#ifndef CF_LINK_H
#define CF_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Section indices shared with ELF. */
#define CF_LINK_SHN_UNDEF   0
#define CF_LINK_SHN_ABS     0xfff1
#define CF_LINK_SHN_COMMON  0xfff2
#define CF_LINK_SHN_XINDEX  0xffff

enum CfLinkBind { CF_LINK_LOCAL = 0, CF_LINK_GLOBAL = 1, CF_LINK_WEAK = 2 };

enum CfLinkSymType {
    CF_LINK_NOTYPE = 0, CF_LINK_OBJECT = 1, CF_LINK_FUNC = 2,
    CF_LINK_SECTION = 3, CF_LINK_FILE = 4, CF_LINK_COMMON = 5, CF_LINK_TLS = 6
};

enum CfLinkSecType { CF_LINK_SEC_PROGBITS, CF_LINK_SEC_NOBITS };

#define CF_LINK_ALLOC 0x1u
#define CF_LINK_WRITE 0x2u
#define CF_LINK_EXEC  0x4u
#define CF_LINK_TLS   0x8u

/* A section as read from an input object.  `index` is the ELF section index,
 * kept so symbols and relocations can name sections exactly as the object
 * does.  Non-allocated sections are marked discarded. */
typedef struct {
    char     *name;
    uint32_t  type;        /* CfLinkSecType */
    uint32_t  flags;       /* CF_LINK_* */
    uint64_t  align;
    uint64_t  size;
    uint8_t  *data;        /* owned; NULL for NOBITS */
    bool      discarded;   /* not loaded (debug/info sections) */
    /* Layout result (filled by the driver). */
    uint64_t  out_addr;
} CfLinkSection;

typedef struct {
    char     *name;
    uint8_t   bind;        /* CfLinkBind */
    uint8_t   type;        /* CfLinkSymType */
    uint16_t  shndx;       /* section index, or SHN_* */
    uint64_t  value;       /* section-relative offset for ET_REL */
    uint64_t  size;
    /* Resolution result (filled by the driver). */
    bool      defined;
    bool      is_common;
    uint64_t  resolved;    /* absolute address */
} CfLinkSymbol;

typedef struct {
    uint16_t  sect;        /* section index the relocation applies to */
    uint64_t  offset;      /* offset within that section */
    uint32_t  sym;         /* symbol index within the owning module */
    uint32_t  type;        /* target-specific relocation type */
    int64_t   addend;
} CfLinkReloc;

typedef struct {
    char          *name;   /* archive member / object name, for diagnostics */
    uint16_t       machine;/* ELF e_machine */
    bool           is64;
    bool           from_archive; /* only pulled when it satisfies a reference */
    CfLinkSection *sections; uint32_t section_count;
    CfLinkSymbol  *symbols;  uint32_t symbol_count;
    CfLinkReloc   *relocs;   uint32_t reloc_count;
} CfLinkModule;

/* Per-target relocation applier.  `loc` points at the field to patch, `S` is
 * the resolved symbol address, `A` the addend and `P` the address of the
 * relocated field.  Returns false for an unsupported relocation type. */
typedef bool (*CfLinkApplyFn)(uint8_t *loc, uint32_t type, uint64_t S, int64_t A, uint64_t P);

typedef struct {
    const char     *name;
    uint16_t        machine;   /* ELF e_machine */
    bool            is64;
    CfLinkApplyFn   apply;
} CfLinkTarget;

/* Linker-defined symbol (like ld --defsym).  `expr` selects a layout value:
 * a literal, or the address of the text/data/bss regions / image end. */
#define CF_LINK_DEFSYM_VALUE 0
#define CF_LINK_DEFSYM_TEXT  1
#define CF_LINK_DEFSYM_DATA  2
#define CF_LINK_DEFSYM_BSS   3
#define CF_LINK_DEFSYM_END   4

typedef struct {
    const char *name;
    int         expr;
    uint64_t    value;   /* used when expr == CF_LINK_DEFSYM_VALUE */
} CfLinkDefSym;

typedef struct {
    uint64_t     text_base;    /* RX segment address */
    uint64_t     data_base;    /* RW segment address; 0 = place right after RX */
    const char  *entry_name;   /* symbol used as e_entry */
    bool         gc;           /* drop sections unreachable from the entry */
    bool         keep_abs;     /* keep symbols in SHN_ABS as absolutes */
    int          verbose;
    const CfLinkDefSym *defsyms; uint32_t ndefsyms;
    const char *const  *keep_sections; uint32_t nkeep; /* GC roots by name prefix */
} CfLinkOptions;

/* Read one ELF object / archive into modules (appends to *mods). */
bool cf_link_read_file(const char *path, CfLinkModule **mods, uint32_t *count,
                       char *err, size_t errcap);

/* Link modules and write an ELF executable image. */
bool cf_link_run(CfLinkModule *mods, uint32_t count, const CfLinkOptions *opts,
                 const char *out_path, char *err, size_t errcap);

/* Target descriptor lookup. */
const CfLinkTarget *cf_link_target_for_machine(uint16_t machine);

/* Release modules returned by cf_link_read_file. */
void cf_link_free_modules(CfLinkModule *mods, uint32_t count);
void cf_link_free_module(CfLinkModule *m);

/* Pull archive members that satisfy still-undefined references, then drop
 * the rest (standard archive semantics).  Compacts `*mods` in place. */
void cf_link_select_archive_members(CfLinkModule **mods, uint32_t *count);

/* Developer CLI: `cfabric --linker=cfabric --arch=<t> -o out in.o|in.a ...`. */
int cf_link_objects_cli(char *const inputs[], int count, const char *out_path);

#endif /* CF_LINK_H */
