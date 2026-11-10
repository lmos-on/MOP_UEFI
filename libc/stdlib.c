#include <stdint.h>
#include <stddef.h>
#include "stdlib.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: first-fit arena allocator (Step 5.3)
 *
 *  Layout: every block (free or live) starts with a 16-byte header holding
 *  its PAYLOAD size (bytes after the header) and a free-list next pointer.
 *  Live blocks never re-read the header after allocation, so the payload bytes
 *  are wholly the caller's.
 *
 *      [ mhdr {size,next} ][ payload .......... ]
 *
 *  ARENA_LEN sits in .bss (64 KiB, x86-64 aligned); the ELF loader's BSS-fill
 *  zeroes it, and the first call to malloc() carves the single free block out
 *  of it.  Alignment is 16 (the System V stack alignment), so any payload of
 *  SIZE bytes that struct-uses doubles stays valid; split blocks keep the
 *  guarantee because both the payload and every fresh header advance by a
 *  16-byte multiple.
 * ------------------------------------------------------------------------- */

#define ARENA_LEN   (64u * 1024u)
#define ALIGN       16u
#define HDR_SZ      ((unsigned)sizeof(struct mhdr))

struct mhdr {
    unsigned      size;     /* payload bytes available after this header */
    struct mhdr*  next;
};

static unsigned char g_arena[ARENA_LEN] __attribute__((aligned(16)));
static struct mhdr*  g_free;      /* head of the free list                */
static int           g_inited;

static unsigned round_up(unsigned n)
{
    return (n + (ALIGN - 1)) & ~(ALIGN - 1);
}

static void arena_init(void)
{
    g_free = (struct mhdr*)g_arena;
    g_free->size = ARENA_LEN - HDR_SZ;
    g_free->next = 0;
    g_inited = 1;
}

void* malloc(unsigned size)
{
    struct mhdr*  it;
    struct mhdr*  prev  = 0;
    unsigned      want;

    if (!g_inited)
        arena_init();

    want = round_up(size);
    if (want < ALIGN)
        want = ALIGN;                 /* every block at least header + 16   */

    for (it = g_free; it; prev = it, it = it->next) {
        if (it->size < want + HDR_SZ)
            continue;                 /* not enough room for header+want    */

        if (it->size >= want + HDR_SZ + HDR_SZ + ALIGN) {
            /* split: leave enough to make a second worthwhile free block   */
            struct mhdr* nxt = (struct mhdr*)((unsigned char*)it + HDR_SZ + want);
            nxt->size = it->size - HDR_SZ - want;
            nxt->next = it->next;
            it->size  = want;
            if (prev)
                prev->next = nxt;
            else
                g_free = nxt;
        } else {
            /* exact fit (or too small to split): shed the block outright   */
            it->size = want;
            if (prev)
                prev->next = it->next;
            else
                g_free = it->next;
        }
        it->next = 0;
        return (void*)((unsigned char*)it + HDR_SZ);
    }
    return 0;                         /* arena exhausted                    */
}

void free(void* p)
{
    struct mhdr* h;
    struct mhdr* it;
    struct mhdr* prev = 0;

    if (!p || !g_inited)
        return;

    h = (struct mhdr*)((unsigned char*)p - HDR_SZ);

    /* re-insert sorted-by-address so coalescing neighbours are adjacent    */
    for (it = g_free; it && (uintptr_t)it < (uintptr_t)h; prev = it, it = it->next)
        ;
    h->next = it;
    if (prev)
        prev->next = h;
    else
        g_free = h;

    /* merge with the successor (if physically adjacent) ...               */
    if (h->next &&
        (uintptr_t)h + HDR_SZ + h->size == (uintptr_t)h->next) {
        h->size += HDR_SZ + h->next->size;
        h->next  = h->next->next;
    }
    /* ... and with the predecessor (which may now reach through `h`)        */
    if (prev &&
        (uintptr_t)prev + HDR_SZ + prev->size == (uintptr_t)h) {
        prev->size += HDR_SZ + h->size;
        prev->next  = h->next;
    }
}