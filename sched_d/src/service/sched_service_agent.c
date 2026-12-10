// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_service_agent.c
 * @brief Scheduler service - agent registry and strategy-selection domain.
 * @details Implements the agent management public APIs in scheduler_service.h
 *          (register/unregister/update agent status, schedule_task strategy
 *          selection, stats/health/reload) plus the mac_framework agent sync
 *          helper. Moved out of sched_service_impl.c (single-responsibility
 *          split): the service create/destroy lifecycle lives in
 *          sched_service_impl.c, the task-queue/worker domain in
 *          sched_service_task.c.
 */

#include "sched_service_internal.h"
#include "airy_memory.h"
#include "error.h"
#include "svc_logger.h"
#include "platform.h"
#include "multi_agent_collaboration.h"
#include <linux/airymax/sched.h>

#include <stdio.h>
#include <string.h>

/* Sync an agent to mac_framework (parallel delegation mode).
 * Field mapping: id/name truncated into fixed arrays; performance_score=weight
 * (load balancing), reliability_score=success_rate;
 * max_concurrent_tasks=dag_max_parallel (propagating the sched parallelism
 * config to mac selection throttling); available=is_available.
 * Caller must already hold service->lock (inner mac lock is nested, consistent
 * lock order, no deadlock). mac has no update semantics: unregister first
 * (ignore not found), then register, to implement refresh. */
static void sched_mac_sync_agent(sched_service_t *service, const agent_info_t *agent)
{
    if (!service->mac || !agent || !agent->agent_id)
        return;

    mac_agent_info_t ma;
    __builtin_memset(&ma, 0, sizeof(ma));
    AIRY_STRNCPY_TERM(ma.id, agent->agent_id, sizeof(ma.id));
    ma.id[sizeof(ma.id) - 1] = '\0';
    if (agent->agent_name) {
        AIRY_STRNCPY_TERM(ma.name, agent->agent_name, sizeof(ma.name));
        ma.name[sizeof(ma.name) - 1] = '\0';
    }
    ma.performance_score = agent->weight;
    ma.reliability_score = agent->success_rate;
    ma.max_concurrent_tasks = (int)service->dag_max_parallel;
    ma.available = agent->is_available;
    ma.capabilities_json = NULL;

    mac_framework_unregister_agent(service->mac, ma.id);
    if (mac_framework_register_agent(service->mac, &ma) != 0) {
        SVC_LOG_WARN("sched: mac register agent failed: %s", ma.id);
    }
}

/* Weight of a fresh feedback sample in the success/latency moving averages:
 * a fast enough response to a change in agent health (five samples dominate
 * the prior) while a single outlier cannot swing selection. */
#define SCHED_EMA_ALPHA 0.2f

/* Load denominator when DAG parallelism is not configured: with the serial
 * queue worker a single running task must not look like a saturated agent. */
#define SCHED_AGENT_CONC_FALLBACK 4u

/* Index of agent_id in agents[], or agent_count when absent. Caller holds
 * service->lock. */
static size_t sched_agent_idx(const sched_service_t *service, const char *agent_id)
{
    for (size_t i = 0; i < service->agent_count; i++) {
        if (strcmp(service->agents[i]->agent_id, agent_id) == 0)
            return i;
    }
    return service->agent_count;
}

/* Recompute load_factor from the in-flight count and re-sync the agent to
 * mac_framework so delegation selection sees the same pressure. Caller holds
 * service->lock (inner mac lock is nested in the established order). */
static void sched_stat_sync(sched_service_t *service, size_t index)
{
    uint32_t cap = service->dag_max_parallel ? service->dag_max_parallel :
                                                  SCHED_AGENT_CONC_FALLBACK;
    float load = (float)service->agent_inflight[index] / (float)cap;

    service->agents[index]->load_factor = load > 1.0f ? 1.0f : load;
    sched_mac_sync_agent(service, service->agents[index]);
}

/* Refresh the scheduling fields of the agent matching agent_info->agent_id
 * in place, then re-sync it to mac_framework. Returns true when a matching
 * agent was found. Caller keeps ownership of service->lock and of the
 * subsequent unlock/return. Observed statistics only overwrite the learned
 * values when the caller explicitly reports them: heartbeat-style
 * re-registration must not erase what real executions taught the scheduler. */
static bool sched_refresh(sched_service_t *service, const agent_info_t *agent_info)
{
    for (size_t i = 0; i < service->agent_count; i++) {
        if (strcmp(service->agents[i]->agent_id, agent_info->agent_id) == 0) {
            if (agent_info->reports_stats) {
                service->agents[i]->load_factor = agent_info->load_factor;
                service->agents[i]->success_rate = agent_info->success_rate;
                service->agents[i]->avg_response_time_ms = agent_info->avg_response_time_ms;
            }
            service->agents[i]->is_available = agent_info->is_available;
            service->agents[i]->weight = agent_info->weight;
            sched_mac_sync_agent(service, service->agents[i]);
            return true;
        }
    }
    return false;
}

