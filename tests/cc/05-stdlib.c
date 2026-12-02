/* Строковые функции и куча malloc/free, atoi, rand/srand. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct Node { int val; struct Node *next; };
struct Node *mk(int v, struct Node *n) {
    struct Node *p = (struct Node *)malloc(sizeof(struct Node));
    p->val = v; p->next = n;
    return p;
}
int main(void) {
    char buf[64];
    strcpy(buf, "abc");
    strcat(buf, "def");
    printf("%s %d\n", buf, strlen(buf));
    printf("%d %d %d\n", strcmp("a","b") < 0, strncmp("abc","abd",2) == 0,
           (int)strchr(buf,'c') != 0);
    printf("%s\n", strstr(buf, "cd") + 1);
    char *heap = (char *)malloc(16);
    memset(heap, 'z', 4); heap[4] = 0;
    printf("%s\n", heap);
    free(heap);
    printf("%d %d\n", atoi("123x"), atoi("-7"));
    srand(42);
    int r = rand();
    srand(42);
    printf("%d %d\n", r == rand(), r >= 0);
    struct Node *l = 0;
    int i;
    for (i = 1; i <= 4; i++) l = mk(i, l);
    int sum = 0;
    while (l) { sum = sum * 10 + l->val; l = l->next; }
    printf("%d\n", sum);
    printf("%d %d\n", sizeof(struct Node), (int)sizeof(long));
    return 0;
}
