#include <stdint.h>
#include "syscall.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: syscall trampoline (Step 5.3)
 *
 *  `syscall` itself is the only privileged bridge a user program needs: the
 *  kernel armed EFER.SCE + LSTAR in syscall_init.  RCX (user return RIP) and
 *  R11 (user RFLAGS) are consumed by the CPU, so every generic-register
 *  trampoline must list them as clobbered.  The kernel restores everything
 *  else, so the function behaves exactly like a plain C call to the driver.
 * ------------------------------------------------------------------------- */

long syscall4(long num, long a1, long a2, long a3)
{
    long ret;

    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}