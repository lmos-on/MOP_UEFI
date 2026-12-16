/* Minimal workqueue bridge: schedule_work() runs the callback synchronously.
 * It is intentionally not asynchronous - no timer wheel or kthread queue is
 * introduced, which keeps the bridge inside the existing scheduler. */
#include "kpi_api.h"
#include "linux/workqueue.h"

int kpi_schedule_work(struct work_struct *work)
{
    if (!work || !work->func) return -1;
    work->func(work->data);
    return 0;
}
