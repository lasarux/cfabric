/* ============================================================================
 * CFabric - Bare-Metal IA-32 ELF32 Writer (Multiboot1)
 *
 * Bootable directly by QEMU:
 *   qemu-system-i386 -kernel x.elf -nographic -no-reboot \
 *       -device isa-debug-exit,iobase=0xf4,iosize=0x04
 *
 * Layout:
 *   0x00100000 : Multiboot1 header + 32-bit entry stub + compiled code
 *   0x00180000 : string literal pool
 *   0x00400000 : zero-initialized global/static data arena
 *   0x00800000 : top of stack
 *
 * The stub sets esp, clears ebp, calls the optional initializer core and
 * then main()/kmain(), and reports the return value through QEMU's
 * isa-debug-exit port (0xF4) as (value << 1) | 1.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf32Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} Elf32Phdr;

#define SEG_FILE   0x1000u

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

void cf_bm_x86_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                        uint32_t entry_off, uint32_t init_off, bool has_init,
                        const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[64];
    memset(stub, 0, sizeof(stub));
    uint32_t p = 0;

    /* Multiboot1 header: magic, flags = 0, checksum. */
    uint32_t magic = 0x1BADB002u;
    put32le(stub + p, magic); p += 4;
    put32le(stub + p, 0u);    p += 4;
    put32le(stub + p, (uint32_t)(-(int32_t)magic)); p += 4;

    /* Entry code starts 12 bytes in (e_entry = BM_X86_CODE_BASE + 12). */
    stub[p++] = 0xBC; put32le(stub + p, (uint32_t)BM_X86_STACK_TOP); p += 4; /* mov esp, imm32 */
    stub[p++] = 0x31; stub[p++] = 0xED;                                     /* xor ebp, ebp */
    stub[p++] = 0xFC;                                                      /* cld */

    uint32_t init_call = 0, main_call = 0;
    if (has_init) { stub[p++] = 0xE8; init_call = p; p += 4; }
    stub[p++] = 0xE8; main_call = p; p += 4;                               /* call main */

    stub[p++] = 0xBA; put32le(stub + p, 0xF4u); p += 4;                     /* mov edx, 0xF4 */
    stub[p++] = 0xEF;                                                      /* out dx, eax */
    /* QEMU's isa-debug-exit turns the value into (value << 1) | 1. */
    stub[p++] = 0xFA; stub[p++] = 0xF4;                                     /* cli; hlt */
    stub[p++] = 0xEB; stub[p++] = 0xFD;                                     /* jmp $ */

    uint32_t stub_len = p;
    /* Calls are relative to the end of the 5-byte call instruction. */
    put32le(stub + main_call, (stub_len + entry_off) - (main_call + 4));
    if (has_init) put32le(stub + init_call, (stub_len + init_off) - (init_call + 4));

    uint32_t code_sz = stub_len + code_len;
    if (code_sz > (uint32_t)(BM_X86_STR_BASE - BM_X86_CODE_BASE))
        cf_die(0, "IA-32: code (%u B) overruns the string pool at 0x%llx", code_sz,
               (unsigned long long)BM_X86_STR_BASE);
    if (str_len > (uint32_t)(BM_X86_DATA_BASE - BM_X86_STR_BASE))
        cf_die(0, "IA-32: string pool (%u B) overruns the data arena", str_len);
    if ((uint64_t)data_used > BM_X86_STACK_TOP - BM_X86_DATA_BASE)
        cf_die(0, "IA-32: data arena (%u B) overruns the stack", data_used);

    uint16_t phnum = 1;
    if (str_len)   phnum++;
    if (data_used) phnum++;

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1;    /* ELFCLASS32 */
    eh.e_ident[5] = 1;    /* ELFDATA2LSB */
    eh.e_ident[6] = 1;    /* EV_CURRENT */
    eh.e_type      = 2;   /* ET_EXEC */
    eh.e_machine   = 3;   /* EM_386 */
    eh.e_version   = 1;
    eh.e_entry     = (uint32_t)BM_X86_CODE_BASE + 12u;
    eh.e_phoff     = sizeof(Elf32Ehdr);
    eh.e_ehsize    = sizeof(Elf32Ehdr);
    eh.e_phentsize = sizeof(Elf32Phdr);
    eh.e_phnum     = phnum;

    Elf32Phdr ph[3];
    memset(ph, 0, sizeof(ph));
    uint32_t str_file = (SEG_FILE + code_sz + 15u) & ~15u;
    ph[0].p_type = 1; ph[0].p_offset = SEG_FILE;
    ph[0].p_vaddr = ph[0].p_paddr = (uint32_t)BM_X86_CODE_BASE;
    ph[0].p_filesz = ph[0].p_memsz = code_sz;
    ph[0].p_flags = 7; /* R|W|X */
    ph[0].p_align = 0x1000;
    int idx = 1;
    if (str_len) {
        ph[idx].p_type = 1; ph[idx].p_offset = str_file;
        ph[idx].p_vaddr = ph[idx].p_paddr = (uint32_t)BM_X86_STR_BASE;
        ph[idx].p_filesz = ph[idx].p_memsz = str_len;
        ph[idx].p_flags = 4; /* R */
        ph[idx].p_align = 0x1000;
        idx++;
    }
    if (data_used) {
        ph[idx].p_type = 1; ph[idx].p_offset = str_file + str_len;
        ph[idx].p_vaddr = ph[idx].p_paddr = (uint32_t)BM_X86_DATA_BASE;
        ph[idx].p_filesz = 0;
        ph[idx].p_memsz = data_used;
        ph[idx].p_flags = 6; /* R|W */
        ph[idx].p_align = 0x1000;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(ph, sizeof(ph[0]), phnum, fp);
    cf_write_zeros(fp, SEG_FILE - (sizeof(eh) + phnum * sizeof(ph[0])));
    fwrite(stub, 1, stub_len, fp);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_len) {
        cf_write_zeros(fp, str_file - (SEG_FILE + code_sz));
        fwrite(str_pool, 1, str_len, fp);
    }
    fclose(fp);
}
