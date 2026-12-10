/* hello_8086.c — smallest useful MS-DOS real-mode demo.
 *
 *   cfabric --arch=8086 -o hello.com examples/hello_8086.c
 *   cfabric --arch=8086 -o hello.exe examples/hello_8086.c
 *   dosbox -c "mount c ." -c "c:" -c "hello.com" -c "exit"
 *
 * Only INT 21h console output is used, so the image runs on any MS-DOS
 * (or DOSBox) from 8086 upwards.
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

    print("CFabric -- Intel 8086 / MS-DOS\r\n");
    print("Fibonacci:");
    for (i = 0; i < 10; i++) {
        unsigned int next;
        putchar(' ');
        print_u16(a);
        next = a + b;
        a = b;
        b = next;
    }
    print("\r\n16-bit ints and pointers, one 64 KiB segment.\r\n");
    return 0;
}
