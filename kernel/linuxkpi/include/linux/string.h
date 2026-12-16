#ifndef _LINUX_STRING_H
#define _LINUX_STRING_H
#include <linux/types.h>
void *kpi_memset(void *dst, int c, unsigned long n);
void *kpi_memcpy(void *dst, const void *src, unsigned long n);
unsigned long kpi_strlen(const char *s);
int kpi_strcmp(const char *a, const char *b);
#define memset(d, c, n) kpi_memset((d), (c), (unsigned long)(n))
#define memcpy(d, s, n) kpi_memcpy((d), (s), (unsigned long)(n))
#define strlen(s)       kpi_strlen((s))
#define strcmp(a, b)    kpi_strcmp((a), (b))
#endif
