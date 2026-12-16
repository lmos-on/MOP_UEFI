/* Freestanding string/memory primitives (no libc, no compiler builtins). */
#include "kpi_api.h"

void *kpi_memset(void *dst, int c, unsigned long n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned long i;
    for (i = 0; i < n; i++) d[i] = (unsigned char)c;
    return dst;
}

void *kpi_memcpy(void *dst, const void *src, unsigned long n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    unsigned long i;
    /* Copy direction is irrelevant for non-overlapping driver buffers. */
    for (i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

unsigned long kpi_strlen(const char *s)
{
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}

int kpi_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
