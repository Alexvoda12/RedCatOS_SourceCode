/* Структуры, union, enum, typedef, возврат структуры, указатель на функцию. */
#include <stdio.h>
enum Color { RED, GREEN = 5, BLUE };
typedef int myint;
typedef struct { int a; int b; } Pair;
struct P { int x; int y; char tag; };
struct P p = {10, 20, 'A'};
union U { int i; char b[4]; };
struct Inner { int k; };
struct Outer { struct Inner in; int m; char c; };
Pair mk(int a, int b) { Pair r; r.a = a; r.b = b; return r; }
int add(int a, int b) { return a + b; }
int (*fp)(int,int) = add;
int main(void) {
    printf("%d %d %d\n", RED, GREEN, BLUE);
    myint x = 7;
    printf("%d\n", x);
    struct P q = p;
    q.x = 100;
    printf("%d %d %d %d\n", p.x, q.x, q.y, q.tag);
    printf("%d\n", sizeof(struct P));
    union U u; u.i = 0x41424344;
    printf("%c%c%c%c\n", u.b[0], u.b[1], u.b[2], u.b[3]);
    Pair pr = mk(3, 4);
    printf("%d %d\n", pr.a, pr.b);
    printf("%d %d\n", fp(10, 20), add(1, 2));
    struct Outer ov;
    ov.in.k = 9; ov.m = 10; ov.c = 'q';
    printf("%d %d %c %d\n", ov.in.k, ov.m, ov.c, sizeof(struct Outer));
    struct Outer *op = &ov;
    op->in.k = 11;
    printf("%d\n", ov.in.k);
    switch (BLUE) {
        case RED: printf("red\n"); break;
        case GREEN: printf("green\n"); break;
        case BLUE: printf("blue\n"); break;
        default: printf("?\n");
    }
    return 0;
}
