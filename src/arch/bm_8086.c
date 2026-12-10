/* ============================================================================
 * CFabric — Intel 8086 MS-DOS .COM image writer
 *
 * A .COM file is a flat binary loaded at offset 0x0100 of a fresh segment,
 * with CS = DS = ES = SS.  The writer prepends a 14-byte startup stub:
 *
 *   0x0100  mov sp, 0xFFFE          ; explicit stack top (BC FE FF)
 *   0x0103  cld                     ; DOS does not promise DF = 0 (FC)
 *   0x0104  call init               ; global initializers, or NOPs
 *   0x0107  call main               ; entry point
 *   0x010A  mov ah, 4Ch             ; DOS terminate, returning AL
 *   0x010C  int 21h
 *
 * Compiled code starts at 0x010E, followed by the string pool and the global
 * data arena.  Offsets are patched before the file is written because both
 * bases depend on the final code size.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "i8086_enc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Leave room below SP for the program's stack.  A .COM has at most 64 KiB of
 * segment, so the data image must stop well before 0xFFFE. */
#define I8086_STACK_RESERVE 0x1000u

static bool ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), xl = strlen(suf);
    return sl >= xl && strcmp(s + sl - xl, suf) == 0;
}

static bool write_zeros(FILE *f, uint32_t count) {
    static const uint8_t zeros[256];
    while (count) {
        size_t n = count < sizeof(zeros) ? count : sizeof(zeros);
        if (fwrite(zeros, 1, n, f) != n) return false;
        count -= (uint32_t)n;
    }
    return true;
}

static void put_rel16(uint8_t *p, uint32_t call_off, uint32_t target_abs) {
    /* call_off is the offset of the E8 opcode within the .COM image. */
    uint16_t rel = (uint16_t)((int32_t)target_abs - (int32_t)(I8086_COM_ORG + call_off + 3u));
    p[0] = (uint8_t)(rel & 0xFFu);
    p[1] = (uint8_t)((rel >> 8) & 0xFFu);
}

void cf_bm_i8086_write_com(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    if (ends_with(out_path, ".exe") || ends_with(out_path, ".EXE"))
        cf_die(0, "8086: MZ .EXE output is not implemented yet; write a .COM image");

    const uint32_t code_base = I8086_COM_CODE_ORG;
    uint32_t str_base  = (code_base + code_len + 1u) & ~1u;
    uint32_t data_base = (str_base + str_len + 1u) & ~1u;
    uint32_t end       = data_base + data_used;

    if (end + I8086_STACK_RESERVE > 0x10000u)
        cf_die(0, "8086: image is %u bytes; it must fit below 0x%04x to leave a stack",
               end, 0x10000u - I8086_STACK_RESERVE);
    if (str_base > 0xFFFFu || data_base > 0xFFFFu || end > 0xFFFFu)
        cf_die(0, "8086: image does not fit in a 64 KiB DOS segment");

    uint8_t stub[I8086_COM_STUB_LEN];
    uint32_t p = 0;
    stub[p++] = 0xBC;                          /* mov sp, imm16 */
    stub[p++] = 0xFE; stub[p++] = 0xFF;
    stub[p++] = 0xFC;                          /* cld */
    if (has_init) {
        uint32_t call = p;
        stub[p++] = 0xE8; p += 2;              /* call init */
        put_rel16(stub + call + 1u, call, code_base + init_off);
    } else {
        stub[p++] = 0x90; stub[p++] = 0x90; stub[p++] = 0x90;
    }
    {
        uint32_t call = p;
        stub[p++] = 0xE8; p += 2;              /* call main */
        put_rel16(stub + call + 1u, call, code_base + entry_off);
    }
    stub[p++] = 0xB4; stub[p++] = 0x4C;        /* mov ah, 4Ch */
    stub[p++] = 0xCD; stub[p++] = 0x21;        /* int 21h */
    if (p != I8086_COM_STUB_LEN) cf_die(0, "8086: internal stub size mismatch");

    /* String and global references are absolute segment offsets whose bases
     * are only known now, after the final code size.  Patch a private copy:
     * by this point the JIT slab is no longer writable. */
    uint8_t *image = NULL;
    if (code_len) {
        image = (uint8_t *)malloc(code_len);
        if (!image) cf_die(0, "8086: out of memory for the .COM image");
        memcpy(image, code, code_len);
        cf_i8086_patch_data(image, (uint16_t)str_base, (uint16_t)data_base);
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
    if (!ok) cf_die(0, "failed writing 8086 .COM image '%s'", out_path);
}
