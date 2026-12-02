/* version.h — единственный источник версии RedCatOS.
 *
 * Зачем отдельный файл на одну строку: версия должна жить в двух местах —
 * в приветствии загрузки (kmain) и в /proc/version. Дублировать строку
 * в двух .c значит однажды обновить одно и забыть второе, а «система,
 * которая врёт о себе» — худший вид расхождения.
 */
#ifndef REDCATOS_VERSION_H
#define REDCATOS_VERSION_H

#define REDCATOS_VERSION "0.11"      /* этап: 11 (init / rc / /proc / shutdown) */

#endif /* REDCATOS_VERSION_H */
