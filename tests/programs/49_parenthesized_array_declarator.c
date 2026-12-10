/* Parenthesized declarators with an array suffix: `(name[])`.
 *
 * The shell amalgamation uses `static const char *(azHelp[])`; the
 * declarator parser used to stop at the '[' and demand a ')'. */
#include <stdio.h>

static const char *(azHelp[]) = {
    "alpha",
    "beta",
    0
};

typedef int (row_t)[3];

static int sum(int (a[]), int n) {
    int s = 0;
    for (int i = 0; i < n; i++) s += a[i];
    return s;
}

int main(void) {
    row_t m = {1, 2, 3};
    int v[] = {4, 5, 6};
    printf("%d %s %s %d %d\n", (int)(sizeof(azHelp) / sizeof(azHelp[0])) - 1,
           azHelp[0], azHelp[1], m[0] + m[1] + m[2], sum(v, 3));
    return 0;
}
