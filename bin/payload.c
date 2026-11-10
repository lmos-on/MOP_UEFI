/* ============================================================================
 *  MOP OS - /bin/payload (Step 5.3)
 *
 *  The binary init's fork child SYS_EXEC's into.  Linked exactly like init
 *  (own static libc copy at 0x800000, own BSS arena), it publishes its PID,
 *  demoes the string lib, writes through a fresh malloc block, demos SYS_READ
 *  returning EOF on a quiet stdin, and exits 42 - the code init's wait()
 *  verifies.
 * ==========================================================================*/
#include <stdint.h>
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"

void main(void)
{
    long   pid = syscall4(SYS_GETPID, 0, 0, 0);
    char*  buf;
    char   c;
    long   rr;
    unsigned i;

    printf("payload: running as PID %ld under SYS_EXEC\r\n", pid);

    printf("payload: strlen(\"payload\")=%lu strcmp(\"a\",\"b\")=%d\r\n",
           (unsigned long)strlen("payload"), strcmp("a", "b"));

    buf = (char*)malloc(96);
    if (!buf) {
        printf("payload: malloc FAIL - exiting 3\r\n");
        syscall4(SYS_EXIT, 3, 0, 0);
    }

    for (i = 0; i < 32; i++)
        buf[i] = (char)('A' + (i % 26));
    buf[32] = '\0';
    printf("payload: malloc(96)=%p holds \"%s\" (%lu bytes)\r\n",
           buf, buf, (unsigned long)strlen(buf));
    free(buf);

    rr = read(0, &c, 1);
    printf("payload: read(fd=0) -> %ld (0 = EOF, no console input today)\r\n", rr);

    printf("payload: work complete - exiting 42\r\n");
    syscall4(SYS_EXIT, 42, 0, 0);

    for (;;)                        /* SYS_EXIT never returns              */
        __asm__ volatile ("hlt");
}