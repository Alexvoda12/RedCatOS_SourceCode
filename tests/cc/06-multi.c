/* Многомерные массивы, массив указателей, «спираль декларатора», юнион. */
#include <stdio.h>
int a2[2][3] = {{1,2,3},{4,5,6}};
int *rows[2];
int main(void) {
    rows[0] = a2[0]; rows[1] = a2[1];
    printf("%d %d %d\n", a2[1][2], rows[1][0], *(*(a2+1)+1));
    printf("%d %d\n", sizeof(a2), sizeof(a2[0]));
    int (*pa)[3] = a2;
    printf("%d %d\n", pa[0][1], (*(pa+1))[2]);
    int i, grid[2][2];
    for (i = 0; i < 2; i++) {
        int j;
        for (j = 0; j < 2; j++) grid[i][j] = i * 2 + j;
    }
    printf("%d %d %d\n", grid[0][0], grid[1][0], grid[1][1]);
    char *cs[3] = {"aa", "bb", "cc"};
    printf("%s%s%s\n", cs[0], cs[1], cs[2]);
    return 0;
}
