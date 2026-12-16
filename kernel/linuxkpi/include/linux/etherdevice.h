#ifndef _LINUX_ETHERDEVICE_H
#define _LINUX_ETHERDEVICE_H
#include <linux/types.h>
#include <linux/string.h>
static inline bool is_valid_ether_addr(const u8 *addr)
{
    return !(addr[0] & 0x01) && !(addr[0] & 0x02);
}
static inline bool is_zero_ether_addr(const u8 *addr)
{
    return !(addr[0] | addr[1] | addr[2] | addr[3] | addr[4] | addr[5]);
}
static inline void eth_zero_addr(u8 *addr) { kpi_memset(addr, 0, 6); }
static inline void eth_copy_and_sum(struct sk_buff *dst, const u8 *src, int len)
{
    (void)dst; (void)src; (void)len;
}
#endif
