#ifndef _LINUX_BUG_H
#define _LINUX_BUG_H
#define BUG()     do { __asm__ __volatile__("ud2"); __builtin_unreachable(); } while (0)
#define BUG_ON(c) do { if (unlikely(c)) BUG(); } while (0)
#define WARN_ON(c) (!!(c))
#endif
