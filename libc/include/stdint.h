/* stdint.h — фиксированные типы для user-программ.
 *
 * Это НЕ хостовый <stdint.h>: user-код собирается с -nostdinc (см.
 * Makefile) и хостовых заголовков не видит вообще. Иначе «своя libc»
 * молча свелась бы к системной — и мы бы не заметили.
 */
#ifndef EDU_STDINT_H
#define EDU_STDINT_H

/* Режим хост-теста (tools/tls_hosttest.c, цель tls-hosttest): наши же
 * libc-заголовки компилируются под x86_64 linux, где системные
 * netdb.h/sys/socket.h приносят СВОЙ uint64_t (unsigned long!) — наше
 * «unsigned long long» с ним несовместимо, и gcc падает на конфликте
 * typedef'ов. Поэтому в этом режиме типы берутся из макросов компилятора:
 * они дают ровно те же типы, что и системный <stdint.h>, и C11 разрешает
 * повторные typedef'ы ОДИНАКОВОГО типа. На целевую ОС режим не применяется. */
#ifdef EDU_STDINC_HOST

typedef unsigned char      uint8_t;
typedef unsigned short     uint16_t;
typedef unsigned int       uint32_t;
typedef __UINT64_TYPE__    uint64_t;

typedef signed char        int8_t;
typedef short              int16_t;
typedef int                int32_t;
typedef __INT64_TYPE__     int64_t;

typedef __UINTPTR_TYPE__   uintptr_t;
typedef __INTPTR_TYPE__    intptr_t;

#else

typedef unsigned char      uint8_t;
typedef unsigned short     uint16_t;
typedef unsigned int       uint32_t;
typedef unsigned long long uint64_t;

typedef signed char        int8_t;
typedef short              int16_t;
typedef int                int32_t;
typedef long long          int64_t;

/* Указатель как число. 32 бита — это i386 (решение §11.1), поэтому
 * uintptr_t не зависит от long: так код переживёт -m32 и на LP64. */
typedef uint32_t           uintptr_t;
typedef int32_t            intptr_t;

#endif /* !EDU_STDINC_HOST */

#endif /* EDU_STDINT_H */
