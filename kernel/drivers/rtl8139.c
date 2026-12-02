/* rtl8139.c — драйвер Realtek RTL8139, работающий ПОЛЛИНГОМ (Этап 13).
 *
 * ЧИП КОРОТКО. После включения его настраивают через I/O-порты (BAR0 —
 * портовый регион, а не память):
 *   · RBSTART  (0x30) — физический адрес DMA-буфера, куда чип складывает
 *     принятые кадры;
 *   · CAPR     (0x38) — «сколько я уже прочитал»: это вход нашей
 *     обратной связи, без него чип считает кольцо переполненным;
 *   · CR       (0x37) — сброс (0x10) и включение приёма/передачи (0x08|0x04);
 *   · TSAD/TSD — адрес и параметры кадра в одном из четырёх слотов TX.
 *
 * КОЛЬЦО ПРИЁМА. Буфер — 8192 байта (RBLEN=8K: у RTL8139 режим кольца
 * задаётся битами RCR.12..11, а у QEMU эти биты вообще не записываемы —
 * там всегда 8K, так что выбираем 8K и на настоящем железе). Кадр лежит
 * в кольце как  [status:16][size:16][кадр][CRC]  выравненным по 4; size
 * включает CRC, поэтому полезная длина — size-4.
 *
 * ПЕРЕПОЛНЕНИЕ КОЛЬЦА (wrap): если пакет достаёт конца кольца, чип
 * дописывает его НАЧАЛО — классическое кольцо. Читать такой кадр надо
 * в ДВЕ части (хвост из конца буфера + голова из начала), иначе вместо
 * кадра получится каша из старых данных. Именно так устроен ring_copy()
 * ниже. SIMPLIFIED: Linux отказывается от wrap-режима (RxNoWrap + запас
 * 2 КиБ в хвосте), но бит RxNoWrap в QEMU не пишется — wrap-режим там
 * единственный, поэтому и здесь кольцо по-настоящему кольцевое.
 *
 * ПОЧЕМУ ПОЛЛИНГ. Прерывания от карты мы не поднимаем (PIRQ-маршрутизация
 * — отдельная тема, docs §5): карту опрашивает net_poll() из socket-
 * вызовов. Пока никто не ждёт сети, кольцо просто копит пакеты — 8 КиБ
 * хватает на десятки мелких кадров. Ждать тут нечего: всё, что пришло,
 * уже лежит в памяти.
 */
#include "rtl8139.h"
#include "pci.h"
#include "port.h"
#include "kprintf.h"
#include "pit.h"
#include "string.h"

#define RTL_VEND   0x10ECu
#define RTL_DEVICE 0x8139u

/* --- регистры (смещения от базы I/O-портов) ------------------------------ */
#define R_MAC(n)   (0x00u + (n))          /* MAC-адрес, побайтово          */
#define R_TSD(n)   (0x10u + 4u * (n))     /* Tx Status: длина + флаги      */
#define R_TSAD(n)  (0x20u + 4u * (n))     /* Tx Address: куда DMA читает   */
#define R_RBSTART  0x30u                  /* адрес приёмного буфера        */
#define R_CR       0x37u                  /* Command Register              */
#define R_CAPR     0x38u                  /* Current Address of Packet Read*/
#define R_CBR      0x3Au                  /* Current Buffer Address (куда  *
                                           *  дописал чип — «write ptr»)   */
#define R_IMR      0x3Cu                  /* Interrupt Mask — всегда 0     */
#define R_ISR      0x3Eu                  /* Interrupt Status (1 = сбросить)*/
#define R_TCR      0x40u                  /* Tx Config                     */
#define R_RCR      0x44u                  /* Rx Config                     */
#define R_CFG9346  0x50u                  /* 0xC0 = разблокировать запись  */
#define R_HLTCLK   0x5Bu                  /* 'R' = прогнать часы чипа      */
#define R_BMSR     0x64u                  /* MII BMSR: бит 2 = link up     */

