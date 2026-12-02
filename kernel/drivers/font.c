/* font.c — поиск глифов: таблица из build/font_data.h + запасные рамки.
 *
 * Таблица отсортирована по кодовой точке → бинарный поиск (11-15
 * сравнений на символ даже для полного Latin-1). Запасная рамка нужна
 * для того, чего в наборе нет: невидимый символ на экране хуже видимой
 * ошибки — поэтому рисуем рамку и пишем об этом в лог при сборке
 * (tools/fontgen.py печатает список отсутствующих глифов).
 */
#include "font.h"
#include "font_data.h"   /* build/font_data.h — генерируется tools/fontgen.py */

/* Узкая рамка 8×16 и широкая 16×16 (две клетки) — «символ не найден». */
static const struct font_glyph fallback_narrow = {
    0x003Fu, FONT_NARROW, {
        { 0x00, 0x00 }, { 0x7E, 0x00 }, { 0x42, 0x00 }, { 0x42, 0x00 },
        { 0x42, 0x00 }, { 0x42, 0x00 }, { 0x42, 0x00 }, { 0x42, 0x00 },
        { 0x42, 0x00 }, { 0x42, 0x00 }, { 0x42, 0x00 }, { 0x7E, 0x00 },
        { 0x00, 0x00 }, { 0x00, 0x00 }, { 0x00, 0x00 }, { 0x00, 0x00 },
    }
};

static const struct font_glyph fallback_wide = {
    0x003Fu, FONT_WIDE, {
        { 0xFF, 0xFF }, { 0x80, 0x01 }, { 0x80, 0x01 }, { 0x80, 0x01 },
        { 0x80, 0x01 }, { 0x80, 0x01 }, { 0x80, 0x01 }, { 0x80, 0x01 },
        { 0x80, 0x01 }, { 0x80, 0x01 }, { 0x80, 0x01 }, { 0x80, 0x01 },
        { 0x80, 0x01 }, { 0x80, 0x01 }, { 0xFF, 0xFF }, { 0x00, 0x00 },
    }
};

/* Мини-wcwidth: широкий ли символ, если его нет в таблице.
 * Перечислены классические «восточные» диапазоны Unicode East Asian
 * Width = W/F — ровно те, что решают ширину в настоящих терминалах.
 * SIMPLIFIED: полная таблица ширин заняла бы страницу кода, а нам
 * нужны только символы, которых в наборе не оказалось. */
static int cp_is_wide(uint32_t cp)
{
    if (cp < 0x1100)
        return 0;
    if (cp <= 0x115F)                    /* Hangul Jamo                */
        return 1;
    if (cp == 0x2329 || cp == 0x232A)    /* уголки                     */
        return 1;
    if (cp >= 0x2E80 && cp <= 0xA4CF)    /* кана, CJK, йи (в т.ч. U+3000) */
        return 1;
    if (cp >= 0xAC00 && cp <= 0xD7A3)    /* слоги Hangul               */
        return 1;
    if (cp >= 0xF900 && cp <= 0xFAFF)    /* CJK compatibility           */
        return 1;
    if (cp >= 0xFE30 && cp <= 0xFE6F)
        return 1;
    if (cp >= 0xFF00 && cp <= 0xFF60)    /* полноширинные формы (U+FF1E) */
        return 1;
    if (cp >= 0xFFE0 && cp <= 0xFFE6)    /* полноширинные знаки (U+FFE3) */
        return 1;
    return 0;
}

const struct font_glyph *font_lookup(uint32_t cp)
{
    unsigned lo = 0;
    unsigned hi = FONT_TABLE_COUNT;

    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (font_table[mid].cp == cp)
            return &font_table[mid];
        if (font_table[mid].cp < cp)
            lo = mid + 1;
        else
            hi = mid;
    }
    return cp_is_wide(cp) ? &fallback_wide : &fallback_narrow;
}

uint32_t font_cp437(uint8_t b)
{
    if (b < 0x80)
        return b;
    return font_cp437_high[b - 0x80];
}

uint8_t font_cp437_rev(uint32_t cp)
{
    if (cp < 0x80)
        return (uint8_t)cp;
    for (int i = 0; i < 128; i++)
        if (font_cp437_high[i] == cp)
            return (uint8_t)(0x80 + i);
    return 0;                            /* в CP437 такого символа нет */
}
