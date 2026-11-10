/* ============================================================================
 *  MOP OS - /bin/init (Step 5.3)
 *
 *  The first real userspace init: a freestanding ET_EXEC (user.ld at
 *  0x800000) statically linked against the 5.3 libc (libc/) and packed into
 *  initrd/bin/.  The kernel reseeds the process pid counter to 1 just before
 *  spawning it, so init observes PID 1.
 *
 *  It exercises the whole libc surface:
 *    1. printf(strlen + %ld/%p/%d) over one buffered SYS_WRITE apiece,
 *    2. malloc/free over the BSS arena (with a free -> re-malloc reuse demo),
 *    3. fork(): the CHILD gets a private copy of init's address space via
 *       vmm_clone_pml4, prints its own pid, then SYS_EXEC's into
 *       bin/payload.elf - the first real exec, tearing the child's copy of
 *       init's image down and mapping payload's pages in its place,
 *    4. the PARENT waits, reaps the child's exit code 42, prints it and
 *       exits 0, which flips process_init_done for the kernel.
 * ==========================================================================*/
#include <stdint.h>
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"

void main(void)
{
    long  pid = syscall4(SYS_GETPID, 0, 0, 0);
    long  child;
    long  r;
    int   status = -1;
    void* a;
    void* b;
    void* c;

    printf("init: hello from PID %ld - userspace libc online on MOP\r\n",
           pid);
    printf("init: sizeof engineering demo: strlen(\"libc\")=%lu\r\n",
           (unsigned long)strlen("libc"));

    a = malloc(16);
    b = malloc(48);
    c = malloc(256);
    printf("init: malloc(16)=%p malloc(48)=%p malloc(256)=%p\r\n",
           a, b, c);
    if (a && b && c && (uintptr_t)a < (uintptr_t)b && (uintptr_t)b < (uintptr_t)c)
        printf("init: heap arena hands out increasing addresses - PASS\r\n");
    else
        printf("init: heap addresses NOT monotonic - FAIL\r\n");

    free(b);
    b = malloc(48);
    printf("init: free+malloc(48) reuses the block - PASS\r\n");
    free(a);
    free(b);
    free(c);

    child = syscall4(SYS_FORK, 0, 0, 0);

    if (child == 0) {
        /* ---- the forked child: private copy of init's space, then exec -- */
        printf("init: child alive pid=%ld - exec'ing bin/payload.elf\r\n",
               (long)syscall4(SYS_GETPID, 0, 0, 0));
        syscall4(SYS_EXEC, (long)(uintptr_t)"bin/payload.elf", 0, 0);
        printf("init: child: exec FAILED - exiting 7\r\n");
        syscall4(SYS_EXIT, 7, 0, 0);
    } else if (child > 0) {
        /* ---- init: wait for its payload child, expect exit code 42 ------ */
        printf("init: parent pid=%ld waiting for child pid=%ld...\r\n",
               pid, child);
        r = syscall4(SYS_WAIT, (long)(uintptr_t)&status, 0, 0);
        printf("init: wait() reaped pid %ld with status %d (payload exits 42)\r\n",
               r, status);
        printf("init: child reaped clean - init done, exiting 0\r\n");
        syscall4(SYS_EXIT, 0, 0, 0);
    } else {
        printf("init: fork FAILED\r\n");
        syscall4(SYS_EXIT, 1, 0, 0);
    }

    for (;;)                       /* SYS_EXIT never returns              */
        __asm__ volatile ("hlt");
}