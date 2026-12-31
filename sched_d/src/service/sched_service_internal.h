// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_service_internal.h
 * @brief Internal shared definitions of the scheduler service (task-scheduling
 *        domain + blueprint-scheduling DAG domain).
 * @details Declares cross-file shared helpers of the service units
 *          (impl/agent/task/worker/score); the shared type layouts live in
 *          sched_service_types.h and are re-exported here so existing
 *          consumers keep a single include.
 */

#ifndef AIRY_RT_SCHED_SERVICE_INTERNAL_H
#define AIRY_RT_SCHED_SERVICE_INTERNAL_H

#include "sched_service_types.h"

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
void sched_task_gc(sched_service_t *service);

/* 策略评分域（sched_service_score.c）：按配置策略返回候选评分函数。 */
typedef float (*sched_score_fn)(const sched_service_t *service,
                                const sched_task_info_t *task_info,
                                const agent_info_t *agent, size_t candidate_index);
sched_score_fn sched_strategy_score(sched_service_t *service);

#endif /* AIRY_RT_SCHED_SERVICE_INTERNAL_H */
