#ifndef _LINUX_LIST_H
#define _LINUX_LIST_H
#include <linux/kernel.h>

struct list_head {
    struct list_head *next, *prev;
};

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

void kpi_list_init(struct list_head *head);
void kpi_list_add(struct list_head *n, struct list_head *head);
void kpi_list_add_tail(struct list_head *n, struct list_head *head);
void kpi_list_del(struct list_head *entry);
int  kpi_list_empty(const struct list_head *head);

#define INIT_LIST_HEAD(h)     kpi_list_init((h))
#define list_add(n, h)        kpi_list_add((n), (h))
#define list_add_tail(n, h)   kpi_list_add_tail((n), (h))
#define list_del(e)           kpi_list_del((e))
#define list_empty(h)         kpi_list_empty((h))
#define list_first_entry(h, t, m) container_of((h)->next, t, m)

#define list_for_each(pos, head) \
    for (pos = (head)->next; pos != (head); pos = pos->next)

#define list_for_each_entry(pos, head, member) \
    for (pos = container_of((head)->next, typeof(*pos), member); \
         &pos->member != (head); \
         pos = container_of(pos->member.next, typeof(*pos), member))

#define list_for_each_entry_safe(pos, n, head, member) \
    for (pos = container_of((head)->next, typeof(*pos), member), \
         n = container_of(pos->member.next, typeof(*pos), member); \
         &pos->member != (head); \
         pos = n, n = container_of(n->member.next, typeof(*n), member))
#endif