int sched_agent_busy(sched_service_t *service, const char *agent_id)
{
    if (!service || !agent_id || !service->initialized)
        return AIRY_ERR_INVALID_PARAM;

    airy_mtx_lock(&service->lock);
    size_t idx = sched_agent_idx(service, agent_id);
    if (idx == service->agent_count) {
        airy_mtx_unlock(&service->lock);
        return AIRY_ERR_NOT_FOUND;
    }
    if (service->agent_inflight[idx] < UINT32_MAX)
        service->agent_inflight[idx]++;
    sched_stat_sync(service, idx);
    airy_mtx_unlock(&service->lock);
    return 0;
}

int sched_feedback(sched_service_t *service, const char *agent_id, bool ok, uint64_t latency_ms)
{
    if (!service || !agent_id || !service->initialized)
        return AIRY_ERR_INVALID_PARAM;

    airy_mtx_lock(&service->lock);
    size_t idx = sched_agent_idx(service, agent_id);
    if (idx == service->agent_count) {
        airy_mtx_unlock(&service->lock);
        return AIRY_ERR_NOT_FOUND;
    }

    agent_info_t *agent = service->agents[idx];
    float sample = ok ? 1.0f : 0.0f;
    uint32_t latency = latency_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)latency_ms;
    if (service->agent_samples[idx] == 0) {
        /* First observation seeds the average directly: no history exists to
         * dilute, and a zero-initialized EMA would keep a good agent at zero. */
        agent->success_rate = sample;
        agent->avg_response_time_ms = latency;
    } else {
        agent->success_rate =
            agent->success_rate * (1.0f - SCHED_EMA_ALPHA) + sample * SCHED_EMA_ALPHA;
        float ema = (float)agent->avg_response_time_ms * (1.0f - SCHED_EMA_ALPHA) +
                    (float)latency * SCHED_EMA_ALPHA;
        agent->avg_response_time_ms = (uint32_t)ema;
    }
    if (service->agent_samples[idx] < UINT32_MAX)
        service->agent_samples[idx]++;
    if (service->agent_inflight[idx] > 0)
        service->agent_inflight[idx]--;

    sched_stat_sync(service, idx);
    SVC_LOG_DEBUG("sched: feedback agent=%s ok=%d latency=%u ms -> success=%.2f "
                  "avg_ms=%u load=%.2f",
                  agent->agent_id, ok ? 1 : 0, latency, (double)agent->success_rate,
                  agent->avg_response_time_ms, (double)agent->load_factor);
    airy_mtx_unlock(&service->lock);
    return 0;
}

