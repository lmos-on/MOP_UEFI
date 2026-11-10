#include <stdint.h>
#include <stddef.h>
#include "process.h"
#include "vmm.h"
#include "pmm.h"
#include "heap.h"
#include "elf.h"
#include "vfs.h"
#include "sched.h"
#include "kprintf.h"
#include "spinlock.h"
#include "apic.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - User Process Table : implementation (Step 5.2)
 *
 *  The process lifecycle is driven ENTIRELY from the scheduler task side:
 *  spawn/fork build a task whose first switch unrolls into user space,
 *  exit marks ZOMBIE + wakes the parent, wait reaps the zombie and destroys
 *  the private address space.  Every transition is an ordinary context
 *  switch, so there is no separate "process mode" in the kernel: a process
 *  IS a task with task->proc != NULL and task->cr3 != VMM_PML4_BASE.
 *
 *  The addresses below (PROC_STACK_VA etc.) live in the user half of the
 *  address space; the parent's clone machinery (vmm.c) is what gives each
 *  process private copies of every user leaf.
 * ------------------------------------------------------------------------- */

/* process_user_restart: the manufactured-frame RIP for a first-run task
 * (defined in syscall_entry.asm) - xor eax,eax; iretq -> user code. */
extern void process_user_restart(void);

/* Frame geometry shared with switch.asm / task.c (see task_stack_seed): the
 * 8-slot callee-saved frame, then the 5-slot IRETQ frame, above it. */
#define PFRAME_QWORDS   8UL
#define PFRAME_BYTES    (PFRAME_QWORDS * 8UL)     /* the callee-saved block    */
#define PFRAME_RFLAGS   0x002UL                   /* IF=0: trampoline window   */
                                                 /*  must stay interrupt-free  */
#define PFRAME_IRET     5UL                       /* RIP/CS/FLAGS/RSP/SS       */
#define PFRAME_TOTAL    (PFRAME_BYTES + PFRAME_IRET * 8UL)   /* 104 bytes      */

#define USER_IF_FLAGS   0x202UL                   /* user RFLAGS with IF=1     */
#define USER_CS         0x1BUL
#define USER_SS         0x23UL

/* ---- process table --------------------------------------------------------- */

volatile int process_test_done;
int          process_test_reaped_status;
process_t*   g_test_proc;
volatile int process_init_done;
process_t*   g_init_proc;
volatile int process_scan_done;
process_t*   g_scan_proc;

static process_t* s_list;          /* all live/zombie processes, singly linked */
static process_t* s_last;
static int        s_next_pid = 100;   /* process pids live above task pids      */

/* Step 10.2: guards the table links + pid allocator + state transitions
 * (exit/wait handshake). Heap/PMM/VMM ops use their own leaf locks; order
 * is always proc_lock -> {sched,net,heap,pmm,print}, never inverted
 * (schedule() itself takes nothing but sched_lock). */
static spinlock_t proc_lock;

static void kzero(void* p, unsigned n)
{
    unsigned char* q = (unsigned char*)p;
    unsigned i;
    for (i = 0; i < n; i++)
        q[i] = 0;
}

/* Unlink with the lock HELD (waitpid/reap paths). */
static void proc_unlink_locked(process_t* p)
{
    process_t* it = s_list;
    process_t* prev = 0;

    while (it && it != p) {
        prev = it;
        it = it->next;
    }
    if (!it)
        return;
    if (prev)
        prev->next = it->next;
    else
        s_list = it->next;
    if (s_last == p)
        s_last = prev;
    it->next = 0;
}

static void proc_unlink(process_t* p)
{
    uint64_t f;

    spinlock_acquire(&proc_lock, &f);
    proc_unlink_locked(p);
    spinlock_release(&proc_lock, f);
}

