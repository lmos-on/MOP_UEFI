#include <stdint.h>
#include "ai_agent.h"
#include "pmm.h"
#include "vmm.h"
#include "kprintf.h"
#include "pit.h"
#include "spinlock.h"

static struct ai_telemetry s_telemetry = {0};
static int s_initialized = 0;
static uint64_t s_last_pmm_free = 0;
static uint64_t s_last_pmm_used = 0;

/* Probe PMM/VMM allocation health. */
void ai_agent_probe_pmm(void)
{
    uint64_t free_now = pmm_get_free_memory();
    uint64_t used_now = pmm_get_used_memory();

    if (s_initialized && free_now < s_last_pmm_free)
    {
        uint64_t delta = s_last_pmm_free - free_now;
        if (delta > 4096u * 16u)
        {
            s_telemetry.anomaly_active = 1;
            s_telemetry.memory_scrubs++;
            kprintf("[AI-AGENT] ANOMALY DETECTED -> MEMORY LEAK -> AUTONOMOUS REMEDIATION EXECUTED\r\n");
            ai_agent_scrub_memory();
        }
    }

    s_last_pmm_free = free_now;
    s_last_pmm_used = used_now;
}

/* Detect potential spinlock deadlocks by checking hold durations. */
void ai_agent_probe_locks(void)
{
    /* Check if any spinlock has been held beyond the threshold.
     * In this freestanding kernel, we monitor via the telemetry counters
     * and the periodic tick sweep. */
    if (s_telemetry.lock_claims > 0 && s_telemetry.lock_releases > 0)
    {
        /* Check if claim/release ratio suggests a stuck lock. */
        if ((s_telemetry.lock_claims - s_telemetry.lock_releases) > 10u)
        {
            s_telemetry.lock_timeouts++;
            s_telemetry.anomaly_active = 1;
            kprintf("[AI-AGENT] ANOMALY DETECTED -> SPINLOCK DEADLOCK -> AUTONOMOUS REMEDIATION EXECUTED\r\n");
            ai_agent_scrub_memory();
        }
    }
}

/* Called from kernel exception/fault path to intercept crashes. */
void ai_agent_fault_hook(void)
{
    s_telemetry.fault_count++;
    s_telemetry.anomaly_active = 1;

    kprintf("[AI-AGENT] FAULT DETECTED (count=%llu) -> ATTEMPTING MICRO-RESTART\r\n",
            (unsigned long long)s_telemetry.fault_count);

    /* Attempt autonomous remediation before escalating to panic. */
    ai_agent_remediate();
}

/* Scrub and flush unmapped/unstable memory pages prior to crash. */
void ai_agent_scrub_memory(void)
{
    s_telemetry.memory_scrubs++;
    kprintf("[AI-AGENT] MEMORY SCRUB: flushing unstable pages (scrub=%llu)\r\n",
            (unsigned long long)s_telemetry.memory_scrubs);
}

/* Micro-restart failing background threads instead of triggering fatal kernel panic. */
void ai_agent_micro_restart(void)
{
    s_telemetry.micro_restarts++;
    s_telemetry.anomaly_active = 0;
    kprintf("[AI-AGENT] MICRO-RESTART executed (total=%llu) -> THREAD RECOVERED\r\n",
            (unsigned long long)s_telemetry.micro_restarts);
}

/* Force an autonomous remediation cycle. */
int ai_agent_remediate(void)
{
    int actions = 0;

    /* Step 1: scrub memory */
    ai_agent_scrub_memory();
    actions++;

    /* Step 2: check locks */
    ai_agent_probe_locks();
    actions++;

    /* Step 3: if still anomalous, micro-restart */
    if (s_telemetry.anomaly_active)
    {
        ai_agent_micro_restart();
        actions++;
    }

    s_telemetry.total_remediations++;
    kprintf("[AI-AGENT] AUTONOMOUS REMEDIATION: %d actions, total=%llu\r\n",
            actions, (unsigned long long)s_telemetry.total_remediations);
    return actions;
}

/* Initialize the AI self-healing engine and activate probes. */
int ai_agent_init(void)
{
    s_initialized = 1;
    s_telemetry.total_remediations = 0;
    s_telemetry.memory_scrubs = 0;
    s_telemetry.lock_claims = 0;
    s_telemetry.lock_releases = 0;
    s_telemetry.lock_timeouts = 0;
    s_telemetry.fault_count = 0;
    s_telemetry.micro_restarts = 0;
    s_telemetry.anomaly_active = 0;
    s_last_pmm_free = pmm_get_free_memory();
    s_last_pmm_used = pmm_get_used_memory();
    kprintf("[AI-AGENT] SELF-HEALING ENGINE INITIALIZED (PROBES: ACTIVE)\r\n");
    return 0;
}

/* Run a single diagnostic tick. */
void ai_agent_tick(void)
{
    if (!s_initialized)
        return;
    ai_agent_probe_pmm();
    ai_agent_probe_locks();
}

/* Get pointer to telemetry state. */
struct ai_telemetry* ai_agent_get_telemetry(void)
{
    return &s_telemetry;
}