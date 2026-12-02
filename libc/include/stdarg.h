/* stdarg.h — переменные аргументы (va_list) для printf.
 *
 * va_list — не «просто указатель»: gcc хранит его в СВОЁМ формате
 * (на i386 — три слова: где лежит буфер аргументов, где конец стекового
 * кадра, куда смотреть первым). Поэтому единственный честный путь —
 * обернуть __builtin_*-макросы компилятора; ровно то же делает glibc
 * в своём stdarg.h.
 */
#ifndef EDU_STDARG_H
#define EDU_STDARG_H

typedef __builtin_va_list va_list;

#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_arg(ap, type)   __builtin_va_arg(ap, type)
#define va_end(ap)         __builtin_va_end(ap)
#define va_copy(dst, src)  __builtin_va_copy(dst, src)

#endif /* EDU_STDARG_H */
