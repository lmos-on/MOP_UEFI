/* ============================================================================
 *  MOP OS - userspace process test (Step 5.2)
 *
 *  A freestanding, no-libc ELF64 program linked at 0x800000 (user.ld) and
 *  packed into the initrd (gen_initrd.py).  The kernel spawns it as a real
 *  PROCESS (private cloned PML4, scheduler-driven, ring 3).  It:
 *
 *    1. forks a child (SYS_FORK).  The child gets a private address space and
 *       sees pid 0; the parent sees the child's PID.
 *    2. the CHILD prints, burns CPU (letting the per-task TSS.RSP0 / CR3
 *       dance visibly interleave with the kernel + workers) and exits 42.
 *    3. the PARENT wait()s (SYS_WAIT) - sleeping until the child exits when
 *       its address space wakes it - prints the reaped code and exits 0.
 *
 *  All I/O is raw `syscall`, the register convention of syscall.h.
 * ==========================================================================*/
#include <stdint.h>

#define SYS_WRITE   0
#define SYS_FORK    2
#define SYS_EXEC    3
#define SYS_EXIT    4
#define SYS_WAIT    5

static long serv(long num, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}

static const char msg_say[] =
    "fork_test: parent up - forking a child process now";
static const char msg_child_init[] =
    "fork_test: CHILD: running in a private address space (pid=0 seen)";
static const char msg_child_done[] =
    "fork_test: CHILD: work done - exiting 42";
static const char msg_parent_wait[] =
    "fork_test: PARENT: wait()ing for the child...";
static const char msg_parent_reaped[] =
    "fork_test: PARENT: child reaped, status = ";
static const char msg_parent_exit[] =
    "fork_test: PARENT: done - exiting 0";
static const char msg_fail[] =
    "fork_test: fork() FAILED";

static void say(const char* s)
{
    long n = 0;
    const char* p;

    for (p = s; *p; p++)
        n++;
    (void)serv(SYS_WRITE, 1, (long)(uintptr_t)s, n);
}

static void sayc(char c)
{
    char b[2];
    b[0] = c;
    b[1] = '\0';
    say(b);
}

static void saylong(long v)
{
    char tmp[24];
    unsigned t = 0;

    if (v == 0) {
        sayc('0');
        return;
    }
    if (v < 0) {
        sayc('-');
        v = -v;
    }
    while (v > 0) {
        tmp[t++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (t > 0)
        sayc(tmp[--t]);
}

void main(void)
{
    long pid;
    int  status = -1;

    say(msg_say);
    say("\r\n");

    pid = serv(SYS_FORK, 0, 0, 0);

    if (pid == 0) {
        /* ---- child ---- */
        volatile unsigned long i;

        say(msg_child_init);
        say("\r\n");

        /* busy-burn: enough for the 100 Hz scheduler to preempt and for the
         * kernel/workers to visibly share the CPU while ring 3 spins ---- */
        for (i = 0; i < 0x10000000UL; i++)
            ;

        say(msg_child_done);
        say("\r\n");
        (void)serv(SYS_EXIT, 42, 0, 0);
    } else if (pid > 0) {
        /* ---- parent ---- */
        long r;

        say(msg_parent_wait);
        say("\r\n");
        r = serv(SYS_WAIT, (long)(uintptr_t)&status, 0, 0);

        say(msg_parent_reaped);
        say("\r\n  child_pid=");
        saylong(r);
        say(" status=");
        saylong(status);
        say("\r\n");

        say(msg_parent_exit);
        say("\r\n");
        (void)serv(SYS_EXIT, 0, 0, 0);
    } else {
        say(msg_fail);
        say("\r\n");
        (void)serv(SYS_EXIT, 1, 0, 0);
    }

    for (;;)                    /* SYS_EXIT never returns                      */
        __asm__ volatile ("hlt");
}