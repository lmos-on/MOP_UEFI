#ifndef _LINUX_NETDEVICE_H
#define _LINUX_NETDEVICE_H
#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/kernel.h>
struct net_device;
struct sk_buff;
struct netdev_queue;
#define netdev_priv(dev) ((void *)((char *)(dev) + sizeof(struct net_device)))
#define netdev_dbg(dev, fmt, ...) do { } while (0)
#define netdev_err(dev, fmt, ...) kprintf(fmt, ##__VA_ARGS__)
#define NET_NAME_UNKNOWN 0
#define IFF_UP 0x1u
#endif
