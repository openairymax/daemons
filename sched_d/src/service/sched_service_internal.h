// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_service_internal.h
 * @brief Internal shared definitions of the scheduler service (task-scheduling
 *        domain + blueprint-scheduling DAG domain).
 * @details Defines struct sched_service (opaque externally; full layout
 *          here) and the DAG task-graph internal structures; declares
 *          cross-file shared helpers. Included directly only by the
 *          sched_service_*.c units (impl/agent/task/worker); the DAG-side
 *          contract header sched_dag_internal.h re-exposes it to the
 *          sched_dag_*.c units (dag_impl/engine/worker/parse).
 */

#ifndef AIRY_RT_SCHED_SERVICE_INTERNAL_H
#define AIRY_RT_SCHED_SERVICE_INTERNAL_H

#include "scheduler_service.h"
#include "platform.h"
#include "thread_pool.h"
#include "multi_agent_collaboration.h"
#include <linux/airymax/sched.h>
#include <cjson/cJSON.h>

/* ============================================================================
 * DAG task-graph internal structures (work-hall mechanism: node deps ->
 * topological dispatch -> status board)
 * ============================================================================ */

typedef struct sched_dag_node {
    char *id;
    char *goal;
    char *role;
    char *depends[SCHED_DAG_MAX_DEPS];
    size_t dep_count;
    sched_dag_node_status_t status;
    char *output;
    char *error;
    uint64_t started_at_ms;
    uint64_t finished_at_ms;

    /* Per-node execution budget (0 = inherit the graph-level timeout_ms, which
     * itself 0 means the dispatch transport default). Propagated down to the
     * executor so a hung agent reaches a terminal TIMEOUT instead of leaving
     * the node RUNNING forever. */
    uint32_t exec_timeout_ms;

    uint32_t max_retries;
    uint32_t retry_delay_ms;
    uint32_t retry_count;
    uint64_t retry_at_ms;

    char *validator_rule_json;
} sched_dag_node_t;

typedef struct sched_dag {
    char *dag_id;
    char *name;
    /* Top-level task input (raw user task text, optional): used as the agent
     * input for nodes whose goal is only a plan label (goal==id or empty),
     * so remote submissions still carry the actual task. */
    char *input;
    /* Optional task workspace (top-level "workspace_dir"): forwarded to the
     * agent runner so it chdir()s into the task directory before executing
     * (NULL = daemon cwd). */
    char *workspace_dir;
    sched_dag_node_t *nodes[SCHED_DAG_MAX_NODES];
    size_t node_count;
    sched_dag_status_t status;
    size_t terminal_count;
    uint64_t created_at_ms;
    uint64_t finished_at_ms;
    uint64_t retry_budget_ms;
    /* Graph-level default execution budget per node (0 = dispatch default);
     * a node-level exec_timeout_ms always wins. */
    uint32_t exec_timeout_ms;
} sched_dag_t;

struct sched_service {
    sched_config_t config;
    agent_info_t *agents[AIRY_CAP_MAX_AGENTS];
    size_t agent_count;
    uint64_t total_tasks_scheduled;
    uint64_t total_success;
    int initialized;
    /* Adaptive agent statistics, parallel to agents[]: in-flight executions
     * maintained by sched_busy()/sched_feedback(), and the number of
     * feedback samples that seed the exponential moving averages. */
    uint32_t agent_inflight[AIRY_CAP_MAX_AGENTS];
    uint32_t agent_samples[AIRY_CAP_MAX_AGENTS];
    /* One-shot warning latch: ML_BASED requested without a wired planner
     * model degrades to WEIGHTED and logs the reason exactly once. */
    bool ml_warned;

    task_record_t *tasks[AIRY_CAP_MAX_TASKS];
    size_t task_count;
    task_record_t *queue[AIRY_CAP_MAX_TASKS];
    size_t queue_head;
    size_t queue_tail;
    size_t task_seq;
    /* Unified lock: guards the agents array + task queue + task records + DAG
     * table. Worker and RPC threads access them concurrently (the original
     * single-threaded event loop needed no lock; with worker threads the lock
     * is mandatory, otherwise register_agent races with selection reads) */
    airy_mtx_t lock;
    airy_cond_t queue_cond;
    sched_task_executor_t executor;
    volatile int worker_run;
    airy_thread_t worker_thread;

    /* ---- DAG task graph execution engine (work-hall mechanism) ----
     * dags[] are persistent records (like tasks[]: not released during run,
     * cleaned up at destroy); the dag worker thread scans active graphs and
     * dispatches ready nodes one by one to the executor. */
    sched_dag_t *dags[SCHED_DAG_MAX_DAGS];
    size_t dag_count;
    size_t dag_seq;
    airy_cond_t dag_cond;
    volatile int dag_run;
    airy_thread_t dag_thread;

    /* ---- DAG parallel dispatch (mac_framework delegation wiring) ----
     * mac is created at create() time when config.dag_max_parallel>0; agent
     * register/unregister sync to mac; each round the dag worker collects a
     * batch of ready nodes (<= dag_batch_size), mac delegate_batch selects
     * agents -> dag_pool executes concurrently -> complete_task writes back ->
     * node states are written back after the batch barrier.
     * dag_max_parallel==0 keeps the original single-node serial dispatch. */
    mac_framework_t *mac;
    thread_pool_t *dag_pool;
    uint32_t dag_max_parallel;
    uint32_t dag_batch_size;
    bool dag_fatal_cascade;
    volatile size_t batch_pending;
    airy_mtx_t batch_lock;
    airy_cond_t batch_cond;
};

/* Cross-domain shared helpers (used by both sched_service_impl.c and
 * sched_dag_impl.c):
 * sched_dag_worker_thread - DAG worker-thread entry (defined in
 *   sched_dag_impl.c, started/stopped by sched_service_start_workers/
 *   stop_workers). */
void *sched_dag_worker_thread(void *arg);

/* Work-hall event wiring (2.8b, best-effort progress/result writes; defined
 * in sched_service_task.c, shared with the worker thread in
 * sched_service_worker.c). */
void sched_hall_progress(const char *task_id, const char *event, int priority);
void sched_hall_result(const char *task_id, const char *agent, const char *status,
                       uint64_t elapsed_ms, const char *output, const char *error);

/* DAG JSON parsing and topological validation (defined in
 * sched_dag_parse.c, called by sched_service_submit_dag): on success
 * returns a newly built sched_dag_t; on failure rolls back internally and
 * returns the specific error code. */
int sched_dag_validate_and_build(cJSON *root, sched_dag_t **out_dag);

/* Sole owner of sched_dag_t destruction (paired with the constructor above,
 * defined in sched_dag_parse.c): releases every node sub-allocation
 * (id/goal/role/validator rule/depends/output/error) plus the graph
 * (dag_id/name/input/workspace_dir) and the graph itself. NULL-safe.
 * Consumed by the parse rollback, the submit rollback (sched_dag_impl.c)
 * and the service shutdown sweep (sched_service_impl.c), so no call site
 * can drift from the struct layout. */
void sched_dag_free(sched_dag_t *dag);

/* 策略评分域（sched_service_score.c）：按配置策略返回候选评分函数。 */
typedef float (*sched_score_fn)(const sched_service_t *service,
                                const sched_task_info_t *task_info,
                                const agent_info_t *agent, size_t candidate_index);
sched_score_fn sched_strategy_score(sched_service_t *service);

#endif /* AIRY_RT_SCHED_SERVICE_INTERNAL_H */
