#ifndef _LINUX_MODULE_H
#define _LINUX_MODULE_H
#include <linux/types.h>
#include <linux/init.h>
#include <linux/compiler.h>
#include <linux/errno.h>

struct module {
    char name[32];
};
extern struct module __this_module;
#define THIS_MODULE (&__this_module)
#define MODULE_LICENSE(_license) \
    __attribute__((section(".modinfo"), used)) \
    static const char kpi_license[] = "license=" _license
#define MODULE_AUTHOR(_author) \
    __attribute__((section(".modinfo"), used)) \
    static const char kpi_author[] = "author=" _author
#define MODULE_DESCRIPTION(_desc) \
    __attribute__((section(".modinfo"), used)) \
    static const char kpi_description[] = "description=" _desc
#define MODULE_VERSION(_ver) \
    __attribute__((section(".modinfo"), used)) \
    static const char kpi_version[] = "version=" _ver
#define module_param(name, type, perm)
#define MODULE_PARM_DESC(name, desc)
#define try_module_get(m) (1)
#define module_put(m)     do { } while (0)
#endif