static process_t* proc_new(void)
{
    process_t* p = (process_t*)kmalloc(sizeof(process_t));
    uint64_t   f;

    if (!p)
        return 0;
    kzero(p, sizeof(process_t));
    spinlock_acquire(&proc_lock, &f);
    p->pid        = s_next_pid++;
    p->state      = PROC_RUNNABLE;
    p->exit_code  = 0;
    p->cr3        = 0;
    p->task       = 0;
    p->nframes    = 0;
    p->app_va_start = 0;
    p->app_va_end   = 0;
    p->next       = 0;
    if (s_last)
        s_last->next = p;
    else
        s_list = p;
    s_last = p;
    spinlock_release(&proc_lock, f);
    return p;
}

static void process_discard_unstarted(process_t* p, task_t* t)
{
    if (p && p->cr3) {
        vmm_free_user_pages(p->cr3);
        vmm_destroy_pml4(p->cr3);
        p->cr3 = 0;
    }
    if (t) {
        if (t->stack_base)
            pmm_free_block(t->stack_base);
        kfree(t);
    }
    if (p) {
        proc_unlink(p);
        kfree(p);
    }
}

void process_init(void)
{
    spinlock_init(&proc_lock);
    s_list = 0;
    s_last = 0;
    s_next_pid = 100;
    process_test_done        = 0;
    process_test_reaped_status = -1;
    g_test_proc              = 0;
    process_init_done        = 0;
    g_init_proc              = 0;
    process_scan_done        = 0;
    g_scan_proc              = 0;
    kprintf("PROC: process table online (pids start at 100)\r\n");
}

/* Reseed the pid allocator so the first 5.3 process (bin/init) becomes pid 1,
 * the historical unix init slot.  Called by kernel_main AFTER the 5.2 block
 * has finished using the 100+ range; the fork_test zombie left on the list
 * keeps its pid and never collides (both live in the same table namespace). */
void process_reset_pids(void)
{
    uint64_t f;

    spinlock_acquire(&proc_lock, &f);
    s_next_pid = 1;
    spinlock_release(&proc_lock, f);
    kprintf("PROC: pid counter reset - next spawned process is pid 1\r\n");
}

process_t* process_current(void)
{
    task_t* me = cpu_task();

    if (!me)
        return 0;
    return (process_t*)me->proc;
}

/* ----------------------------------------------------------------------------
 *  process_stack_seed : manufacture the first-ever context of a process task.
 *
 *  Layout on the task's OWN 4 KiB kernel stack (top is 16-aligned):
 *
 *      top - 104  [R15][R14][R13][R12][RBP][RBX][RFLAGS=0x200][RIP=restart]
 *      top -  40  [IRET.RIP][IRET.CS=0x1B][IRET.RFLAGS=0x202]
 *                 [IRET.RSP=u_rsp][IRET.SS=0x23]
 *      top         (unused)
 *
 *  The callee-saved slots are filled from the task's u_r15..u_rbx mirrors:
 *  ZERO for a spawn (the entry point's own prologue builds the user frame),
 *  the PARENT's live values for a fork child (which resumes inside main(),
 *  where RBP-relative locals must resolve against the child's copied stack).
 *
 *  cpu_switch_context pops the 8-slot block: RFLAGS <- 0x002 (IF=0, so the
 *  popfq..iretq window cannot be preempted) and `ret`s into
 *  process_user_restart, whose `iretq` then consumes the synthetic frame and
 *  lands in user mode at u_rip with RSP = u_rsp and IF=1.  A fork child gets
 *  eax=0 from the trampoline and so observes pid 0.
 * ------------------------------------------------------------------------- */
void process_stack_seed(task_t* t, uint64_t u_rsp, uint64_t u_rip)
{
    uint64_t  top  = (uint64_t)t->kstack_top;
    uint64_t  base = top - PFRAME_TOTAL;
    uint64_t* f    = (uint64_t*)base;
    uint64_t* ir   = (uint64_t*)(base + PFRAME_BYTES);

    f[0] = t->u_r15;                    /* R15                                   */
    f[1] = t->u_r14;                    /* R14                                   */
    f[2] = t->u_r13;                    /* R13                                   */
    f[3] = t->u_r12;                    /* R12                                   */
    f[4] = t->u_rbp;                    /* RBP (fork child: parent's frame base) */
    f[5] = t->u_rbx;                    /* RBX                                   */
    f[6] = PFRAME_RFLAGS;               /* RFLAGS = 0x002 (IF=0)                 */
    f[7] = (uint64_t)(uintptr_t)process_user_restart;

    ir[0] = u_rip;                     /* ROO user return RIP                   */
    ir[1] = USER_CS;                   /* user code segment (RPL 3)             */
    ir[2] = USER_IF_FLAGS;             /* user RFLAGS 0x202 (IF=1)              */
    ir[3] = u_rsp;                     /* user stack pointer                    */
    ir[4] = USER_SS;                   /* user data segment (RPL 3)             */

    t->rsp = base;
}

