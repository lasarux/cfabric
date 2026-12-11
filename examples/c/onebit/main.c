#include "onebit.h"
#include "carts/pattern.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define ob_sleep_ms(ms) ((void)(ms))
#else
#include <unistd.h>
#define ob_sleep_ms(ms) usleep((unsigned)(ms) * 1000u)
#endif

static void usage(void) {
    fprintf(stderr,
            "usage: onebit [options]\n"
            "  --frames N    number of frames to run (default 60)\n"
            "  --steps N     instructions per frame (default 200000)\n"
            "  --fps N       terminal frames per second, 0 for none (default 30)\n"
            "  --input HEX   input button bits (default 0)\n"
            "  --headless    print frame hashes instead of drawing\n"
            "  --dump        print the final framebuffer as text\n");
}

int main(int argc, char **argv) {
    int frames = 60, fps = 30;
    long steps = 200000;
    int input = 0;
    int headless = 0, dump = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--headless")) headless = 1;
        else if (!strcmp(argv[i], "--dump")) dump = 1;
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--steps") && i + 1 < argc) steps = atol(argv[++i]);
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input = (int)strtol(argv[++i], NULL, 16);
        else { usage(); return 1; }
    }

    OneBit machine;
    onebit_reset(&machine);
    machine.input = (uint8_t)input;
    if (!onebit_load(&machine, pattern_cart)) {
        fprintf(stderr, "onebit: cannot load the cartridge\n");
        return 1;
    }

    for (int frame = 0; frame < frames && !machine.halted; frame++) {
        for (long step = 0; step < steps && !machine.halted; step++) onebit_step(&machine);
        if (headless) {
            printf("frame %d hash %08x cycles %llu\n", frame, onebit_frame_hash(&machine),
                   (unsigned long long)machine.bit_cycles);
        } else {
            onebit_render(&machine, stdout);
            fflush(stdout);
            if (fps > 0) ob_sleep_ms(1000 / fps);
        }
    }
    if (dump) {
        for (int y = 0; y < OB_FB_HEIGHT; y++) {
            for (int x = 0; x < OB_FB_WIDTH; x++) putchar(onebit_pixel(&machine, x, y) ? '#' : '.');
            putchar('\n');
        }
    }
    return 0;
}
