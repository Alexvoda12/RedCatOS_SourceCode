/* pcnet.c — драйвер AMD PCnet-PCI (Am79C973), работающий ПОЛЛИНГОМ
 * (Этап 13: сеть). Подробности и мотивация — в pcnet.h.
 *
 * ЧИП ПОШАГОВО. Последовательность запуска (сверена с эталонами
 * QEMU hw/net/pcnet.c и Linux drivers/net/ethernet/amd/pcnet32.c):
 *   1. сброс: чтение порта RESET (0x14) → чип в состоянии STOP, CSR0==4;
 *   2. проверка режима WIO: RAP (0x12) сам на себя — записал 88, читаем 88;
 *   3. версия: CSR88 | CSR89<<16, младшие 12 бит = 0x003 («это PCnet»);
 *   4. BCR20 = 2 (SWSTYLE=2): 32-битные дескрипторы по 16 байт — принимается
 *      только в состоянии STOP, поэтому сразу после сброса;
 *   5. MAC из CSR12..14 (чип грузит его из EEPROM на сбросе);
 *   6. init-блок 28 байт: режим, длины колец, MAC, адреса колец —
 *      адрес блока кладём в CSR1/CSR2, а CSR0=INIT заставляет чип
 *      сам всё это прочитать; готовность — бит IDON в CSR0;
 *   7. CSR0=STRT — приём и передача включаются (mode=0: ни DRX, ни DTX).
 *
 * ФОРМАТ ДЕСКРИПТОРА (SWSTYLE=2, 16 байт): base:32 | length:16 |
 * status:16 | info:32 | res:32. Длины кодируются как ДОПОЛНЕНИЕ ДО 2^16:
 * «-len» в int16 даёт старшую тетраду 0xF (ONES) и младшие 12 бит
 * 4096-len (BCNT) — ровно тот вид, которого ждёт чип.
 *
 * ПОЧЕМУ ПОЛЛИНГ. Как и у rtl8139.c: IRQ от карты не поднимаем
 * (PIRQ-маршрутизация — отдельная тема, docs §5), кольцо читается
 * внутри socket-вызовов через net_poll(). Бит INTEN в CSR0 не ставим,
 * маску прерываний (CSR3) оставляем нулевой — чип молчит, мы опрашиваем.
 */
#include "pcnet.h"
#include "pci.h"
#include "port.h"
#include "kprintf.h"
#include "pit.h"
#include "string.h"

#define PCNET_VEND   0x1022u                /* AMD                          */
#define PCNET_DEVICE 0x2000u                /* PCnet-PCI семейство 79C97x   */

/* --- WIO-регистры (смещения от базы портов) ------------------------------ */
#define WIO_RDP     0x10u                   /* данные CSR[rap]              */
#define WIO_RAP     0x12u                   /* адрес регистра (CSR и BCR)   */
#define WIO_RESET   0x14u                   /* чтение = программный сброс   */
#define WIO_BDP     0x16u                   /* данные BCR[rap]              */

/* CSR0 — команды (запись) и состояние (чтение) */
#define CSR0_INIT   0x0001u                 /* запустить инициализацию      */
#define CSR0_STRT   0x0002u                 /* старт                        */
#define CSR0_STOP   0x0004u                 /* состояние после сброса       */
#define CSR0_TDMD   0x0008u                 /* Transmit Demand: передай сразу*/
#define CSR0_TXON   0x0010u                 /* передатчик запущен           */
#define CSR0_RXON   0x0020u                 /* приёмник запущен             */
#define CSR0_IDON   0x0100u                 /* инициализация завершена      */

/* CSR88/89 — версия: структура «[модель:16][0x0N3:16]», см. pcnet_init() */
#define BCR_LNKST   4u                      /* Link Status: бит 15 = кабель */
#define BCR_SWS     20u                     /* Software Style (формат колец)*/

