/* nic.c — диспетчер сетевых драйверов: выбирает карту, которая реально
 * стоит в машине, и прячет это решение от стека (см. nic.h).
 *
 * ПОРЯДОК ПЕРЕБОРА — от старого/узкого к новому/широкому: сначала
 * RTL8139 (его ищет `make run`), затем PCnet (VirtualBox). Оба драйвера
 * при отсутствии карты возвращают <0 МОЛЧА (без klog): это нормальный
 * вариант «такой карты тут нет», а не ошибка. Сообщение об офлайне
 * печатает net_init — уже с именами обоих драйверов.
 */
#include "nic.h"
#include "rtl8139.h"
#include "pcnet.h"

enum nic_kind {
    NIC_NONE = 0,
    NIC_RTL8139,
    NIC_PCNET,
};

static enum nic_kind g_kind = NIC_NONE;     /* заведённая карта           */

int nic_init(void)
{
    g_kind = NIC_NONE;

    if (rtl8139_init() == 0) {
        g_kind = NIC_RTL8139;
        return 0;
    }
    if (pcnet_init() == 0) {
        g_kind = NIC_PCNET;
        return 0;
    }
    return -1;
}

int nic_link(void)
{
    switch (g_kind) {
    case NIC_RTL8139: return rtl8139_link();
    case NIC_PCNET:   return pcnet_link();
    default:          return 0;
    }
}

void nic_mac(uint8_t mac[6])
{
    switch (g_kind) {
    case NIC_RTL8139: rtl8139_mac(mac); break;
    case NIC_PCNET:   pcnet_mac(mac);   break;
    default:
        for (int i = 0; i < 6; i++)
            mac[i] = 0;
        break;
    }
}

int nic_send(const void *frame, uint32_t len)
{
    switch (g_kind) {
    case NIC_RTL8139: return rtl8139_send(frame, len);
    case NIC_PCNET:   return pcnet_send(frame, len);
    default:          return -1;
    }
}

int nic_recv(void *dst, uint32_t max)
{
    switch (g_kind) {
    case NIC_RTL8139: return rtl8139_recv(dst, max);
    case NIC_PCNET:   return pcnet_recv(dst, max);
    default:          return 0;
    }
}