/* ----------------------------------------------------------------------------
 *  process_spawn (process_create_app) : shell / kernel bring-up of a userspace
 *  binary.  Clones the BOOT address space into a private PML4, maps the ELF in
 *  (through physical-identity writes - the target PML4 is not in CR3), plants
 *  a fresh USER stack, and enqueues the task so the first schedule() picks it
 *  up.  ppid = 0; there is no known parent and nothing waits for it - it runs
 *  to completion and sleeps in ZOMBIE until the kernel shuts down or repurposes.
 *
 *  When `args` is non-NULL (Step 8.1 scan spawns), the struct is also copied
 *  to SCAN_ARG_VA inside the fresh stack page (written through the physical
 *  identity map - the spawner always runs under the boot PML4), where Ring 3
 *  reads it as fixed-VA spawn arguments.  A NULL `args` writes magic = 0 so
 *  a recycled stack page can never ghost old arguments into a new process.
 * ------------------------------------------------------------------------- */
static process_t* process_spawn_impl(const char* name, uint64_t* out_entry,
                                     const scan_args_t* args,
                                     int cpu_affinity)
{
    vfs_node_t* f;
    process_t*  p;
    task_t*     t;
    uint64_t    entry = 0, vas = 0, vae = 0;
    uint64_t    stk;
    int         rc;

    f = vfs_resolve(vfs_root, name);
    if (!f || !(f->flags & FS_FILE)) {
        kprintf("PROC: '%s' not found in initrd - spawn FAIL\r\n", name);
        return 0;
    }

    p = proc_new();
    if (!p)
        return 0;
    t = (task_t*)kmalloc(sizeof(task_t));
    if (!t) {
        process_discard_unstarted(p, 0);
        return 0;
    }
    kzero(t, sizeof(task_t));
    t->stack_base = pmm_alloc_block();           /* process kstack (page algd) */
    if (!t->stack_base) {
        process_discard_unstarted(p, t);
        return 0;
    }

    t->pid        = p->pid;
    t->state      = TASK_READY;
    t->ticks      = 0;
    t->next       = 0;
    t->kstack_top = (uint64_t)t->stack_base + PAGE_SIZE;
    t->cr3        = 0;
    t->u_rsp      = 0;
    t->u_rip      = 0;
    t->u_flags    = 0;
    t->has_user   = 1;
    t->proc       = p;
    t->cpu_affinity = cpu_affinity;
    t->last_cpu     = -1;
    t->parked       = 1;                  /* seeded user frame is safe to steal */

    p->task = t;
    p->ppid = 0;
    p->cr3  = vmm_clone_pml4(VMM_PML4_BASE);
    if (!p->cr3) {
        kprintf("PROC: clone of boot addr space FAIL for '%s'\r\n", name);
        process_discard_unstarted(p, t);
        return 0;
    }
    t->cr3 = p->cr3;

    rc = elf_load_file_ex(f, p->cr3, &entry, &vas, &vae);
    if (rc != 0) {
        kprintf("PROC: elf_load_file_ex('%s') FAIL (%d)\r\n", name, rc);
        process_discard_unstarted(p, t);
        return 0;
    }
    p->app_va_start = vas;
    p->app_va_end   = vae;

    stk = (uint64_t)pmm_alloc_block();
    if (!stk || !vmm_map_page_ex(p->cr3, PROC_STACK_VA, stk,
                                  PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER)) {
        if (stk)
            pmm_free_block((void*)stk);
        kprintf("PROC: user stack mapping failed for '%s'\r\n", name);
        process_discard_unstarted(p, t);
        return 0;
    }
    /* Spawn-args block (Step 8.1 ABI): fixed VA near the stack top. */
    {
        volatile scan_args_t* dst =
            (volatile scan_args_t*)(stk + (SCAN_ARG_VA - PROC_STACK_VA));

        if (args) {
            dst->magic      = SCAN_ARG_MAGIC;
            dst->ip         = args->ip;
            dst->start_port = args->start_port;
            dst->end_port   = args->end_port;
        } else {
            dst->magic      = 0;
            dst->ip         = 0;
            dst->start_port = 0;
            dst->end_port   = 0;
        }
    }

    p->nframes = vmm_collect_user_frames(p->cr3, p->frames, PROC_MAX_FRAMES);

    t->u_rsp   = PROC_STACK_TOP - 8;             /* entry RSP % 16 == 8 (ABI)  */
    t->u_rip   = entry;
    t->u_flags = USER_IF_FLAGS;

    process_stack_seed(t, t->u_rsp, t->u_rip);
    sched_enqueue(t);

    kprintf("PROC: spawned '%s' pid=%d cr3=%p entry=%p app=[0x%x..0x%x] ulist=%d\r\n",
            name, p->pid, (void*)(uintptr_t)p->cr3, (void*)(uintptr_t)entry,
            (unsigned)vas, (unsigned)vae, p->nframes);
    if (out_entry)
        *out_entry = entry;
    return p;
}

