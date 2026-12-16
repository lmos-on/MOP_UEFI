/* Linux intrusive doubly-linked list primitives (header-only struct). */
#include "kpi_api.h"

void kpi_list_init(struct list_head *head)
{
    if (!head) return;
    head->next = head;
    head->prev = head;
}

void kpi_list_add(struct list_head *n, struct list_head *head)
{
    if (!n || !head) return;
    n->next = head->next;
    n->prev = head;
    head->next->prev = n;
    head->next = n;
}

void kpi_list_add_tail(struct list_head *n, struct list_head *head)
{
    if (!n || !head) return;
    n->next = head;
    n->prev = head->prev;
    head->prev->next = n;
    head->prev = n;
}

void kpi_list_del(struct list_head *entry)
{
    if (!entry || !entry->next || !entry->prev) return;
    entry->prev->next = entry->next;
    entry->next->prev = entry->prev;
    entry->next = entry;
    entry->prev = entry;
}

int kpi_list_empty(const struct list_head *head)
{
    return !head || head->next == head;
}
