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

static bool write_zeros(FILE *f, uint32_t count) {
    static const uint8_t zeros[256];
    while (count) {
        size_t n = count < sizeof(zeros) ? count : sizeof(zeros);
        if (fwrite(zeros, 1, n, f) != n) return false;
        count -= (uint32_t)n;
    }
    return true;
}

/* rel16-free helper: patch the 16-bit extension word at `off`. */
static void put_addr(uint8_t *p, uint16_t addr) {
    p[0] = (uint8_t)(addr & 0xFFu);
    p[1] = (uint8_t)((addr >> 8) & 0xFFu);
}

void cf_bm_pdp11_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                       uint32_t entry_off, uint32_t init_off, bool has_init,
                       const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    const uint32_t code_base = PDP11_CODE_ORG;
    uint32_t str_base  = (code_base + code_len + 1u) & ~1u;
    uint32_t data_base = (str_base + str_len + 1u) & ~1u;
    uint32_t end       = data_base + data_used;

    if (end + PDP11_STACK_RESERVE > PDP11_RAM_END)
        cf_die(0, "pdp11: image is %u bytes; it must end below 0x%04x to leave a stack "
               "under the I/O page", end, PDP11_RAM_END - PDP11_STACK_RESERVE);
    if (str_base > 0xFFFFu || data_base > 0xFFFFu || end > 0xFFFFu)
        cf_die(0, "pdp11: image does not fit in the 64 KiB address space");

    /* Startup stub.  The init slot is always two words so the code base is a
     * compile-time constant. */
    uint8_t stub[PDP11_STUB_LEN];
    Pdp11Buf b = { stub, 0, sizeof(stub) };
    pdp11_mov(&b, pdp11_imm(PDP11_STACK_TOP), pdp11_r(PDP11_SP));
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
    pdp11_halt(&b);
    if (b.off != PDP11_STUB_LEN) cf_die(0, "pdp11: internal stub size mismatch");

    /* Patch a private copy: by this point the JIT slab is no longer writable. */
    uint8_t *image = NULL;
    if (code_len) {
        image = (uint8_t *)malloc(code_len);
        if (!image) cf_die(0, "pdp11: out of memory for the program image");
        memcpy(image, code, code_len);
        cf_pdp11_patch_data(image, (uint16_t)str_base, (uint16_t)data_base);
    }

    FILE *f = fopen(out_path, "wb");
    if (!f) {
        free(image);
        cf_die(0, "cannot open '%s': %s", out_path, strerror(errno));
    }

    bool ok = fwrite(stub, 1, sizeof(stub), f) == sizeof(stub);
    if (ok && code_len) ok = fwrite(image, 1, code_len, f) == code_len;
    if (ok) ok = write_zeros(f, str_base - (code_base + code_len));
    if (ok && str_len) ok = fwrite(str_pool, 1, str_len, f) == str_len;
    if (ok) ok = write_zeros(f, data_base - (str_base + str_len));
    if (ok) ok = write_zeros(f, data_used);
    if (fclose(f) != 0) ok = false;
    free(image);
    if (!ok) cf_die(0, "failed writing pdp11 image '%s'", out_path);
}