/* Command Register */
#define CR_RST     0x10u
#define CR_RE      0x08u                  /* Receiver Enable               */
#define CR_TE      0x04u                  /* Transmitter Enable            */
#define CR_RXE     0x01u                  /* RxBufEmpty (только чтение)    */

/* Interrupt Status: биты пишутся «1 = сбросить». Работаем с маской IMR=0,
 * но статус всё равно чистим: иначе бит «переполнение» останется висеть
 * и следующая логика вычитки будет спорить с реальностью. */
#define ISR_RXACK  (0x40u | 0x10u | 0x01u)  /* FIFOOver | Overflow | RxOK  */
#define ISR_TXACK  0x04u                    /* TxOK                         */

/* Tx Status */
#define TSD_OWN    0x2000u                /* 1 = слот свободен (хосту)     */
#define TSD_THRESH 0x80000u               /* порог фифо (как у Linux: 256) */

/* Rx Config: принимать широковещалку и МОИ unicast-адреса (MAC сверяется
 * чипом по регистрам 0x00..0x05, опций AcceptMyPhys), FIFO threshold = 7
 * (flush после пакета, а не по порогу), DMA burst = 7 (неограниченный). */
#define RCR_CFG    (0x08u | 0x02u | (7u << 13) | (7u << 8))
#define TCR_CFG    ((7u << 24) | (7u << 8)) /* IFG + DMA burst            */

#define RX_RING    8192u                  /* размер кольца (байт)          */
#define RX_MASK    (RX_RING - 1u)         /* маска позиции в кольце        */
#define RX_WRAP    (RX_RING + 16u + 1518u)/* буфер: кольцо + запас на хвост*/
#define TX_SLOTS   4u                     /* слотов передачи у чипа        */
#define TX_BUFSZ   2048u
#define FRAME_MAX  1518u                  /* 14 + 1500 + 4 (CRC)           */
#define FRAME_MIN  60u                    /* минимальный кадр Ethernet     */

/* Буферы DMA. Идентичная адресация (vmm маппит всю низшую память 1:1,
 * docs §4) означает: физический адрес = наш указатель, каст к uint32_t
 * здесь не «трюк», а следствие оформления памяти на этапе 4. */
static uint8_t rx_buf[RX_WRAP] __attribute__((aligned(16)));
static uint8_t tx_buf[TX_SLOTS][TX_BUFSZ] __attribute__((aligned(16)));

static int      g_present;
static uint16_t g_io;                    /* база I/O-портов (BAR0)        */
static uint8_t  g_mac[6];
static uint32_t g_rx_pos;                /* сколько мы уже прочитали      */
static uint32_t g_tx_slot;               /* круговой выбор слота TX       */
static uint32_t g_stuck_jif;             /* с какого тика читаем мусор     */

static uint8_t  rb(uint16_t off)         { return inb((uint16_t)(g_io + off)); }
static void     wb(uint16_t off, uint8_t v)  { outb((uint16_t)(g_io + off), v); }
static uint16_t rw(uint16_t off)         { return inw((uint16_t)(g_io + off)); }
static void     ww(uint16_t off, uint16_t v) { outw((uint16_t)(g_io + off), v); }
static void     wl(uint16_t off, uint32_t v) { outl((uint16_t)(g_io + off), v); }

/* Прочитать 4 байта из кольца с учётом переноса через его конец.
 * hdr — заголовок кадра (status+size) или начало данных; две части
 * склеиваем в одно слово/массив, как это делает хостовая сторона чипа. */
static uint32_t ring_read32(uint32_t pos)
{
    uint32_t pos2 = (pos + 4u) & RX_MASK;
    if (pos2 >= pos)                        /* не переносимся             */
        return *(const uint32_t *)(rx_buf + pos);

    uint32_t hi = RX_RING - pos;            /* перенос: старшие байты     */
    uint32_t v = 0;
    memcpy(&v, rx_buf + pos, hi);
    memcpy((uint8_t *)&v + hi, rx_buf, 4u - hi);
    return v;
}

