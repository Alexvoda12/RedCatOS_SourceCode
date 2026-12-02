/* id.c — показать текущего пользователя (Этап 10).
 *
 * Вся цепочка «кем я являюсь» здесь на виду: ядро отдаёт uid/gid
 * (поле в struct task, унаследованное от родителя при fork), а имя —
 * уже пользовательская забота: /etc/passwd ищется в libc (pw.c), потому
 * что ядро про «имена пользователей» знать не обязано. Разделение
 * «ядро считает числа, утилиты читают базу» — центральная идея UNIX.
 *
 * SIMPLIFIED: групп нет вообще (/etc/group отсутствует), поэтому gid
 * печатается без имени; эффективного uid нет — печатаем только один.
 */
#include "stdio.h"
#include "pwd.h"
#include "syscall.h"

int main(void)
{
    int uid = getuid();
    int gid = getgid();
    struct pw_entry e;

    if (pw_getpwuid(uid, &e) == 0)
        printf("uid=%d(%s) gid=%d\n", uid, e.name, gid);
    else
        printf("uid=%d gid=%d\n", uid, gid);   /* uid вне /etc/passwd */
    return 0;
}
