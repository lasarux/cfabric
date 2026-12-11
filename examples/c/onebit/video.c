#include "onebit.h"

uint8_t onebit_pixel(const OneBit *machine, int x, int y) {
    if (x < 0 || x >= OB_FB_WIDTH || y < 0 || y >= OB_FB_HEIGHT) return 0;
    return onebit_mem_get(machine, (uint16_t)(OB_FB_BASE + y * OB_FB_WIDTH + x));
}

uint32_t onebit_frame_hash(const OneBit *machine) {
    uint32_t hash = 2166136261u;
    for (int y = 0; y < OB_FB_HEIGHT; y++) {
        for (int x = 0; x < OB_FB_WIDTH; x++) {
            hash ^= onebit_pixel(machine, x, y);
            hash *= 16777619u;
        }
    }
    return hash;
}

void onebit_render(const OneBit *machine, FILE *out) {
    /* Two pixel rows per text row, using the upper/lower half blocks. */
    fputs("\x1b[H", out);
    for (int y = 0; y + 1 < OB_FB_HEIGHT; y += 2) {
        for (int x = 0; x < OB_FB_WIDTH; x++) {
            int top = onebit_pixel(machine, x, y);
            int bottom = onebit_pixel(machine, x, y + 1);
            if (top && bottom) fputs("\xE2\x96\x88", out);      /* full block */
            else if (top) fputs("\xE2\x96\x80", out);           /* upper half */
            else if (bottom) fputs("\xE2\x96\x84", out);        /* lower half */
            else fputc(' ', out);
        }
        fputc('\n', out);
    }
}
