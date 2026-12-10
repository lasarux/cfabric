/* ============================================================================
 * CFabric — Digital PDP-11 raw image writer
 *
 * The output is a flat binary loaded at 01000, the way absolute-loader and
 * paper-tape programs ran on a PDP-11.  The writer prepends a 7-word startup
 * stub:
 *
 *   01000  MOV #160000, SP     ; explicit stack top (top of RAM, 0xE000)
 *   01002  JSR R5, init        ; global initializers, or two NOPs
 *   01004  JSR R5, main        ; entry point
 *   01006  HALT                ; status is left in R0
 *
 * Compiled code starts at 0100E, followed by the string pool and the global
 * data arena.  String and global references are absolute 16-bit addresses
 * patched here, because both bases depend on the final code size.
 *
 * Console I/O uses the DL11 registers in the I/O page (177560..177566), so the
 * image needs no operating system: tests/pdp11_run.c implements exactly those
 * registers and SIMH's `load` + `run` does the same.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "pdp11_enc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Leave room below SP for the program's stack. */
#define PDP11_STACK_RESERVE 0x1000u

static bool ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), xl = strlen(suf);
    return sl >= xl && strcmp(s + sl - xl, suf) == 0;
}

/* Patch the 16-bit extension word at `off`. */
static void put_addr(uint8_t *p, uint16_t addr) {
    p[0] = (uint8_t)(addr & 0xFFu);
    p[1] = (uint8_t)((addr >> 8) & 0xFFu);
}

/* DEC absolute-loader ("paper tape") blocks, as SIMH's PDP-11 LOAD command
 * expects them: a six-byte header (01, reserved 00, 16-bit byte count that
 * includes the header, 16-bit load address), the data bytes, and a checksum
 * byte chosen so the byte sum of the whole block is zero.  A block with a
 * count of six carries the transfer address and ends the file. */
#define PDP11_LDA_DATA 252u

static bool write_lda_block(FILE *f, const uint8_t *data, uint32_t len,
                            uint16_t org, uint16_t count) {
    uint8_t hdr[6] = { 1u, 0u, (uint8_t)(count & 0xFFu), (uint8_t)(count >> 8),
                       (uint8_t)(org & 0xFFu), (uint8_t)(org >> 8) };
    uint8_t sum = 0;
    for (uint32_t i = 0; i < 6u; i++) sum = (uint8_t)(sum + hdr[i]);
    for (uint32_t i = 0; i < len; i++)  sum = (uint8_t)(sum + data[i]);
    uint8_t csum = (uint8_t)(-sum);
    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) return false;
    if (len && fwrite(data, 1, len, f) != len) return false;
    return fwrite(&csum, 1, 1u, f) == 1u;
}