/* Статусы дескрипторов (старший бит = OWN, «владение чипом») */
#define DESC_OWN    0x8000u
#define DESC_ERR    0x4000u                 /* приём: кадр с ошибкой       */
#define DESC_ENP    0x0100u                 /* передача: End of Packet     */
#define DESC_STP    0x0200u                 /* передача: Start of Packet   */

/* Кольца: 8 приёмных и 8 передатных дескрипторов (LOG=3 → 1<<3 = 8).
 * Приёмный буфер 1600 байт — больше максимального кадра (1514+4 с CRC),
 * передатный — общий FRAME_MAX с учётом паддинга. */
#define RX_LOG      3u
#define TX_LOG      3u
#define RX_N        (1u << RX_LOG)
#define TX_N        (1u << TX_LOG)
#define RX_BUFSZ    1600u
#define FRAME_MAX   1514u                   /* dst+src+type+payload (нет FCS)*/
#define FRAME_MIN   60u                     /* минимальный кадр до CRC      */

/* Дескриптор кольца: общий для приёма и передачи (формат одинаков) */
struct pcnet_desc {
    uint32_t base;                         /* физадрес буфера              */
    int16_t  length;                       /* TX: -wire; RX: -buflen       */
    int16_t  status;                       /* OWN/STP/ENP/ERR              */
    uint32_t info;                         /* TX: misc; RX: длина MCNT     */
    uint32_t res;
};
_Static_assert(sizeof(struct pcnet_desc) == 16,
               "SWSTYLE=2 требует дескриптор ровно в 16 байт");

/* Init-блок (SWSTYLE=2): 28 байт, адрес которого чип читает из CSR1/CSR2 */
struct pcnet_initblk {
    uint16_t mode;                         /* 0 = приём И передача включены*/
    uint8_t  rlen;                         /* LOG_RX << 4                  */
    uint8_t  tlen;                         /* LOG_TX << 4                  */
    uint16_t padr[3];                      /* MAC-адрес                    */
    uint16_t res;
    uint16_t ladrf[4];                     /* multicast-фильтр (нам не нужен)*/
    uint32_t rdra;                         /* кольцо приёма                */
    uint32_t tdra;                         /* кольцо передачи              */
};
_Static_assert(sizeof(struct pcnet_initblk) == 28,
               "чип ожидает init-блок ровно в 28 байт");

/* Кольца и буферы — статика: в identity map физадрес == виртуальному,
 * поэтому в дескрипторы можно класть обычные адреса. Выравнивание — по
 * границе кольца (Linux отдаёт под это страницу; у нас страниц хватает). */
static struct pcnet_desc    g_rx[RX_N]      __attribute__((aligned(64)));
static struct pcnet_desc    g_tx[TX_N]      __attribute__((aligned(64)));
static struct pcnet_initblk g_init          __attribute__((aligned(64)));
static uint8_t g_rxbuf[RX_N][RX_BUFSZ]      __attribute__((aligned(16)));
static uint8_t g_txbuf[TX_N][FRAME_MAX + 64] __attribute__((aligned(16)));

static int      g_present;                  /* карта заведена              */
static uint16_t g_io;                       /* база I/O-портов             */
static uint8_t  g_mac[6];
static uint32_t g_txpos;                    /* слот, куда пишем дальше     */
static uint32_t g_rxpos;                    /* дескриптор, откуда читаем   */

/* --- низкоуровневый доступ WIO ------------------------------------------ */

static void csr_w(uint16_t idx, uint16_t val)
{
    outw(g_io + WIO_RAP, idx);              /* выбрать регистр             */
    outw(g_io + WIO_RDP, val);              /* записать данные             */
}

static uint16_t csr_r(uint16_t idx)
{
    outw(g_io + WIO_RAP, idx);
    return inw(g_io + WIO_RDP);
}

