/* ============================================================================
 *  MOP OS - userspace demo application (Step 4.3)
 *
 *  A freestanding, no-libc ELF64 program linked at 0x800000 (user.ld).  It is
 *  packed into the initrd (gen_initrd.py), read out of the VFS by the kernel,
 *  parsed by elf.c and executed at CPL 3 via switch_to_user().
 *
 *  It talks to the kernel exclusively through the raw `syscall` instruction
 *  (safe because the kernel armed EFER.SCE + LSTAR in Step 4.2).  Register
 *  convention - System V AMD64 as established in syscall.h:
 *      RAX = syscall number, RDI/RSI/RDX = args 0..2, RCX/R11 clobbered.
 * ==========================================================================*/
#include <stdint.h>

#define SYS_WRITE   0
#define SYS_EXIT    4

static long serv(long num, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}

static const char msg1[] =
    "user_app.elf: loaded from initrd, mapped by elf.c - hello from an external ELF64!";
static const char msg2[] =
    "user_app.elf: work done - syscall-exiting back to the kernel.";
static unsigned int s_marker;                  /* .bss : must be zero-filled   */

void main(void)
{
    volatile unsigned long i;

    (void)serv(SYS_WRITE, 1, (long)(uintptr_t)msg1, (long)(sizeof(msg1) - 1U));

    /* stay in ring 3 a while - makes the CPL=3 window observable on -d int */
    for (i = 0; i < 0x08000000UL; i++)
        ;

    (void)serv(SYS_WRITE, 1, (long)(uintptr_t)msg2, (long)(sizeof(msg2) - 1U));

    s_marker = 0x1337;
    (void)serv(SYS_EXIT, 42, (long)(uintptr_t)&s_marker, 0);

    for (;;)                                    /* SYS_EXIT never returns     */
        __asm__ volatile ("hlt");
}