/* Скопировать из кольца len байт, начиная с позиции pos, «по кольцу». */
static void ring_copy(void *dst, uint32_t pos, uint32_t len)
{
    uint8_t *d = dst;
    uint32_t pos2 = (pos + len) & RX_MASK;

    if (pos2 >= pos) {
        memcpy(d, rx_buf + pos, len);
        return;
    }
    uint32_t hi = RX_RING - pos;
    memcpy(d, rx_buf + pos, hi);
    memcpy(d + hi, rx_buf, len - hi);
}

int rtl8139_init(void)
{
    struct pci_addr a;

    g_present = 0;
    if (pci_find(RTL_VEND, RTL_DEVICE, &a) != 0)
        return -1;                          /* карты нет — работаем офлайн */

    /* Включаем I/O + bus master: без второго бита чип не сможет писать
     * принятые пакеты прямо в нашу память (DMA) — кольцо останется
     * вечно пустым, симптом «карта видна, трафика нет». */
    g_io = (uint16_t)pci_enable_bus_master(&a, 0);
    if (!g_io) {
        klog("rtl8139: BAR0 is not an I/O port — cannot use the card");
        return -1;
    }

    /* Прогнать часы чипа (иначе в экономном режиме регистры «спят»),
     * разблокировать запись конфигурационных полей, сбросить чип.
     * Сброс: ставим бит RST и ждём, пока чип сам его снимет — на QEMU
     * это мгновенно, на настоящем железе может занять доли миллисекунды. */
    wb(R_HLTCLK, 'R');
    wb(R_CFG9346, 0xC0);
    wb(R_CR, CR_RST);
    for (int i = 0; i < 1000 && (rb(R_CR) & CR_RST); i++)
        wait_ms(1);
    if (rb(R_CR) & CR_RST) {
        klog("rtl8139: reset stuck (CR=%02x)", rb(R_CR));
        return -1;
    }

    /* Приёмный DMA-буфер и настройки кольца. Порядок важен: адрес
     * буфера пишем ДО включения приёмника, а CAPR — ПОСЛЕ RCR: запись
     * RxConfig у чипа зануляет указатели кольца (так делает и QEMU),
     * и поздняя запись CAPR вернёт их в согласованное состояние. */
    wl(R_RBSTART, (uint32_t)(uintptr_t)rx_buf);
    wb(R_CR, CR_RE | CR_TE);
    wl(R_RCR, RCR_CFG);
    wl(R_TCR, TCR_CFG);
    ww(R_CAPR, (uint16_t)(0u - 16u));       /* стартовое CAPR = 0xFFF0:
                                             * чип считает указатель со
                                             * сдвигом в 16 байт            */
    ww(R_IMR, 0);                           /* прерывания выключены: поллинг */

    for (int i = 0; i < 6; i++)
        g_mac[i] = rb(R_MAC(i));

    g_rx_pos = 0;
    g_tx_slot = 0;
    g_stuck_jif = 0;
    g_present = 1;

    klog("rtl8139: io=0x%04x mac=%02x:%02x:%02x:%02x:%02x:%02x ring=%u",
         (unsigned)g_io, g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4],
         g_mac[5], (unsigned)RX_RING);
    return 0;
}

int rtl8139_present(void)
{
    return g_present;
}

void rtl8139_mac(uint8_t mac[6])
{
    memcpy(mac, g_mac, 6);
}

int rtl8139_link(void)
{
    if (!g_present)
        return 0;
    /* MII BMSR, бит 2 — «link partner present». Читаем по стандартному
     * MII-регистру (0x64), а не по нестандартному MSR: так эта проверка
     * работает и у QEMU, и на настоящей 8139. */
    return (rw(R_BMSR) & 0x0004u) != 0;
}