process_t* process_create_app(const char* name, uint64_t* out_entry)
{
    return process_spawn_impl(name, out_entry, 0, -1);
}

process_t* process_create_app_on_cpu(const char* name, uint64_t* out_entry,
                                     int cpu)
{
    if (cpu < 0 || cpu >= (int)APIC_MAX_CPUS) {
        kprintf("PROC: invalid CPU affinity %d for '%s'\r\n", cpu, name);
        return 0;
    }
    return process_spawn_impl(name, out_entry, 0, cpu);
}

process_t* process_create_app_args(const char* name, uint64_t* out_entry,
                                   const scan_args_t* args)
{
    return process_spawn_impl(name, out_entry, args, -1);
}

/* ----------------------------------------------------------------------------
 *  process_fork : clone the RUNNING process.  The parent is mid-syscall, so
 *  its saved user state (u_rip/u_rsp/u_flags) is exactly the restore point for
 *  the child.  vmm_clone_pml4 gives the child private COPIES of the parent's
 *  user pages; the child resumes at the same post-syscall PC with RAX=0.
 *  Also logs the PMF "isolation" proof: the same virtual stack address now
 *  resolves to a DIFFERENT physical frame in each address space.
 * ------------------------------------------------------------------------- */
int process_fork(void)
{
    task_t*    me = cpu_task();
    process_t* mp = (process_t*)me->proc;
    process_t* cp;
    task_t*    ct;
    uint64_t   kstack;
    uint64_t   p_stk, c_stk;

    if (!me) {
        kprintf("[PROC] fork: cpu_task() returned NULL\r\n");
        return -1;
    }
    if (!mp) {
        kprintf("[PROC] fork: me->proc is NULL (task pid=%d)\r\n", me->pid);
        return -1;
    }
    if (me->u_rip == 0) {
        kprintf("[PROC] fork: me->u_rip == 0 (task pid=%d)\r\n", me->pid);
        return -1;
    }
    if (!me->has_user) {
        kprintf("[PROC] fork: me->has_user == 0 (task pid=%d)\r\n", me->pid);
        return -1;
    }

    cp = proc_new();
    if (!cp) {
        kprintf("[PROC] fork: proc_new() returned NULL\r\n");
        return -1;
    }
    ct = (task_t*)kmalloc(sizeof(task_t));
    if (!ct) {
        kprintf("[PROC] fork: kmalloc(task_t) returned NULL\r\n");
        return -1;
    }
    kzero(ct, sizeof(task_t));
    kstack = (uint64_t)pmm_alloc_block();
    if (!kstack) {
        kprintf("[PROC] fork: pmm_alloc_block() returned NULL\r\n");
        return -1;
    }

    ct->pid        = cp->pid;
    ct->state      = TASK_READY;
    ct->ticks      = 0;
    ct->next       = 0;
    ct->stack_base = (void*)kstack;
    ct->kstack_top = kstack + PAGE_SIZE;
    ct->cr3        = vmm_clone_pml4(mp->cr3);
    if (!ct->cr3) {
        kprintf("[PROC] fork: vmm_clone_pml4() returned NULL (parent pid=%d)\r\n", mp->pid);
        return -1;
    }
    ct->u_rsp     = me->u_rsp;
    ct->u_rip     = me->u_rip;
    ct->u_flags   = me->u_flags;
    /* The child resumes mid-main()'s inline post-syscall PC, so it needs the
     * parent's LIVE C callee-safe set (RBP drives main()'s frame locals). */
    ct->u_rbx     = me->u_rbx;
    ct->u_rbp     = me->u_rbp;
    ct->u_r12     = me->u_r12;
    ct->u_r13     = me->u_r13;
    ct->u_r14     = me->u_r14;
    ct->u_r15     = me->u_r15;
    ct->has_user  = 1;
    ct->proc      = cp;
    ct->cpu_affinity = me->cpu_affinity;
    ct->last_cpu     = -1;
    ct->parked       = 1;                 /* fork frame is safe before first run */

    cp->task          = ct;
    cp->ppid          = mp->pid;
    cp->state         = PROC_RUNNABLE;
    cp->cr3           = ct->cr3;
    cp->app_va_start  = mp->app_va_start;
    cp->app_va_end    = mp->app_va_end;
    cp->nframes       = vmm_collect_user_frames(cp->cr3, cp->frames,
                                                PROC_MAX_FRAMES);

    p_stk = vmm_resolve(mp->cr3, PROC_STACK_VA);
    c_stk = vmm_resolve(cp->cr3, PROC_STACK_VA);
    kprintf("PROC: fork: parent pid=%d -> child pid=%d cr3=%p (user stack "
            "parent=0x%x child=0x%x -> %s)\r\n",
            mp->pid, cp->pid, (void*)(uintptr_t)cp->cr3,
            (unsigned)p_stk, (unsigned)c_stk,
            (p_stk != c_stk) ? "ISOLATED (COW-free copy)" : "ALIASED !!");

    process_stack_seed(ct, ct->u_rsp, ct->u_rip);
    sched_enqueue(ct);

    return cp->pid;
}

