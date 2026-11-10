#include "event_queue.h"
#include "kprintf.h"
#include "sched_preempt.h"

event_queue_t g_mouse_queue;
event_queue_t g_keyboard_queue;

void event_queue_init(void)
{
    /* BSS zero-init: head=tail=0 (empty) */
    kprintf("EVENT: queues initialized (%u slots each)\r\n", EVENT_QUEUE_SIZE);
}

int event_queue_push(event_queue_t* q, const event_t* ev)
{
    if (!q || !ev)
        return -1;
    uint32_t head = q->head;
    uint32_t next = (head + 1) & EVENT_QUEUE_MASK;
    if (next == q->tail)
        return -1;   /* full, drop */
    q->buf[head] = *ev;
    __asm__ volatile ("" ::: "memory");
    q->head = next;
    __asm__ volatile ("" ::: "memory");
    return 0;
}

int event_queue_pop(event_queue_t* q, event_t* ev)
{
    if (!q || !ev)
        return -1;
    uint32_t tail = q->tail;
    if (tail == q->head)
        return -1;   /* empty */
    *ev = q->buf[tail];
    __asm__ volatile ("" ::: "memory");
    q->tail = (tail + 1) & EVENT_QUEUE_MASK;
    __asm__ volatile ("" ::: "memory");
    return 0;
}

int event_queue_empty(event_queue_t* q)
{
    if (!q)
        return 1;
    return q->head == q->tail;
}

uint32_t event_queue_pending(event_queue_t* q)
{
    if (!q)
        return 0;
    return (q->head - q->tail) & EVENT_QUEUE_MASK;
}