/* pci.c — конфигурационное пространство PCI (Этап 13: сеть).
 *
 * ПРОТОКОЛ (вспоминаем docs §12.14, где он впервые понадобился power.c):
 *   1. кладём в 0xCF8 32-битный адрес: 31-й бит «включён», 23..16 — шина,
 *      15..11 — устройство, 10..8 — функция, 7..2 — смещение регистра;
 *   2. читаем/пишем 0xCFC — это и есть данные регистра.
 *
 * Несуществующее устройство на конфигурационный цикл отвечает
 * 0xFFFFFFFF — поэтому «проверить, есть ли тут кто» — это прочитать
 * vendor ID и сравнить с 0xFFFF.
 *
 * Перебор шин: идём по bus 0..PCI_MAX_BUS-1, пропуская несуществующие
 * функции. SIMPLIFIED: мосты (прокси/PCI-PCI bridge) мы НЕ включаем и
 * не обходим — считаем, что BIOS уже включил все мосты и раздал номера
 * шин (в QEMU так и есть; на реальном железе это может потребовать
 * отдельного шага — TODO). Функцию 0 проверяем всегда, остальные — только
 * если на функции 0 виден бит «мультифункционального устройства» (иначе
 * мы спросили бы сотню пустых мест на каждую карту).
 */
#include "pci.h"
#include "port.h"
#include "kprintf.h"

#define PCI_CONFIG_ADDR 0xCF8u
#define PCI_CONFIG_DATA 0xCFCu

#define PCI_CMD_IO   0x0001u        /* разрешён доступ к I/O-портам        */
#define PCI_CMD_MEM  0x0002u        /* разрешён доступ к памяти            */
#define PCI_CMD_BUSM 0x0004u        /* разрешён шинный мастер (DMA)        */

#define PCI_CMD_OFF    0x04u        /* Command/Status word                 */
#define PCI_BAR_OFF    0x10u        /* BAR0                                */
#define PCI_CLASS_OFF  0x08u        /* Class Code + Revision               */

#define PCI_MAX_BUS 16              /* сколько шин просматриваем           */
#define PCI_MAX_DEV 64              /* размер кеша найденного              */

/* Кеш первого сканирования: чтобы pci_find() и pci_scan_log() не
 * гоняли конфигурационные циклы дважды. */
static struct {
    struct pci_addr a;
    uint16_t vend;
    uint16_t dev;
    uint32_t class_rev;             /* старший байт = class, младый = rev  */
} g_list[PCI_MAX_DEV];
static int g_count;
static int g_scanned;

static uint32_t cfg_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
           ((uint32_t)fn << 8) | ((uint32_t)off & 0xFCu);
}

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    outl(PCI_CONFIG_ADDR, cfg_addr(bus, dev, fn, off));
    return inl(PCI_CONFIG_DATA);
}

void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off,
                 uint32_t val)
{
    outl(PCI_CONFIG_ADDR, cfg_addr(bus, dev, fn, off));
    outl(PCI_CONFIG_DATA, val);
}

uint16_t pci_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    uint32_t v = pci_read32(bus, dev, fn, off);   /* слово выровнено по 4  */
    return (uint16_t)(v >> ((off & 2u) * 8));     /* старшая/младшая половина */
}

void pci_write16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off,
                 uint16_t val)
{
    uint32_t v = pci_read32(bus, dev, fn, off);   /* read-modify-write:     */
    uint32_t shift = (off & 2u) * 8;              /* Command и Status в одном
                                                   * word, затирать Status
                                                   * нельзя                   */
    v = (v & ~(0xFFFFu << shift)) | ((uint32_t)val << shift);
    pci_write32(bus, dev, fn, off, v);
}

/* Первый проход: собрать в g_list все присутствующие устройства. */
static void pci_scan(void)
{
    if (g_scanned)
        return;
    g_scanned = 1;
    g_count = 0;

    for (uint16_t bus = 0; bus < PCI_MAX_BUS && g_count < PCI_MAX_DEV;
         bus++) {
        for (uint16_t dev = 0; dev < 32 && g_count < PCI_MAX_DEV; dev++) {
            uint16_t vend = (uint16_t)pci_read32((uint8_t)bus,
                                                 (uint8_t)dev, 0, 0);
            if (vend == 0xFFFF)
                continue;                     /* на этом месте пусто       */

            for (uint8_t fn = 0; fn < 8; fn++) {
                if (fn) {
                    /* Функции 1..7 существуют только если устройство
                     * мультифункциональное (бит 7 Header Type). */
                    uint32_t h = pci_read32((uint8_t)bus, (uint8_t)dev, 0,
                                            0x0C);
                    if (!(h & 0x00800000u))
                        break;
                    uint16_t v = (uint16_t)pci_read32((uint8_t)bus,
                                                      (uint8_t)dev, fn, 0);
                    if (v == 0xFFFF)
                        continue;
                }
                g_list[g_count].a.bus = (uint8_t)bus;
                g_list[g_count].a.dev = (uint8_t)dev;
                g_list[g_count].a.fn  = fn;
                g_list[g_count].vend  = (uint16_t)pci_read32((uint8_t)bus,
                                            (uint8_t)dev, fn, 0);
                g_list[g_count].dev   =
                    (uint16_t)(pci_read32((uint8_t)bus, (uint8_t)dev, fn, 0)
                               >> 16);
                g_list[g_count].class_rev =
                    pci_read32((uint8_t)bus, (uint8_t)dev, fn,
                               PCI_CLASS_OFF);
                g_count++;
            }
        }
    }
}

int pci_find(uint16_t vendor, uint16_t device, struct pci_addr *out)
{
    pci_scan();
    for (int i = 0; i < g_count; i++)
        if (g_list[i].vend == vendor && g_list[i].dev == device) {
            if (out)
                *out = g_list[i].a;
            return 0;
        }
    return -1;
}

void pci_scan_log(void)
{
    pci_scan();
    for (int i = 0; i < g_count; i++) {
        /* Формат как у lspci: 00:03.0 vendor:device class (код класса
         * упрощён до 3-й цифры — «сеть», «IDE», «мост»; полный
         * class-code разбирать незачем: он нужен только для отладки). */
        klog("pci: %02x:%02x.%u %04x:%04x class %02x",
             g_list[i].a.bus, g_list[i].a.dev, g_list[i].a.fn,
             g_list[i].vend, g_list[i].dev,
             (unsigned)(g_list[i].class_rev >> 24));
    }
    if (g_count == 0)
        klog("pci: no devices (команды конфигурации не отвечают?)");
}

uint32_t pci_enable_bus_master(const struct pci_addr *a, int bar)
{
    uint16_t cmd = pci_read16(a->bus, a->dev, a->fn, PCI_CMD_OFF);
    cmd |= PCI_CMD_IO | PCI_CMD_MEM | PCI_CMD_BUSM;
    pci_write16(a->bus, a->dev, a->fn, PCI_CMD_OFF, cmd);

    uint32_t v = pci_read32(a->bus, a->dev, a->fn,
                            (uint8_t)(PCI_BAR_OFF + 4u * bar));
    if (v == 0xFFFFFFFFu)
        return 0;                            /* BAR не прошили — ошибка    */
    if (!(v & 1u))
        return 0;                            /* BAR — не I/O-порт (наш
                                              * случай — только порты; TODO
                                              * MMIO для 64-битных BAR)    */
    return v & ~0x3u;                        /* младшие биты — флаги, не
                                              * часть адреса               */
}
