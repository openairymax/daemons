// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_service_score.c
 * @brief Scheduler strategy scoring domain.
 * @details 每种调度策略一个纯评分函数 + 声明式选择表；调度分派循环不随
 *          策略增加而改动。自 sched_service_agent.c 拆出以控制单文件规模。
 */

#include "sched_service_internal.h"
#include "svc_logger.h"

#include <string.h>

/* Per-strategy scoring: pure functions of (service, task, agent, candidate
 * index); higher score wins. The strategy dimension is declarative — adding
 * a strategy means one table row plus one function below, and the dispatch
 * loop never changes. Unknown enum values fall back to sched_score_default,
 * matching the previous switch default. */

/* Agents report their own load; an out-of-range or NaN report must not turn
 * the ranking negative (a negative score loses to every candidate and can
 * leave the scheduler with no selection at all). */
static float sched_clamp01(float v)
{
    if (!(v >= 0.0f))
        return 0.0f;
    return v > 1.0f ? 1.0f : v;
}

static float sched_weight(float w)
{
    if (!(w >= 0.0f))
        return 0.0f;
    return w > 1000.0f ? 1000.0f : w;
}

/* Observed latency factor: 1.0 for fresh/unmeasured agents so they are not
 * penalised before any feedback, decaying toward zero as the moving average
 * grows. 1000 ms is the half-weight point. */
static float sched_latency_f(const agent_info_t *agent)
{
    if (!agent->avg_response_time_ms)
        return 1.0f;
    return 1000.0f / (1000.0f + (float)agent->avg_response_time_ms);
}

static float sched_score_weighted(const sched_service_t *service,
                                  const sched_task_info_t *task_info,
                                  const agent_info_t *agent, size_t candidate_index)
{
    (void)service;
    (void)task_info;
    (void)candidate_index;
    return sched_weight(agent->weight) * sched_clamp01(agent->success_rate) *
           (1.0f - sched_clamp01(agent->load_factor)) * sched_latency_f(agent);
}

/* "rr" = round robin (SCHED_RR convention), kept within the 20-byte
 * function-name budget enforced by the R4 gate. */
static float sched_score_rr(const sched_service_t *service,
                            const sched_task_info_t *task_info,
                            const agent_info_t *agent, size_t candidate_index)
{
    (void)task_info;
    (void)candidate_index;
    if (!agent || !agent->is_available)
        return -1.0f;
    size_t avail = 0;
    size_t ordinal = 0;
    for (size_t i = 0; i < service->agent_count; i++) {
        const agent_info_t *cur = service->agents[i];
        if (!cur || !cur->is_available)
            continue;
        if (cur == agent || strcmp(cur->agent_id, agent->agent_id) == 0)
            ordinal = avail;
        avail++;
    }
    if (avail == 0)
        return 0.0f;
    return (service->total_tasks_scheduled % avail) == ordinal ? 100.0f : 0.0f;
}

static float sched_score_priority(const sched_service_t *service,
                                  const sched_task_info_t *task_info,
                                  const agent_info_t *agent, size_t candidate_index)
{
    (void)service;
    /* Priority strategy: amplify the selection score by task priority on top
     * of weighting (the more urgent the task, the more it prefers healthy,
     * low-load agents). */
    float pw = 1.0f;
    if (task_info->priority >= TASK_PRIORITY_URGENT)
        pw = 4.0f;
    else if (task_info->priority >= TASK_PRIORITY_HIGH)
        pw = 2.0f;
    else if (task_info->priority >= TASK_PRIORITY_NORMAL)
        pw = 1.5f;
    return (sched_weight(agent->weight) * sched_clamp01(agent->success_rate) *
            (1.0f - sched_clamp01(agent->load_factor)) * sched_latency_f(agent)) * pw;
}

static float sched_score_default(const sched_service_t *service,
                                 const sched_task_info_t *task_info,
                                 const agent_info_t *agent, size_t candidate_index)
{
    (void)service;
    (void)task_info;
    (void)candidate_index;
    return sched_weight(agent->weight);
}

static const struct {
    sched_strategy_t strategy;
    sched_score_fn score;
} SCHED_STRATEGY_TABLE[] = {
    {SCHED_STRATEGY_WEIGHTED, sched_score_weighted},
    {SCHED_STRATEGY_ROUND_ROBIN, sched_score_rr},
    {SCHED_STRATEGY_PRIORITY_BASED, sched_score_priority},
};

/* Resolve the scoring function for the configured strategy. ML_BASED has no
 * planner model wired in this build, so it degrades honestly to WEIGHTED with
 * a single warning instead of silently ranking on a model that does not
 * exist. */
sched_score_fn sched_strategy_score(sched_service_t *service)
{
    sched_strategy_t strategy = service->config.strategy;
    if (strategy == SCHED_STRATEGY_ML_BASED) {
        if (!service->ml_warned) {
            service->ml_warned = true;
            SVC_LOG_WARN("sched: ML_BASED requested without a planner model "
                         "(enable_ml_strategy=%d, ml_model_path=%s); degrade to WEIGHTED",
                         service->config.enable_ml_strategy ? 1 : 0,
                         service->config.ml_model_path ? service->config.ml_model_path : "(none)");
        }
        strategy = SCHED_STRATEGY_WEIGHTED;
    }
    for (size_t k = 0; k < sizeof(SCHED_STRATEGY_TABLE) / sizeof(SCHED_STRATEGY_TABLE[0]); k++) {
        if (SCHED_STRATEGY_TABLE[k].strategy == strategy)
            return SCHED_STRATEGY_TABLE[k].score;
    }
    return sched_score_default;
}