static void bcr_w(uint16_t idx, uint16_t val)
{
    outw(g_io + WIO_RAP, idx);              /* RAP выбирает и CSR, и BCR —  *
                                             * разнятся только порты данных */
    outw(g_io + WIO_BDP, val);
}

static uint16_t bcr_r(uint16_t idx)
{
    outw(g_io + WIO_RAP, idx);
    return inw(g_io + WIO_BDP);
}

/* Проверка MAC: не «все нули», не широковещательный (бит 0 первого байта
 * у multicast/групповых адресов всегда 1) — тот же критерий «valid ether
 * addr», что у Linux. */
static int mac_valid(const uint8_t *m)
{
    if (m[0] & 1u)
        return 0;
    for (int i = 0; i < 6; i++)
        if (m[i])
            return 1;
    return 0;
}

int pcnet_init(void)
{
    struct pci_addr a;
    g_present = 0;

    if (pci_find(PCNET_VEND, PCNET_DEVICE, &a) != 0)
        return -1;                          /* карты нет — тихий отказ:    *
                                             * это нормальный режим        */

    /* I/O-BAR ищем во всех шести слотах: QEMU отдаёт порты в BAR0, но
     * у чужих реализаций нумерация может сдвинуться (VBox — тоже BAR0). */
    g_io = 0;
    for (int bar = 0; bar < 6 && !g_io; bar++)
        g_io = (uint16_t)pci_enable_bus_master(&a, bar);
    if (!g_io) {
        klog("pcnet: PCI answered, but no I/O BAR");
        return -1;
    }

    /* 1. Программный сброс. После него чип обязан быть в состоянии STOP
     * (CSR0 == 4) — заодно это проверка, что порт вообще наш. */
    (void)inw(g_io + WIO_RESET);
    if (csr_r(0) != CSR0_STOP) {
        klog("pcnet: io=0x%04x did not reset (csr0=%04x)", g_io, csr_r(0));
        return -1;
    }

    /* 2. Режим WIO: адресный регистр RAP зацикливается сам на себя —
     * записали 88, читаем 88. SIMPLIFIED: 32-битный режим DWIO (порты
     * данных 0x10/0x18) не реализован — WIO умеют QEMU, VirtualBox и
     * подавляющее большинство настоящих карт (TODO: DWIO на старое железо). */
    outw(g_io + WIO_RAP, 88);
    if (inw(g_io + WIO_RAP) != 88) {
        klog("pcnet: io=0x%04x failed WIO access check", g_io);
        return -1;
    }

    /* 3. Версия чипа. Нас интересует только признак «это PCnet»
     * (младшие 12 бит == 0x003); конкретную модель (79C970/79C973/…)
     * не гоняем — семантика нужных нам регистров у линейки общая. */
    uint32_t ver = (uint32_t)csr_r(88) | ((uint32_t)csr_r(89) << 16);
    if ((ver & 0xFFFu) != 0x003u) {
        klog("pcnet: io=0x%04x is not a PCnet chip (ver=%08x)", g_io, ver);
        return -1;
    }

    /* 4. SWSTYLE=2: дескрипторы 16 байт и init-блок 28 байт. Чип
     * принимает запись только пока остановлен (STOP/SPND). */
    bcr_w(BCR_SWS, 2);

    /* 5. MAC из CSR12..14 (каждый CSR — два байта младшим байтом вперёд).
     * Если там мусор — как Linux, сверяемся с PROM: байты по портам
     * 0x00..0x05. */
    for (int i = 0; i < 3; i++) {
        uint16_t w = csr_r((uint16_t)(12 + i));
        g_mac[2 * i]     = (uint8_t)(w & 0xFF);
        g_mac[2 * i + 1] = (uint8_t)(w >> 8);
    }
    if (!mac_valid(g_mac)) {
        uint8_t prom[6];
        for (int i = 0; i < 6; i++)
            prom[i] = inb(g_io + (uint16_t)i);
        if (mac_valid(prom))
            memcpy(g_mac, prom, 6);
    }
    if (!mac_valid(g_mac)) {
        klog("pcnet: io=0x%04x has no valid station address", g_io);
        return -1;
    }

    /* 6. Кольца. Приёмные отдаём чипу сразу (OWN=1: «пиши сюда»),
     * передатные оставляем себе (OWN=0: «слот свободен»). */
    for (uint32_t i = 0; i < RX_N; i++) {
        g_rx[i].base   = (uint32_t)(uintptr_t)g_rxbuf[i];
        g_rx[i].length = (int16_t)(-(int)RX_BUFSZ);   /* ONES=0xF, BCNT=4096-1600 */
        g_rx[i].status = (int16_t)DESC_OWN;
        g_rx[i].info   = 0;                           /* длины пока нет         */
        g_rx[i].res    = 0;
    }
    for (uint32_t i = 0; i < TX_N; i++) {
        g_tx[i].base   = 0;
        g_tx[i].length = 0;
        g_tx[i].status = 0;
        g_tx[i].info   = 0;
        g_tx[i].res    = 0;
    }

    /* Init-блок: mode=0 — ни DRX, ни DTX, то есть приём и передача
     * ВКЛЮЧЕНЫ (0x0003 означало бы «выключены»!). Длины колец — в
     * байтах rlen/tlen как «LOG << 4»; адреса колец — 32-битные. */
    g_init.mode = 0;
    g_init.rlen = (uint8_t)(RX_LOG << 4);
    g_init.tlen = (uint8_t)(TX_LOG << 4);
    for (int i = 0; i < 3; i++)
        g_init.padr[i] = (uint16_t)(g_mac[2 * i] | (g_mac[2 * i + 1] << 8));
    g_init.res = 0;
    for (int i = 0; i < 4; i++)
        g_init.ladrf[i] = 0;                        /* без multicast: не нужен */
    g_init.rdra = (uint32_t)(uintptr_t)g_rx;
    g_init.tdra = (uint32_t)(uintptr_t)g_tx;

    /* Адрес init-блока — CSR1 (младшие 16 бит) и CSR2 (старшие) */
    uint32_t iblk = (uint32_t)(uintptr_t)&g_init;
    csr_w(1, (uint16_t)(iblk & 0xFFFF));
    csr_w(2, (uint16_t)(iblk >> 16));

    /* 7. INIT: чип читает init-блок, заполняет CSR и кольца. На QEMU
     * всё синхронно внутри записи, на настоящем железе — микросекунды;
     * ждём бит IDON до 100 мс. */
    csr_w(0, CSR0_INIT);
    uint64_t deadline = jiffies_get() + (PIT_HZ / 10u);
    while (!(csr_r(0) & CSR0_IDON)) {
        if (jiffies_get() >= deadline) {
            klog("pcnet: io=0x%04x init timeout (csr0=%04x)", g_io, csr_r(0));
            return -1;
        }
        wait_ms(1);
    }

    /* 8. Старт. INTEN не ставим — работает только поллинг (см. шапку). */
    csr_w(0, CSR0_STRT);
    uint16_t csr0 = csr_r(0);
    if (!(csr0 & CSR0_TXON) || !(csr0 & CSR0_RXON)) {
        klog("pcnet: io=0x%04x started, but TX/RX is off (csr0=%04x)",
             g_io, csr0);
        return -1;
    }

    g_present = 1;
    g_txpos = 0;
    g_rxpos = 0;
    klog("pcnet: io=0x%04x mac=%02x:%02x:%02x:%02x:%02x:%02x "
         "ring=%u chip=%08x",
         g_io,
         g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5],
         (unsigned)RX_N, ver);
    return 0;
}

