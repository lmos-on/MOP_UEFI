#ifndef LIBC_STRING_H
#define LIBC_STRING_H

#include <stddef.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: string & memory primitives (Step 5.3)
 *  Freestanding: no compiler-provided memcpy/memset (`-fno-builtin`), so the
 *  handful of helpers the printf/malloc machinery needs live here.
 * ------------------------------------------------------------------------- */

size_t strlen(const char* s);
int    strcmp(const char* a, const char* b);
char*  strchr(const char* s, int c);
void*  memset(void* dst, int c, size_t n);
void*  memcpy(void* dst, const void* src, size_t n);

#endif /* LIBC_STRING_H */
