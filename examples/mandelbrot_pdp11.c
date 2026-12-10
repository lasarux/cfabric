/* mandelbrot_pdp11.c — 16-bit fixed-point Mandelbrot for a VT52-class terminal.
 *
 *   cfabric --arch=pdp11 -o mandel.bin examples/mandelbrot_pdp11.c
 *   tests/pdp11_run mandel.bin
 *
 * No floating point and no 32-bit integers: z and c are 6.6 fixed point
 * (64 = 1.0), which keeps every square inside 16 bits.  The bounds are
 * checked before squaring, so |z| never exceeds 2 while the multiply runs.
 */
int putchar(int c);

static void print(const char *s) {
    while (*s) putchar(*s++);
}

int main(void) {
    const char *ramp = " .:-=+*#%@";
    int py, px;

    print("CFabric -- PDP-11 Mandelbrot (16-bit fixed point)\r\n");
    for (py = 0; py < 22; py++) {
        int cy = (py - 11) * 7;                  /* -1.2 .. 1.2 */
        for (px = 0; px < 78; px++) {
            int cx = -134 + (px * 7) / 3;        /* -2.1 .. 0.7 */
            int zx = 0, zy = 0, i;

            for (i = 0; i < 32; i++) {
                int x2, y2;
                if (zx > 128 || zx < -128 || zy > 128 || zy < -128)
                    break;                        /* |z| > 2 */
                x2 = (zx * zx) >> 6;
                y2 = (zy * zy) >> 6;
                if (x2 + y2 > 256) break;         /* |z|^2 > 4 */
                zy = ((zx * zy) >> 5) + cy;       /* 2*zx*zy + cy */
                zx = x2 - y2 + cx;                /* zx^2 - zy^2 + cx */
            }
            putchar(ramp[i < 9 ? i : 9]);
        }
        print("\r\n");
    }
    return 0;
}