/* ----------------------------------------------------------------------------
 *  process_exec (process_exec_impl) : swap the RUNNING process's image without
 *  leaving its address space.  The old image's PTEs are dropped (frames freed
 *  by list), a fresh ELF is mapped through the same hierarchy and a new USER
 *  stack planted; u_rip/u_rsp/u_flags are patched so the SYS_EXEC return path
 *  rebuilds the IRETQ frame to the NEW image.  IF is set again for the user.
 *  Spawnable name comes from the user (copied by the caller); `arg` is ignored
 *  in this incarnation.
 * ------------------------------------------------------------------------- */
void process_exec_impl(const char* path, const char* arg)
{
    task_t*    me = cpu_task();
    process_t* mp = (process_t*)me->proc;
    vfs_node_t* f;
    uint64_t   entry = 0, vas = 0, vae = 0;
    uint64_t   stk;
    int        rc;

    (void)arg;
    if (!mp)
        return;

    f = vfs_resolve(vfs_root, path);
    if (!f || !(f->flags & FS_FILE)) {
        kprintf("PROC: exec '%s' not found in initrd - staying put\r\n", path);
        return;
    }

    /* Remove every user mapping and its owned frame before loading the image. */
    vmm_free_user_pages(mp->cr3);
    mp->nframes = 0;

    rc = elf_load_file_ex(f, mp->cr3, &entry, &vas, &vae);
    if (rc != 0) {
        vmm_free_user_pages(mp->cr3);
        mp->app_va_start = 0;
        mp->app_va_end = 0;
        kprintf("PROC: exec '%s' FAIL (%d) - terminating after load failure\r\n",
                path, rc);
        process_exit(-1);
    }

    stk = (uint64_t)pmm_alloc_block();
    if (!stk || !vmm_map_page_ex(mp->cr3, PROC_STACK_VA, stk,
                                  PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER)) {
        if (stk)
            pmm_free_block((void*)stk);
        vmm_free_user_pages(mp->cr3);
        mp->app_va_start = 0;
        mp->app_va_end = 0;
        kprintf("PROC: exec '%s' user stack allocation failed\r\n", path);
        process_exit(-1);
    }

    mp->app_va_start = vas;
    mp->app_va_end   = vae;
    mp->nframes      = vmm_collect_user_frames(mp->cr3, mp->frames,
                                               PROC_MAX_FRAMES);

    me->u_rip   = entry;
    me->u_rsp   = PROC_STACK_TOP - 8;          /* entry RSP % 16 == 8 (ABI)  */
    me->u_flags = USER_IF_FLAGS;

    kprintf("PROC: exec '%s' pid=%d -> entry=%p rsp=0x%llx (SYS_EXEC return = 0)\r\n",
            path, mp->pid, (void*)(uintptr_t)entry,
            (unsigned long long)(PROC_STACK_TOP - 8));
}

