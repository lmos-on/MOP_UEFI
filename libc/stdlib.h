#ifndef LIBC_STDLIB_H
#define LIBC_STDLIB_H

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: heap allocator (Step 5.3)
 *
 *  malloc/free over a static BSS arena.  The arena lives in the ELF's .bss,
 *  so the Step 4.3 loader's p_memsz > p_filesz path zero-fills it at exec
 *  time - the allocator finds its free block through an explicit init pass
 *  rather than depending on that zeroing.  First-fit, free-list, worst-case
 *  O(n), coalescing on free: all the invariants of a miniature kmalloc.
 * ------------------------------------------------------------------------- */

void* malloc(unsigned size);
void  free(void* p);
double strtod(const char* text, char** endptr);

#endif /* LIBC_STDLIB_H */