int pcnet_link(void)
{
    if (!g_present)
        return 0;
    /* BCR4 (LNKST): бит 15 чип выставляет сам, когда состояние линии
     * совпадает с «кабель есть» (у QEMU/VBox по умолчанию link up). */
    return (bcr_r(BCR_LNKST) & 0x8000u) != 0;
}

void pcnet_mac(uint8_t mac[6])
{
    memcpy(mac, g_mac, 6);
}

int pcnet_send(const void *frame, uint32_t len)
{
    if (!g_present || len > FRAME_MAX)
        return -1;

    /* Ищем свободный слот: OWN=0 означает «чип кадр смахнул». Ждём не
     * дольше 100 мс — если карта не отвечает, вернём отказ, а не
     * зависнем в syscall-цикле. */
    uint32_t slot = g_txpos;
    uint64_t deadline = jiffies_get() + (PIT_HZ / 10u);
    while ((g_tx[slot].status & DESC_OWN) != 0) {
        if (jiffies_get() >= deadline)
            return -1;
        wait_ms(1);
    }

    /* Паддинг до 60 байт: Ethernet требует кадр ≥ 60 байт до CRC */
    uint32_t wire = (len < FRAME_MIN) ? FRAME_MIN : len;
    memcpy(g_txbuf[slot], frame, len);
    if (wire > len)
        memset(g_txbuf[slot] + len, 0, wire - len);

    /* Порядок записи — как у Linux («set the ownership bits last»):
     * сначала тело дескриптора, статус с OWN — самым последним. */
    g_tx[slot].base   = (uint32_t)(uintptr_t)g_txbuf[slot];
    g_tx[slot].length = (int16_t)(-(int)wire);
    g_tx[slot].info   = 0;
    g_tx[slot].status = (int16_t)(DESC_OWN | DESC_STP | DESC_ENP);

    /* TDMD — «передай немедленно»: без него чип может дождаться
     * собственного опроса кольца. На QEMU передача происходит прямо
     * внутри этой записи, на настоящем железе — сразу после. */
    csr_w(0, CSR0_TDMD);

    g_txpos = (slot + 1u) % TX_N;
    return 0;
}