void cf_bm_pdp11_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                       uint32_t entry_off, uint32_t init_off, bool has_init,
                       const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    bool rt11 = g_cf.pdp11_rt11 != 0;
    const uint32_t code_base = rt11 ? PDP11_SAV_CODE_ORG : PDP11_CODE_ORG;
    uint32_t str_base  = (code_base + code_len + 1u) & ~1u;
    uint32_t data_base = (str_base + str_len + 1u) & ~1u;
    uint32_t end       = data_base + data_used;

    if (end + PDP11_STACK_RESERVE > PDP11_RAM_END)
        cf_die(0, "pdp11: image is %u bytes; it must end below 0x%04x to leave a stack "
               "under the I/O page", end, PDP11_RAM_END - PDP11_STACK_RESERVE);
    if (str_base > 0xFFFFu || data_base > 0xFFFFu || end > 0xFFFFu)
        cf_die(0, "pdp11: image does not fit in the 64 KiB address space");

    /* Startup stub.  The init slot is always two words so the code base is a
     * compile-time constant.  Under RT-11 the monitor owns SP and the program
     * returns through EMT 350, so the stub is only the two calls plus .EXIT. */
    uint8_t stub[PDP11_STUB_LEN];
    Pdp11Buf b = { stub, 0, sizeof(stub) };
    if (!rt11) pdp11_mov(&b, pdp11_imm(PDP11_STACK_TOP), pdp11_r(PDP11_SP));
    uint32_t slot_init = b.off;
    if (has_init) {
        pdp11_jsr(&b, PDP11_R5, pdp11_abs(0));
        put_addr(stub + slot_init + 2u, (uint16_t)(code_base + init_off));
    } else {
        pdp11_nop(&b);
        pdp11_nop(&b);
    }
    uint32_t slot_main = b.off;
    pdp11_jsr(&b, PDP11_R5, pdp11_abs(0));
    put_addr(stub + slot_main + 2u, (uint16_t)(code_base + entry_off));
    if (rt11) {
        pdp11_emt(&b, 0350u);                       /* RT-11 .EXIT */
        if (b.off != PDP11_SAV_STUB_LEN)
            cf_die(0, "pdp11: internal RT-11 stub size mismatch");
    } else {
        cf_pdp11_emit_console_drain(&b);
        pdp11_halt(&b);
        if (b.off != PDP11_STUB_LEN) cf_die(0, "pdp11: internal stub size mismatch");
    }
    uint32_t stub_len = b.off;

    /* Patch a private copy: by this point the JIT slab is no longer writable. */
    uint8_t *image = NULL;
    if (code_len) {
        image = (uint8_t *)malloc(code_len);
        if (!image) cf_die(0, "pdp11: out of memory for the program image");
        memcpy(image, code, code_len);
        cf_pdp11_patch_data(image, (uint16_t)str_base, (uint16_t)data_base);
    }

    /* Assemble the whole image in memory so it can be written either as raw
     * bytes or as absolute-loader blocks. */
    uint32_t img_len = end - PDP11_ORG;
    uint8_t *img = (uint8_t *)calloc(img_len ? img_len : 1u, 1u);
    if (!img) {
        free(image);
        cf_die(0, "pdp11: out of memory for the program image");
    }
    memcpy(img, stub, stub_len);
    if (code_len) memcpy(img + stub_len, image, code_len);
    if (str_len)
        memcpy(img + (str_base - PDP11_ORG), str_pool, str_len);

    bool lda = ends_with(out_path, ".lda") || ends_with(out_path, ".LDA");
    FILE *f = fopen(out_path, "wb");
    if (!f) {
        free(img);
        free(image);
        cf_die(0, "cannot open '%s': %s", out_path, strerror(errno));
    }

    bool ok;
    if (lda) {
        ok = true;
        for (uint32_t i = 0; ok && i < img_len; i += PDP11_LDA_DATA) {
            uint32_t n = img_len - i;
            if (n > PDP11_LDA_DATA) n = PDP11_LDA_DATA;
            ok = write_lda_block(f, img + i, n, (uint16_t)(PDP11_ORG + i),
                                 (uint16_t)(6u + n));
        }
        if (ok) ok = write_lda_block(f, NULL, 0u, (uint16_t)PDP11_ORG, 6u);
    } else if (rt11) {
        /* RT-11 memory image: the load address and the length in 512-byte
         * blocks occupy the first four bytes, the image follows, and the file
         * is padded to a whole number of blocks. */
        uint32_t blocks = (img_len + 4u + 511u) / 512u;
        uint32_t total  = blocks * 512u;
        uint32_t used   = 4u + img_len;
        uint8_t hdr[4] = { (uint8_t)(PDP11_ORG & 0xFFu), (uint8_t)(PDP11_ORG >> 8),
                           (uint8_t)(blocks & 0xFFu), (uint8_t)(blocks >> 8) };
        ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
        if (ok && img_len) ok = fwrite(img, 1, img_len, f) == img_len;
        while (ok && used < total) {
            static const uint8_t zeros[256];
            uint32_t n = total - used;
            if (n > sizeof(zeros)) n = sizeof(zeros);
            ok = fwrite(zeros, 1, n, f) == n;
            used += n;
        }
    } else {
        ok = img_len == 0u || fwrite(img, 1, img_len, f) == img_len;
    }
    if (fclose(f) != 0) ok = false;
    free(img);
    free(image);
    if (!ok) cf_die(0, "failed writing pdp11 image '%s'", out_path);
}
