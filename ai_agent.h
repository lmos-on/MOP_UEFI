#ifndef MOP_AI_AGENT_H
#define MOP_AI_AGENT_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - AI Kernel Self-Healing & Crash Avoidance Engine (Step 11.5)
 *
 *  Lightweight telemetry probes and micro-heuristic diagnostic logic
 *  that monitors PMM/VMM allocation, spinlock hold durations, and
 *  system fault/trap exceptions.
 *
 *  int  ai_agent_init(void)      - Initialize probes and telemetry
 *  void ai_agent_tick(void)      - Periodic diagnostic sweep
 *  void ai_agent_probe_pmm(void) - Check PMM/VMM memory health
 *  void ai_agent_probe_locks(void) - Detect spinlock deadlocks
 *  void ai_agent_fault_hook(void) - Called on exception/trap
 *  void ai_agent_scrub_memory(void) - Flush unstable pages
 *  void ai_agent_micro_restart(void) - Restart failing threads
 * ------------------------------------------------------------------------- */

/* Spinlock hold-time threshold in PIT ticks (default 50 = 500ms at 100Hz). */
#define AI_LOCK_HOLD_THRESHOLD 50u

/* Memory scrub threshold: pages held longer than this are scrubbed. */
#define AI_SCRUB_AGE_THRESHOLD 200u

/* Maximum AI remediation cycles before escalating to panic. */
#define AI_MAX_REMEDIATIONS 3u

/* AI agent telemetry state. */
struct ai_telemetry {
    uint64_t total_remediations;
    uint64_t memory_scrubs;
    uint64_t lock_claims;
    uint64_t lock_releases;
    uint64_t lock_timeouts;
    uint64_t fault_count;
    uint64_t micro_restarts;
    int      anomaly_active;
};

/* Initialize the AI self-healing engine and activate probes. */
int ai_agent_init(void);

/* Run a single diagnostic tick: check PMM, locks, and fault counters. */
void ai_agent_tick(void);

/* PMM/VMM allocation health probe. Returns 0 if healthy. */
void ai_agent_probe_pmm(void);

/* Spinlock hold-duration probe. Detects potential CPU deadlocks. */
void ai_agent_probe_locks(void);

/* Fault/trap exception hook - called from kernel exception path. */
void ai_agent_fault_hook(void);

/* Scrub and flush unmapped/unstable memory pages prior to crash. */
void ai_agent_scrub_memory(void);

/* Micro-restart failing background threads instead of kernel panic. */
void ai_agent_micro_restart(void);

/* Get pointer to telemetry state (for shell display). */
struct ai_telemetry* ai_agent_get_telemetry(void);

/* Force an autonomous remediation cycle. Returns number of actions taken. */
int ai_agent_remediate(void);

/* External references to kernel state for probes. */
extern volatile uint64_t timer_ticks;

#endif /* MOP_AI_AGENT_H */