int sched_service_register_agent(sched_service_t *service, const agent_info_t *agent_info)
{
    if (!service || !agent_info || !service->initialized) {
        SVC_LOG_ERROR("sched_service_register_agent: NULL parameter or not initialized "
                      "(service=%p, agent_info=%p, initialized=%d)",
                      (const void *)service, (const void *)agent_info,
                      service ? service->initialized : -1);
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&service->lock);
    if (service->agent_count >= AIRY_CAP_MAX_AGENTS) {
        SVC_LOG_ERROR("sched_service_register_agent: max agents exceeded (count=%zu, max=%d)",
                      service->agent_count, AIRY_CAP_MAX_AGENTS);
        airy_mtx_unlock(&service->lock);
        return AIRY_ERR_OVERFLOW;
    }

    if (sched_refresh(service, agent_info)) {
        airy_mtx_unlock(&service->lock);
        return 0;
    }

    agent_info_t *new_agent = (agent_info_t *)AIRY_CALLOC(1, sizeof(agent_info_t));
    if (!new_agent) {
        SVC_LOG_ERROR("sched_service_register_agent: calloc failed for new agent");
        airy_mtx_unlock(&service->lock);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    if (!agent_info->agent_id) {
        SVC_LOG_ERROR("sched_service_register_agent: agent_info->agent_id is NULL");
        AIRY_FREE(new_agent);
        airy_mtx_unlock(&service->lock);
        return AIRY_ERR_INVALID_PARAM;
    }
    new_agent->agent_id = AIRY_STRDUP(agent_info->agent_id);
    new_agent->agent_name =
        agent_info->agent_name ? AIRY_STRDUP(agent_info->agent_name) : AIRY_STRDUP("");
    if (!new_agent->agent_id || !new_agent->agent_name) {
        SVC_LOG_ERROR("sched_service_register_agent: strdup failed for agent fields (agent_id=%p, "
                      "agent_name=%p)",
                      (const void *)new_agent->agent_id, (const void *)new_agent->agent_name);
        AIRY_FREE(new_agent->agent_id);
        AIRY_FREE(new_agent->agent_name);
        AIRY_FREE(new_agent);
        airy_mtx_unlock(&service->lock);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    new_agent->load_factor = agent_info->load_factor;
    new_agent->success_rate = agent_info->success_rate;
    new_agent->avg_response_time_ms = agent_info->avg_response_time_ms;
    new_agent->is_available = agent_info->is_available;
    new_agent->weight = agent_info->weight;

    service->agents[service->agent_count] = new_agent;
    service->agent_inflight[service->agent_count] = 0;
    service->agent_samples[service->agent_count] = 0;
    service->agent_count++;
    SVC_LOG_INFO("sched: agent registered: id=%s name=%s avail=%d weight=%.2f "
                 "success_rate=%.2f load=%.2f (total_agents=%zu)",
                 new_agent->agent_id, new_agent->agent_name, new_agent->is_available,
                 (double)new_agent->weight, (double)new_agent->success_rate,
                 (double)new_agent->load_factor, service->agent_count);
    sched_mac_sync_agent(service, new_agent);
    airy_mtx_unlock(&service->lock);
    return 0;
}

int sched_service_unregister_agent(sched_service_t *service, const char *agent_id)
{
    if (!service || !agent_id || !service->initialized) {
        SVC_LOG_ERROR("sched_service_unregister_agent: NULL parameter or not initialized "
                      "(service=%p, agent_id=%p, initialized=%d)",
                      (const void *)service, (const void *)agent_id,
                      service ? service->initialized : -1);
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&service->lock);
    for (size_t i = 0; i < service->agent_count; i++) {
        if (strcmp(service->agents[i]->agent_id, agent_id) == 0) {
            if (service->mac) {

                mac_framework_unregister_agent(service->mac, agent_id);
            }
            AIRY_FREE(service->agents[i]->agent_id);
            AIRY_FREE(service->agents[i]->agent_name);
            AIRY_FREE(service->agents[i]);

            for (size_t j = i; j < service->agent_count - 1; j++) {
                service->agents[j] = service->agents[j + 1];
                service->agent_inflight[j] = service->agent_inflight[j + 1];
                service->agent_samples[j] = service->agent_samples[j + 1];
            }
            service->agent_count--;
            airy_mtx_unlock(&service->lock);
            return 0;
        }
    }
    airy_mtx_unlock(&service->lock);
    SVC_LOG_ERROR("sched_service_unregister_agent: agent not found (agent_id=%s)",
                  agent_id ? agent_id : "NULL");
    return AIRY_ERR_NOT_FOUND;
}

/* Per-strategy scoring: pure functions of (service, task, agent, candidate
 * index); higher score wins. The strategy dimension is declarative — adding
 * a strategy means one table row plus one function below, and the dispatch
 * loop never changes. Unknown enum values fall back to sched_score_default,
 * matching the previous switch default. */
typedef float (*sched_score_fn)(const sched_service_t *service,
                                const sched_task_info_t *task_info,
                                const agent_info_t *agent, size_t candidate_index);

static float sched_score_weighted(const sched_service_t *service,
                                  const sched_task_info_t *task_info,
                                  const agent_info_t *agent, size_t candidate_index)
{
    (void)service;
    (void)task_info;
    (void)candidate_index;
    return agent->weight * agent->success_rate * (1.0f - agent->load_factor);
}

/* "rr" = round robin (SCHED_RR convention), kept within the 20-byte
 * function-name budget enforced by the R4 gate. */
static float sched_score_rr(const sched_service_t *service,
                            const sched_task_info_t *task_info,
                            const agent_info_t *agent, size_t candidate_index)
{
    (void)task_info;
    (void)agent;
    if (service->agent_count == 0)
        return 0.0f;
    size_t slot = service->total_tasks_scheduled % service->agent_count;
    return slot == candidate_index ? 100.0f : 0.0f;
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
    return (agent->weight * agent->success_rate * (1.0f - agent->load_factor)) * pw;
}

static float sched_score_default(const sched_service_t *service,
                                 const sched_task_info_t *task_info,
                                 const agent_info_t *agent, size_t candidate_index)
{
    (void)service;
    (void)task_info;
    (void)candidate_index;
    return agent->weight;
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
static sched_score_fn sched_strategy_score(sched_service_t *service)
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

int sched_service_schedule_task(sched_service_t *service, const sched_task_info_t *task_info,
                                sched_result_t **result)
{
    if (!service || !task_info || !result || !service->initialized) {
        SVC_LOG_ERROR("sched_service_schedule_task: NULL parameter or not initialized (service=%p, "
                      "task_info=%p, result=%p, initialized=%d)",
                      (const void *)service, (const void *)task_info, (const void *)result,
                      service ? service->initialized : -1);
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&service->lock);
    sched_result_t *res = (sched_result_t *)AIRY_CALLOC(1, sizeof(sched_result_t));
    if (!res) {
        SVC_LOG_ERROR("sched_service_schedule_task: calloc failed for result");
        airy_mtx_unlock(&service->lock);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    agent_info_t *best_agent = NULL;
    float best_score = -1.0f;

    /* The strategy is fixed for the whole scan: resolve the scoring function
     * once, outside the candidate loop. */
    sched_score_fn score_fn = sched_strategy_score(service);

    for (size_t i = 0; i < service->agent_count; i++) {
        if (!service->agents[i]->is_available)
            continue;

        float score = score_fn(service, task_info, service->agents[i], i);

        if (score > best_score) {
            best_score = score;
            best_agent = service->agents[i];
        }
    }

    service->total_tasks_scheduled++;

    if (best_agent) {
        res->selected_agent_id = AIRY_STRDUP(best_agent->agent_id);
        res->confidence = best_score > 0 ? (best_score > 1.0f ? 1.0f : best_score) : 0.5f;
        res->estimated_time_ms = best_agent->avg_response_time_ms;
        /* O-66：选中/派发阶段不再累加 success，成功仅在任务终态
         * COMPLETED 时计入（见 sched_service_worker.c 完成分支）。 */
        SVC_LOG_DEBUG("sched: agent selected: task=%s agent=%s score=%.3f "
                      "confidence=%.2f strategy=%d candidates=%zu (avail filtered)",
                      task_info->task_id ? task_info->task_id : "?", best_agent->agent_id,
                      (double)best_score, (double)res->confidence, (int)service->config.strategy,
                      service->agent_count);
    } else {
        SVC_LOG_ERROR(
            "sched_service_schedule_task: no available agent found (agent_count=%zu, strategy=%d)",
            service->agent_count, service->config.strategy);
        res->selected_agent_id = NULL;
        res->confidence = 0.0f;
        res->estimated_time_ms = 0;
    }

    *result = res;
    airy_mtx_unlock(&service->lock);
    return 0;
}

int sched_service_get_stats(sched_service_t *service, void **stats)
{
    if (!service || !stats || !service->initialized) {
        SVC_LOG_ERROR("sched_service_get_stats: NULL parameter or not initialized (service=%p, "
                      "stats=%p, initialized=%d)",
                      (const void *)service, (const void *)stats,
                      service ? service->initialized : -1);
        return AIRY_ERR_INVALID_PARAM;
    }

    char *json_stats = (char *)AIRY_MALLOC(512);
    if (!json_stats) {
        SVC_LOG_ERROR("sched_service_get_stats: malloc failed for stats JSON");
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    size_t pending = 0;
    size_t running = 0;
    airy_mtx_lock(&service->lock);
    for (size_t i = 0; i < service->task_count; i++) {
        if (service->tasks[i]->status == SCHED_TASK_STATUS_PENDING)
            pending++;
        else if (service->tasks[i]->status == SCHED_TASK_STATUS_RUNNING)
            running++;
    }

    snprintf(json_stats, 512,
             "{\"agent_count\":%zu,\"total_tasks\":%llu,\"pending\":%zu,\"running\":%zu,"
             "\"success_rate\":\"%.2f\",\"strategy\":%d}",
             service->agent_count, (unsigned long long)service->total_tasks_scheduled, pending,
             running,
             service->total_tasks_scheduled > 0 ?
                 (float)service->total_success / (float)service->total_tasks_scheduled :
                 0.0f,
             service->config.strategy);
    airy_mtx_unlock(&service->lock);

    *stats = json_stats;
    return 0;
}

int sched_service_health_check(sched_service_t *service, bool *health_status)
{
    if (!service || !health_status || !service->initialized) {
        SVC_LOG_ERROR("sched_service_health_check: NULL parameter or not initialized (service=%p, "
                      "health_status=%p, initialized=%d)",
                      (const void *)service, (const void *)health_status,
                      service ? service->initialized : -1);
        return AIRY_ERR_INVALID_PARAM;
    }

    bool all_healthy = true;
    for (size_t i = 0; i < service->agent_count; i++) {
        if (service->agents[i]->load_factor > 0.95f) {
            all_healthy = false;
            break;
        }
    }

    *health_status = all_healthy && service->initialized;
    return 0;
}

