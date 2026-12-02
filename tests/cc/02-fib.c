/* Рекурсия, циклы, break/continue, switch в два прохода. */
#include <stdio.h>
int fib(int n) { if (n < 2) return n; return fib(n-1) + fib(n-2); }
int gcd(int a, int b) {
    while (b != 0) { int t = a % b; a = b; b = t; }
    return a;
}
int main(void) {
    int i;
    for (i = 0; i < 10; i++) printf("%d ", fib(i));
    printf("\n");
    printf("%d %d\n", gcd(48, 18), gcd(17, 5));
    int k = 0, sum = 0;
    while (1) { k++; if (k > 5) break; if (k % 2) continue; sum += k; }
    printf("%d %d\n", k, sum);
    int n = 0;
    do { n++; } while (n < 4);
    printf("%d\n", n);
    int t = 0, m;
    for (m = 0; m < 9; m++) {
        switch (m % 3) {
            case 0: t += 1; break;
            case 1: t += 10; break;
            default: t += 100;
        }
    }
    printf("%d\n", t);
    return 0;
}
