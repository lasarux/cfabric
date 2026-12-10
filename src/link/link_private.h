/* Internal interface between the link driver and the ELF image writer. */
#ifndef CF_LINK_PRIVATE_H
#define CF_LINK_PRIVATE_H

#include "link.h"

typedef struct {
    const char *name;
    uint64_t    addr;
    uint64_t    size;
    uint8_t     bind;
    uint8_t     type;
} CfLinkOutSym;

typedef struct {
    const CfLinkTarget *target;
    uint64_t            entry;
    uint64_t            text_addr;
    const uint8_t      *text;
    uint64_t            text_size;
    uint64_t            data_addr;
    const uint8_t      *data;
    uint64_t            data_file_size;
    uint64_t            bss_addr;
    uint64_t            bss_size;
    const CfLinkOutSym *syms;
    uint32_t            nsyms;
} CfLinkImage;

bool cf_link_write_elf_image(const CfLinkImage *img, const char *out_path,
                             char *err, size_t errcap);

#endif /* CF_LINK_PRIVATE_H */
