/* hello_pdp11.c — smallest useful PDP-11 demo.
 *
 *   cfabric --arch=pdp11 -o hello.bin examples/hello_pdp11.c
 *   tests/pdp11_run hello.bin          # in-tree runner
 *   simh> load 01000 hello.bin
 *   simh> run 01000
 *
 * Only the DL11 console registers are used, so the image needs no operating
 * system: it runs on real hardware, under SIMH, and in tests/pdp11_run.c.
 */
int putchar(int c);

static void print(const char *s) {
    while (*s) putchar(*s++);
}

static void print_u16(unsigned int n) {
    char buf[6];
    int i = 0;
    if (n == 0) {
        putchar('0');
        return;
    }
    while (n) {
        buf[i++] = (char)('0' + n % 10);
        n /= 10;
    }
    while (i) putchar(buf[--i]);
}

int main(void) {
    unsigned int a = 0, b = 1;
    int i;

    print("CFabric -- Digital PDP-11\r\n");
    print("Fibonacci:");
    for (i = 0; i < 10; i++) {
        unsigned int next;
        putchar(' ');
        print_u16(a);
        next = a + b;
        a = b;
        b = next;
    }
    print("\r\n16-bit ints and pointers, 64 KiB address space.\r\n");
    return 0;
}