/* ----------------------------------------------------------------------------
 *  process_exit : mark ZOMBIE, publish the code, wake the waiting parent and
 *  schedule away FOREVER (never iretq back into a dead process).
 * ------------------------------------------------------------------------- */
void process_exit(int code)
{
    task_t*    me = cpu_task();
    process_t* mp = me ? (process_t*)me->proc : 0;
    process_t* it;
    uint64_t   f;

    if (!me) {
        for (;;)
            __asm__ volatile ("hlt");
    }
    if (mp) {
        /* Capture the pid first: once ZOMBIE is published, another CPU may
         * reap + free this PCB at any moment - nothing of mp is safe after
         * the unlock below except through the task. */
        int self = mp->pid;

        spinlock_acquire(&proc_lock, &f);
        mp->exit_code = code;
        mp->state     = PROC_ZOMBIE;
        kprintf("PROC: pid %d EXIT(code=%d) -> ZOMBIE (ppid=%d)\r\n",
                mp->pid, code, mp->ppid);

        for (it = s_list; it; it = it->next) {
            if (it->pid == mp->ppid && it->task) {
                it->state        = PROC_RUNNABLE;
                it->task->state  = TASK_READY;      /* wake the waiter       */
                kprintf("PROC:   woke parent pid %d\r\n", it->pid);
            }
        }
        if (mp == g_test_proc)
            process_test_done = 1;
        if (mp == g_init_proc)
            process_init_done = 1;
        if (mp == g_scan_proc)
            process_scan_done = 1;
        spinlock_release(&proc_lock, f);

        /* A dying process must not leak kernel socket slots or leave UDP
         * listener ports armed behind it (Step 8.1). Lock order proc_lock
         * -> net_lock is respected (released proc above first). */
        sock_cleanup_process(self);
    }

    me->state = TASK_ZOMBIE;
    schedule();

    for (;;)                                   /* nowhere left to run         */
        __asm__ volatile ("hlt");
}

/* ----------------------------------------------------------------------------
 *  process_wait : wait for any (the first) ZOMBIE child and reap it: free the
 *  child's user frames by list, destroy its PML4, detach its task from the
 *  scheduler queue and free the task/PCB.  If children exist but none has
 *  exited, put the caller to sleep (TASK_SLEEPING keeps it parked through
 *  scheduler round-robins) and retry when the child's exit wakes it.  Returns
 *  the reaped child pid, or -1 when there are no children at all.
 * ------------------------------------------------------------------------- */
