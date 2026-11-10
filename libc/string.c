#include <stdint.h>
#include <stddef.h>
#include "string.h"

size_t strlen(const char* s)
{
    const char* p = s;

    while (*p)
        p++;
    return (size_t)(p - s);
}

int strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

void* memset(void* dst, int c, size_t n)
{
    unsigned char* q = (unsigned char*)dst;

    while (n--)
        *q++ = (unsigned char)c;
    return dst;
}

void* memcpy(void* dst, const void* src, size_t n)
{
    const unsigned char* s = (const unsigned char*)src;
    unsigned char*       d = (unsigned char*)dst;

    while (n--)
        *d++ = *s++;
    return dst;
}