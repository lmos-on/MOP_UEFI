#ifndef _LINUX_INIT_H
#define _LINUX_INIT_H
#include <linux/compiler.h>
/* The MOP LKM loader locates "module_init"/"module_exit" by symbol name. */
#define __init   __attribute__((section(".text.init"), used))
#define __exit   __attribute__((section(".text.exit"), used))
#define module_init(fn)   int module_init(void) { return (fn)(); }
#define module_exit(fn)   void module_exit(void) { (fn)(); }
#define subsys_initcall(fn)  static int __attribute__((unused)) kpi_subsys_##fn = (fn, 0)
#endif
