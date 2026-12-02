/* Глобалы, массивы, указатели, строки, sizeof. */
#include <stdio.h>
int g = 10;
static int s = 20;
int arr[5] = {1,2,3,4,5};
char msg[] = "hello";
int main(void) {
    printf("%d %d %d\n", g, s, arr[2]);
    printf("%s %d\n", msg, sizeof(msg));
    int *pi = &g; *pi = 42;
    printf("%d %d\n", g, *pi);
    int *ap = arr;
    printf("%d %d\n", ap[1], *(ap+3));
    char c = 'x'; c++;
    printf("%c %d\n", c, c);
    unsigned char uc = 250; uc++;
    printf("%d\n", uc);
    char *s2 = "hey";
    printf("%c%c%c %d\n", s2[0], s2[1], s2[2], s2[3]);
    int arr2[3] = {0};
    arr2[0] += 5; arr2[0] *= 2;
    printf("%d %d %d\n", arr2[0], arr2[1], arr2[2]);
    int i = 3;
    printf("%d %d %d %d\n", i++, i, ++i, i);
    printf("%d %d\n", i--, i);
    return 0;
}
