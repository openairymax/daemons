// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_service_types.h
 * @brief 调度服务内部类型的唯一持有者：DAG 节点/图与服务结构体布局。
 * @details 服务实现单元与 DAG 引擎单元都需要看到这些布局，但两侧的
 *          函数契约各自独立。把类型单独成件后，sched_service_internal.h
 *          （服务面契约）与 sched_dag_internal.h（DAG 面契约）都只依赖
 *          本头，任一面的新增消费方不会抬高另一面的扇入。
 */

#ifndef AIRY_RT_SCHED_SERVICE_TYPES_H
#define AIRY_RT_SCHED_SERVICE_TYPES_H

#include "scheduler_service.h"
#include "platform.h"
#include "thread_pool.h"
#include "multi_agent_collaboration.h"
#include <linux/airymax/sched.h>

#define SCHED_TASK_RETAIN 64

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
    uint64_t agent_last_seen[AIRY_CAP_MAX_AGENTS];
    /* One-shot warning latch: ML_BASED requested without a wired planner
     * model degrades to WEIGHTED and logs the reason exactly once. */
    bool ml_warned;

    task_record_t *tasks[AIRY_CAP_MAX_TASKS];
    size_t task_count;
    int worker_post;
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
    sched_cancel_hook_t cancel_hook;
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

#endif /* AIRY_RT_SCHED_SERVICE_TYPES_H */
