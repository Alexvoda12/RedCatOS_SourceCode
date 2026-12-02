/* pwd.c — напечатать рабочий каталог (Этап 10).
 *
 * Самая маленькая утилита в системе: путь целиком хранит ядро (поле
 * task->cwd), а getcwd просто отдаёт его копию. Ровно так же устроено
 * у Linux — пользовательская программа никогда не «помнит», где она.
 */
#include "stdio.h"
#include "syscall.h"
#include "string.h"   /* strerror: текст ошибки вместо "error -2" */

int main(void)
{
    char cwd[128];
    int n = getcwd(cwd, sizeof(cwd));

    if (n < 0) {
        fprintf(2, "pwd: cannot get current directory: %s\n", strerror(-n));
        return 1;
    }
    /* Этап 20: наружу — как в Windows: «C:\home\bob», диск и обратные
     * слэши. Ядро хранит канон «/»-вида, это чисто внешний вид. */
    printf("C:");
    for (int i = 0; cwd[i]; i++)
        putchar(cwd[i] == '/' ? '\\' : cwd[i]);
    putchar('\n');
    return 0;
}
