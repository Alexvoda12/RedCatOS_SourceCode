/* Арифметика, приоритеты, сдвиги, побитовые, сравнения. */
#include <stdio.h>
int main(void) {
    printf("%d %d %d %d\n", 1+2*3, (1+2)*3, 10/3, 10%3);
    printf("%d %d\n", 1 << 4, 256 >> 3);
    printf("%d %d %d\n", 1 < 2, 2 <= 2, 3 > 4);
    printf("%d %d %d\n", 5 & 3, 5 | 3, 5 ^ 3);
    printf("%d %d\n", !0, ~0);
    printf("%d %d\n", -5, +7);
    printf("%d %d\n", -7 / 2, -7 % 2);
    unsigned u = 4294967295u;
    printf("%u %d\n", u, (int)u);
    printf("%d %d\n", 10 - 3 - 2, 100 / 10 / 2);
    printf("%d %d %d\n", 1 && 2, 0 || 0, 5 > 3 ? 1 : 2);
    return 0;
}
