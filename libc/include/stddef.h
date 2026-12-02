/* stddef.h — типы, без которых не обходится НИКАКИЙ код: size_t, NULL,
 * offsetof. Как и stdint — свой, а не хостовый (см. комментарий там). */
#ifndef EDU_STDDEF_H
#define EDU_STDDEF_H

/* Режим хост-теста (см. комментарий в stdint.h): системные заголовки
 * x86_64 linux просят <stddef.h> (ptrdiff_t, wchar_t), и через -I увидают
 * наш; в этом режиме добавляем то, чего в целевом варианте нет. */
#ifdef EDU_STDINC_HOST
typedef __PTRDIFF_TYPE__ ptrdiff_t;
typedef __WCHAR_TYPE__   wchar_t;
#endif

/* __SIZE_TYPE__ — макрос компилятора: он точно знает, во что превратить
 * sizeof (на i386 это unsigned int). Писать его руками — считать за gcc. */
typedef __SIZE_TYPE__ size_t;

#define NULL ((void *)0)

/* «смещение поля от начала структуры» — вычисляется компилятором
 * без касания памяти (NUll-базовый offsetof — классика C). */
#define offsetof(type, member) ((size_t)&(((type *)0)->member))

#endif /* EDU_STDDEF_H */
