#ifndef _LINUX_DEVICE_H
#define _LINUX_DEVICE_H
#include <linux/types.h>
struct device {
    struct device *parent;
    const char *name;
    void *driver_data;
};
static inline void *dev_get_drvdata(const struct device *d)
{
    return d ? d->driver_data : (void *)0;
}
static inline void dev_set_drvdata(struct device *d, void *p)
{
    if (d) d->driver_data = p;
}
#endif
