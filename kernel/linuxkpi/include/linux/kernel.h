#ifndef _LINUX_KERNEL_H
#define _LINUX_KERNEL_H
#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/stddef.h>

/* printk() is the one variadic sink the kernel already exports. */
int kprintf(const char *fmt, ...);
#define printk(fmt, ...) kprintf(fmt, ##__VA_ARGS__)
#define pr_emerg(fmt, ...) kprintf(fmt, ##__VA_ARGS__)
#define pr_alert(fmt, ...) kprintf(fmt, ##__VA_ARGS__)
#define pr_err(fmt, ...)   kprintf(fmt, ##__VA_ARGS__)
#define pr_warn(fmt, ...)  kprintf(fmt, ##__VA_ARGS__)
#define pr_info(fmt, ...)  kprintf(fmt, ##__VA_ARGS__)
#define pr_debug(fmt, ...) kprintf(fmt, ##__VA_ARGS__)
#define KERN_EMERG   ""
#define KERN_ALERT   ""
#define KERN_CRIT    ""
#define KERN_ERR     ""
#define KERN_WARNING ""
#define KERN_NOTICE  ""
#define KERN_INFO    ""
#define KERN_DEBUG   ""

#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - __builtin_offsetof(type, member)))
#define ALIGN(x, a)       (((x) + (a) - 1) & ~((a) - 1))
#define ALIGN_DOWN(x, a)  ((x) & ~((a) - 1))
#define min(a, b)         ((a) < (b) ? (a) : (b))
#define max(a, b)         ((a) > (b) ? (a) : (b))
#define min_t(t, a, b)    ((t)min((t)(a), (t)(b)))
#define max_t(t, a, b)    ((t)max((t)(a), (t)(b)))
#define BIT(nr)           (1UL << (nr))
#define GENMASK(h, l)     (((~0UL) << (l)) & (~0UL >> (31 - (h))))
#endif