int pcnet_recv(void *dst, uint32_t max)
{
    if (!g_present)
        return 0;

    for (uint32_t i = 0; i < RX_N; i++) {
        uint32_t idx = (g_rxpos + i) % RX_N;
        struct pcnet_desc *d = &g_rx[idx];

        if ((d->status & DESC_OWN) != 0)
            continue;                       /* дескриптор у чипа: пусто    */

        /* Кадр готов: OWN снят, длина (MCNT, ВКЛЮЧАЯ 4 байта CRC) — в
         * info. Между записью кадра и записью длины чип успевает
         * снять OWN, поэтому «длина ещё ноль» — не ошибка, а сигнал
         * «вернись в следующем поллинге» (ноль мы и зануляем при
         * возврате дескриптора). */
        if (d->status & DESC_ERR) {
            /* Кадр с ошибкой (переполнение/CRC): возвращаем дескриптор
             * чипу и смотрим дальше — терять кадры лучше, чем навсегда
             * заблокировать кольцо. */
            d->info   = 0;
            d->status = (int16_t)DESC_OWN;
            continue;
        }
        uint32_t mcnt = d->info & 0xFFFu;
        if (mcnt < 8u)
            return 0;                       /* длина ещё не дописана       */

        uint32_t payload = mcnt - 4u;       /* выкинуть CRC                */
        if (payload > RX_BUFSZ) {           /* до 1600 чип обязан уложиться*/
            d->info   = 0;
            d->status = (int16_t)DESC_OWN;
            continue;
        }
        uint32_t n = (payload > max) ? max : payload;
        memcpy(dst, g_rxbuf[idx], n);

        /* Возвращаем дескриптор чипу: снимаем длину (старшие 4 бита
         * info — часть валидации чипом) и снова ставим OWN. */
        d->info   = 0;
        d->status = (int16_t)DESC_OWN;
        g_rxpos = (idx + 1u) % RX_N;
        return (int)n;
    }
    return 0;
}
