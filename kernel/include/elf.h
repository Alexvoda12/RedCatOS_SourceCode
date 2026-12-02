/* elf.h — загрузчик ELF32 в адресное пространство процесса (Этап 7).
 *
 * Плоский контракт: открыть файл → распаковать PT_LOAD-сегменты в НОВЫЙ
 * page directory → собрать user-стек с argv → выдать точку входа.
 * Никакого ребрендинга под формат «свой»: это настоящий ELF32, который
 * линкует обычный ld (см. user/user.ld).
 */
#ifndef REDCATOS_ELF_H
#define REDCATOS_ELF_H

#include "types.h"

/* Грузит path в свежесозданное адресное пространство.
 *   argv     — NULL-терминированный массив строк (может быть NULL);
 *   pd_out   — новый page directory (вызывающий становится владельцем);
 *   entry_out— точка входа (e_entry из заголовка);
 *   uesp_out — верх user-стека с уже разложенной рамкой argc/argv.
 * Возврат: 0 или отрицательный код ошибки (ENOENT, ENOMEM, ...);
 * сам файл при ошибке НЕ трогается — так ведёт себя настоящий execve. */
int elf_load(const char *path, char *const argv[],
             uint32_t **pd_out, uint32_t *entry_out, uint32_t *ustack_out);

#endif /* REDCATOS_ELF_H */
