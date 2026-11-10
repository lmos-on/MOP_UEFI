#include <stdint.h>
#include "task.h"
#include "heap.h"
#include "vmm.h"
#include "sched.h"
#include "spinlock.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Kernel Threads : task control block management (Step 2.4)
 *
 *  STACK FRAME MANUFACTURING
 *  A thread that never ran has no saved context, so task_create builds one by
 *  hand. The frame MUST byte-match what cpu_switch_context(switch.asm) saves
 *  for a running task, otherwise the symmetric pop/ret would restore garbage:
 *
 *      frame slot          cpu_switch_context                manuf. value
 *      ------------------------------------------------------------------
 *      [rsp+ 0] R15        pushed : push r15                 0 (scratch)
 *      [rsp+ 8] R14        pushed : push r14                 0
 *      [rsp+16] R13        pushed : push r13                 0
 *      [rsp+24] R12        pushed : push r12                 0
 *      [rsp+32] RBP        pushed : push rbp                 0
 *      [rsp+40] RBX        pushed : push rbx                 0
 *      [rsp+48] RFLAGS     pushed : pushfq                  0x202 (IF on)
 *      [rsp+56] RIP        call/ret address                 entry point
 *
 *  Restore = pop R15..RBX, popfq (sets IF from slot), ret (pops RIP) - so a
 *  fresh thread wakes up INSIDE its entry function with interrupts enabled.
 *
 *  STACK ALIGNMENT DISCIPLINE
 *  The x86-64 SysV ABI demands RSP % 16 == 8 AT A FUNCTION ENTRY (callers must
 *  hold RSP % 16 == 0 so the call's 8-byte return address misaligns the callee).
 *  A `ret` into `entry` is NOT a call, so we must pre-select rsp to satisfy
 *  entry RSP % 16 == 8 directly:
 *      top    = stack_base + TASK_STACK_SIZE   // 16-aligned (kmalloc payloads
 *                                               // are 16-aligned, size %16==0)
 *      rsp    = top - 72                       // 64-byte frame + 8 pad
 *      entry RSP = rsp + 64 = top - 8          // ≡ 8  (mod 16)    <-- ABI ok
 *  The 8 pad bytes between the frame and `top` form the "return address" slot
 *  the compiler's own prologue expects; they are never dereferenced.
 * ------------------------------------------------------------------------- */

/* Layout offsets (mirror struct task: rsp at offset 0). */
#define TASK_OFF_RSP  0

/* Frame geometry (see table above). */
#define FRAME_QWORDS  8UL                      /* R15..RIP                 */
#define FRAME_BYTES   (FRAME_QWORDS * 8UL)     /* 64                       */
#define FRAME_RFLAGS  0x202UL                  /* IF | reserved bit 1      */
#define FRAME_PAD     8UL                      /* keeps entry RSP %16 == 8 */

/* os: switch_asm entry + scheduler queue + queue lock. */
void sched_enqueue(task_t* t);

static uint32_t s_next_pid = 1;

/* Build the manufactured first-depth frame at the top of a fresh stack. */
static void task_stack_seed(task_t* task, void (*entry)(void))
{
    uint64_t  top = (uint64_t)task->stack_base + TASK_STACK_SIZE;
    uint64_t  rsp = top - (FRAME_BYTES + FRAME_PAD);
    uint64_t* f   = (uint64_t*)rsp;

    f[0] = 0;                      /* R15                                     */
    f[1] = 0;                      /* R14                                     */
    f[2] = 0;                      /* R13                                     */
    f[3] = 0;                      /* R12                                     */
    f[4] = 0;                      /* RBP                                     */
    f[5] = 0;                      /* RBX                                     */
    f[6] = FRAME_RFLAGS;           /* RFLAGS = 0x202 (IF set)                 */
    f[7] = (uint64_t)entry;        /* RIP    = thread entry point             */

    task->rsp = rsp;
}

task_t* task_create(void (*entry)(void))
{
    return task_create_on(entry, -1);
}

task_t* task_create_on(void (*entry)(void), int cpu)
{
    task_t*  t;
    uint64_t f;

    t = (task_t*)kmalloc(sizeof(task_t));
    if (!t)
        return NULL;

    t->stack_base = kmalloc(TASK_STACK_SIZE);
    if (!t->stack_base) {
        kfree(t);
        return NULL;
    }

    /* PID + enqueue under the scheduler lock (Step 10.2: two CPUs must never
     * hand out the same pid or splice the queue concurrently). Heap work is
     * done (locks released) before touching scheduler state. */
    spinlock_acquire(&sched_lock, &f);
    t->pid        = s_next_pid++;
    spinlock_release(&sched_lock, f);

    t->state      = TASK_READY;
    t->ticks      = 0;
    t->next       = NULL;
    t->cr3        = VMM_PML4_BASE;         /* kernel threads share the boot    */
    t->kstack_top = (uint64_t)t->stack_base + TASK_STACK_SIZE;
    t->u_rsp      = 0;
    t->u_rip      = 0;
    t->u_flags    = 0;
    t->has_user   = 0;
    t->proc       = NULL;
    t->cpu_affinity = cpu;                /* -1 = any CPU (set pre-enqueue)   */
    t->last_cpu     = -1;
    t->parked       = 1;                  /* manufactured frame is safe to steal */
    task_stack_seed(t, entry);

    sched_enqueue(t);   /* READY task joins the RR queue (tail insert)     */

    return t;
}

void task_exit(void)
{
    /* Mark myself zombie and yield: schedule() picks the next READY task and
     * switches to it. Zombies are never selected again, so control only
     * returns here if every other task is also dead - park in that case. */
    extern void schedule(void);

    cpu_task()->state = TASK_ZOMBIE;
    schedule();

    for (;;)
        __asm__ volatile ("hlt");   /* only reached if nobody else is ready */
}