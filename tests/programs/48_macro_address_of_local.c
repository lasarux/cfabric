/* A macro-expanded `&local` must spill that local to memory.
 *
 * The address-taken prescan only sees raw tokens, so `&(out)` inside
 * GET16 is invisible to it.  Before the on-demand spilling fix, the
 * argument stayed a Flip-Flop and synthesis rejected the address-of. */
#include <stdio.h>

static void store_pair(const unsigned char *p, unsigned *out) {
    *out = (unsigned)p[0] | ((unsigned)p[1] << 8);
}

#define GET16(p, out) store_pair((p), (unsigned *)&(out))

int main(void) {
    unsigned char buf[2] = {0x34, 0x12};
    unsigned v = 7;
    unsigned w = 0;

    GET16(buf, v);
    GET16(buf, w);
    printf("%u %u\n", v, w);
    return v == 0x1234 && w == 0x1234 ? 0 : 1;
}