int process_waitpid(int* status)
{
    task_t*    me = cpu_task();
    process_t* mp = me ? (process_t*)me->proc : 0;
    uint64_t   f;

    if (!mp)
        return -1;

    for (;;) {
        process_t* zombie = 0;
        process_t* it;
        int        any = 0;

        /* Scan + reap + sleep-mark atomically w.r.t. exits (all under
         * proc_lock): the SLEEPING store below cannot slip between a
         * child's ZOMBIE store and its wakeup - no lost wakeup on SMP. */
        spinlock_acquire(&proc_lock, &f);
        for (it = s_list; it; it = it->next) {
            if (it->ppid == mp->pid) {
                any = 1;
                if (it->state == PROC_ZOMBIE) {
                    zombie = it;
                    break;
                }
            }
        }

        if (zombie) {
            int pid  = zombie->pid;
            int code = zombie->exit_code;

            kprintf("PROC: wait(): pid %d reaped child pid %d (exit=%d)\r\n",
                    mp->pid, pid, code);
            if (status)
                *status = code;
            if (mp == g_test_proc)
                process_test_reaped_status = code;

            /* SMP: the exiter marks ZOMBIE while still running on its own
             * stack - reap only once it parked (rsp saved, never resumable
             * since zombies are unpickable). Bounded: post-mark the exiter
             * only cleans sockets + schedules, needing no lock we hold. */
            while (zombie->task && !zombie->task->parked)
                __asm__ volatile ("pause" ::: "memory");
            process_free_frames(zombie);
            vmm_destroy_pml4(zombie->cr3);
            if (zombie->task) {
                sched_remove(zombie->task);      /* proc -> sched order    */
                if (zombie->task->stack_base)
                    pmm_free_block(zombie->task->stack_base);
                kfree(zombie->task);
            }
            proc_unlink_locked(zombie);
            kfree(zombie);
            spinlock_release(&proc_lock, f);
            return pid;
        }

        if (!any) {
            kprintf("PROC: wait(): pid %d has no children -> -1\r\n", mp->pid);
            spinlock_release(&proc_lock, f);
            return -1;
        }

        mp->state   = PROC_SLEEPING;
        me->state   = TASK_SLEEPING;
        kprintf("PROC: wait(): pid %d sleeping on child exit...\r\n", mp->pid);
        spinlock_release(&proc_lock, f);
        schedule();                   /* resumed when a child's exit woke us */
    }
}

/* Kernel-side reaper for shell-spawned jobs (Step 8.1 portscan): dispose ANY
 * zombie by pid regardless of ppid - the shell (a kernel task, ppid-less)
 * can never be a waitpid parent.  Mirrors the waitpid reap block exactly. */
int process_reap_pid(int pid, int* status)
{
    process_t* it;
    uint64_t   f;
    int        rc = -1;

    /* Serialized with waitpid exits (Step 10.2): two reapers can never free
     * the same zombie twice. */
    spinlock_acquire(&proc_lock, &f);
    for (it = s_list; it; it = it->next) {
        if (it->pid == pid && it->state == PROC_ZOMBIE) {
            int code = it->exit_code;

            kprintf("PROC: reaped pid %d (exit=%d)\r\n", pid, code);
            if (status)
                *status = code;
            /* SMP: see waitpid - never free a live stack. */
            while (it->task && !it->task->parked)
                __asm__ volatile ("pause" ::: "memory");
            process_free_frames(it);
            vmm_destroy_pml4(it->cr3);
            if (it->task) {
                sched_remove(it->task);
                if (it->task->stack_base)
                    pmm_free_block(it->task->stack_base);
                kfree(it->task);
            }
            if (it == g_scan_proc)
                g_scan_proc = 0;
            proc_unlink_locked(it);
            kfree(it);
            rc = pid;
            break;
        }
    }
    spinlock_release(&proc_lock, f);
    return rc;
}

void process_free_frames(process_t* p)
{
    int i;

    for (i = 0; i < p->nframes; i++) {
        if (p->frames[i]) {
            pmm_free_block((void*)p->frames[i]);
            p->frames[i] = 0;
        }
    }
    p->nframes = 0;
}