int rtl8139_send(const void *frame, uint32_t len)
{
    if (!g_present)
        return -1;
    if (len > FRAME_MAX)
        return -1;                          /* больше Ethernet-кадра не бывает */

    /* Кадр короче 60 байт (ARP — ровно 42) Ethernet обязана дополнять:
     * чип паддингом сам не занимается. Буфер копируем с нулём хвоста. */
    uint32_t wire = len < FRAME_MIN ? FRAME_MIN : len;
    memcpy(tx_buf[g_tx_slot], frame, len);
    if (wire > len)
        memset(tx_buf[g_tx_slot] + len, 0, wire - len);

    /* Ждём, пока чип отдаст слот (bit TxHostOwns). QEMU отправляет
     * синхронно при записи TSD, так что здесь почти всегда ничего не
     * ждём; на настоящем железе DMA занимает микросекунды. */
    uint32_t slot = g_tx_slot;
    uint64_t deadline = jiffies_get() + (PIT_HZ / 10u);   /* 100 мс        */
    while (!(rw(R_TSD(slot)) & TSD_OWN) && jiffies_get() < deadline)
        wait_ms(1);
    if (!(rw(R_TSD(slot)) & TSD_OWN))
        return -1;                          /* слот занят — карта зависла  */

    wl(R_TSAD(slot), (uint32_t)(uintptr_t)tx_buf[slot]);
    wl(R_TSD(slot), TSD_THRESH | wire);     /* OWN=0 -> чип начинает DMA   */

    g_tx_slot = (slot + 1u) % TX_SLOTS;
    return 0;
}

int rtl8139_recv(void *dst, uint32_t max)
{
    if (!g_present)
        return 0;

    /* Сколько байт чип уже дописал в кольцо. CBR (0x3A) — «куда читает
     * чип»: по нему мы видим ровную границу «есть данные / пусто» и не
     * гадаем по мусору, не начался ли пакет на середине. */
    uint32_t wr = (uint32_t)rw(R_CBR) & RX_MASK;
    uint32_t avail = (wr - g_rx_pos) & RX_MASK;
    if (avail < 4u)
        return 0;                           /* даже заголовка нет          */

    uint32_t hdr = ring_read32(g_rx_pos);
    uint32_t size = hdr >> 16;              /* включая CRC                 */
    if (size < 8u || size > FRAME_MAX) {
        /* Заголовок мусорный: либо пакет дописывают прямо сейчас
         * (редкая гонка), либо указатели разъехались. Первое проходит
         * само за один-два поллинга; если мусор держится полсекунды —
         * ресинхронизируемся на текущую позицию записи: лучше потерять
         * остаток кольца, чем зависнуть навсегда. */
        uint32_t now = (uint32_t)jiffies_get();
        if (!g_stuck_jif)
            g_stuck_jif = now;
        else if (now - g_stuck_jif > PIT_HZ / 2u) {
            g_rx_pos = wr;
            ww(R_CAPR, (uint16_t)(g_rx_pos - 16u));
            g_stuck_jif = 0;
        }
        return 0;
    }
    if (((4u + size) & ~3u) > avail)
        return 0;                           /* пакет ещё дописывается      */

    g_stuck_jif = 0;
    uint32_t payload = size - 4u;           /* выкинуть CRC                */
    if (payload > max)
        payload = max;                      /* кадр больше буфера — режем   */
    ring_copy(dst, (g_rx_pos + 4u) & RX_MASK, payload);

    g_rx_pos = (g_rx_pos + ((4u + size + 3u) & ~3u)) & RX_MASK;
    ww(R_CAPR, (uint16_t)(g_rx_pos - 16u)); /* «я дочитал до сюда»         */
    ww(R_ISR, ISR_RXACK | ISR_TXACK);       /* сбросить статусные биты     */
    return (int)payload;
}
