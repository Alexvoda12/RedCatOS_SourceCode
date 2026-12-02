/* pwd.h — учётные записи /etc/passwd и /etc/shadow (Этап 10).
 *
 * ФОРМАТЫ (классика UNIX, поле через двоеточие):
 *   /etc/passwd   имя : x : uid : gid : gecos : home : shell
 *   /etc/shadow   имя : соль : хэш
 *
 * Символ 'x' в passwd значит «настоящий пароль лежит в shadow» — так
 * разделение произошло ещё в 1990-х: passwd обязан быть читаемым всем
 * (на нём стоят NSS/идентификаторы), а секрет — нет. Мы повторяем это
 * разделение, хотя и без DAC-проверок при чтении.
 *
 * SIMPLIFIED (честно, см. docs §12.5):
 *   · хэш — НЕ криптографический: FNV-1a 64 по «salt+pass+salt».
 *     Реальный Linux пишет $6$ (sha512crypt) с итерациями. Здесь цель —
 *     показать строение записи «соль:хэш» и что пароль не хранят
 *     открытым текстом, а не обеспечить стойкость к перебору;
 *   · нет NSS/других провайдеров, только эти два файла;
 *   · getlogin() кэширует результат навсегда — новая учётка видна лишь
 *     в следующем процессе.
 */
#ifndef EDU_PWD_H
#define EDU_PWD_H

#define PW_NAME_MAX 32
#define PW_PATH_MAX 64

struct pw_entry {
    char name[PW_NAME_MAX];
    int  uid;
    int  gid;
    char home[PW_PATH_MAX];
    char shell[PW_PATH_MAX];
};

/* Найти запись в /etc/passwd. 0 — найдено (out заполнен), -1 — нет. */
int pw_getpwnam(const char *name, struct pw_entry *out);
int pw_getpwuid(int uid, struct pw_entry *out);

/* Перебор учётных записей по номеру: pw_enum(0,..), pw_enum(1,..), …
 * 0 — запись с таким номером есть (out заполнен), -1 — исчерпаны/нет
 * файла. Нужен gui-логину: список пользователей для выпадающей
 * стрелки поля «Логин» (docs §27.9). */
int pw_enum(int n, struct pw_entry *out);

/* Имя текущего пользователя (по getuid() через /etc/passwd). Если uid
 * не найден — «root» для 0 и «user» для всех остальных. Кэш в статике:
 * строка живёт до конца процесса. */
const char *getlogin(void);

/* Достать поле из /etc/shadow: запись «имя:соль:хэш» → в out «соль:хэш».
 * 0 — найдено, -1 — записи нет (трактуем как «пароль не задан»). */
int pw_shadow(const char *name, char *out, int max);

/* Есть ли имя в /etc/rudoers — вправе ли вызывающий поднимать
 * привилегии через su/rudo (§12.19). 1 — да (или первое слово строки —
 * ALL), 0 — нет либо файла нет вовсе (тогда привилегий ни у кого).
 * Формат строки — «первое слово = имя/ALL, хвост игнорируется»:
 * дружит с классическим «alex ALL=(ALL) ALL». */
int pw_rudoers(const char *name);

/* Первый свободный uid для userscontrol add: максимум по /etc/passwd + 1,
 * меньше 1000 — ниже живут системные учётки (SIMPLIFIED: нет
 * /etc/login.defs с диапазонами и нет /etc/group, gid = uid). */
int pw_nextuid(void);

/* Посчитать хэш: 16 hex-символов в out (всегда с '\0').
 * Схема и «почему так» — комментарий в pwd.c и шапке этого файла. */
void pw_hash(const char *salt, const char *pass, char *out, int outsz);

/* Сверить пароль с полем «соль:хэш» из shadow. 1 — подошёл.
 * Пустое поле (или отсутствующая запись) = пароль не задан → принимается
 * только пустая строка. */
int pw_check(const char *rec, const char *pass);

/* Собрать соль из n символов hex в out (out[n] = '\0'). Источник
 * энтропии — pid процесса (SIMPLIFIED: ГПСЧ нет, см. шапку). */
void pw_makesalt(char *out, int n);

#endif /* EDU_PWD_H */
