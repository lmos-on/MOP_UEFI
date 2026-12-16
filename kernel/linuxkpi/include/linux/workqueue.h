#ifndef _LINUX_WORKQUEUE_H
#define _LINUX_WORKQUEUE_H
#include <linux/types.h>
#include <linux/list.h>
struct work_struct {
    struct list_head entry;
    void (*func)(void *);
    void *data;
};
typedef struct work_struct work_struct;
int kpi_schedule_work(struct work_struct *work);
#define INIT_WORK(w, f)  do { (w)->func = (f); (w)->data = (void *)0; \
                              kpi_list_init(&(w)->entry); } while (0)
#define schedule_work(w) kpi_schedule_work((w))
#define cancel_work_sync(w) do { } while (0)
#endif
