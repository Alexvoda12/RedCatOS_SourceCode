/* types.h — базовые типы для ядра.
 *
 * Почему свой файл: мы компилируем с -nostdinc (без системных заголовков),
 * значит <stdint.h> и <stddef.h> недоступны. В ядре нужен лишь жёсткий
 * набор типов с фиксированной шириной — все «богатые» типы в x86-32
 * определяются ABI однозначно: int = 4, long = 4, long long = 8.
 */
#ifndef REDCATOS_TYPES_H
#define REDCATOS_TYPES_H

typedef unsigned char       uint8_t;
typedef signed char         int8_t;
typedef unsigned short      uint16_t;
typedef signed short        int16_t;
typedef unsigned int        uint32_t;
typedef signed int          int32_t;
typedef unsigned long long  uint64_t;
typedef signed long long    int64_t;

/* __SIZE_TYPE__ — то, что gcc считает правильным size_t для этой платформы
 * (в 32-битном режиме это unsigned int). */
typedef __SIZE_TYPE__       size_t;
typedef uint32_t            uintptr_t;

#define NULL ((void *)0)

/* Упакованные структуры — обязательно для дескрипторов GDT/IDT/DAP:
 * без них gcc вставит выравнивание по 4, и поля разъедутся. */
#define PACKED __attribute__((packed))

#endif /* REDCATOS_TYPES_H */
