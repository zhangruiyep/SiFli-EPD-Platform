#include "netif_port.h"

extern int __real_aicwf_rx_eth_data_process(uint8_t *, uint16_t, net_if_t,
                                           void *, uint8_t);

int __wrap_aicwf_rx_eth_data_process(uint8_t *data, uint16_t length,
                                    net_if_t netif, void *message, uint8_t reordered)
{
    /* The SDK netif_port now handles lwip_msg ownership on both paths:
     * - RT_WLAN_PROT_LWIP_PBUF_FORCE transfers zero-copy pbuf ownership to lwIP
     *   (freeing only on report failure).
     * - Copy mode releases lwip_msg after rt_wlan_dev_report_data() returns. */
    return __real_aicwf_rx_eth_data_process(data, length, netif, message, reordered);
}
