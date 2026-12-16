#ifndef _LINUX_TIMER_H
#define _LINUX_TIMER_H
#include <linux/types.h>
#include <linux/jiffies.h>
#include <linux/list.h>
struct timer_list {
    struct list_head entry;
    unsigned long expires;
    void (*function)(unsigned long);
    unsigned long data;
};
/* Timer-wheel dispatch is intentionally not implemented in the bridge;
 * these helpers keep driver source compiling without pulling in a new IRQ
 * controller (constraint [ص8]). */
static inline void init_timer(struct timer_list *t)
{
    kpi_list_init(&t->entry);
    t->function = (void (*)(unsigned long))0;
}
#define init_timer_on_stack(t) init_timer((t))
static inline void mod_timer(struct timer_list *t, unsigned long expires)
{
    t->expires = expires;
}
static inline int timer_pending(const struct timer_list *t)
{
    return t->function != (void (*)(unsigned long))0;
}
#define add_timer(t) do { } while (0)
#define del_timer(t) do { } while (0)
#endif
