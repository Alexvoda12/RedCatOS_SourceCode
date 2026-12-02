/* Гостевой показательный тест /bin/cc (QEMU, make cc-test).
 * Каждая строка вывода — якорь для grep в.serial-логе. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int fib(int n) { if (n < 2) return n; return fib(n-1) + fib(n-2); }

struct Point { int x; int y; };
struct Point mkpoint(int x, int y) { struct Point p; p.x = x; p.y = y; return p; }

int main(int argc, char **argv) {
    printf("cc-g1: args=%d first=%s\n", argc, argc > 1 ? argv[1] : "-");
    printf("cc-g1: fib(10)=%d\n", fib(10));
    int i, sum = 0;
    for (i = 1; i <= 100; i++) sum += i;
    printf("cc-g1: sum1..100=%d\n", sum);
    struct Point p = mkpoint(30, 12);
    printf("cc-g1: point=%d,%d size=%d\n", p.x, p.y, (int)sizeof(struct Point));
    char *buf = (char *)malloc(32);
    strcpy(buf, "RedCat");
    strcat(buf, "OS");
    printf("cc-g1: str=%s len=%d\n", buf, strlen(buf));
    free(buf);
    int tbl[4] = {2, 4, 6, 8};
    int total = 0;
    i = 0;
    while (i < 4) { total += tbl[i]; i++; }
    printf("cc-g1: table=%d\n", total);
    switch (total % 3) {
        case 0: printf("cc-g1: switch=multiple-of-3\n"); break;
        case 1: printf("cc-g1: switch=one\n"); break;
        default: printf("cc-g1: switch=two\n");
    }
    printf("cc-g1: done\n");
    return 0;
}
