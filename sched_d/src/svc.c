/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc.c
 * @brief sched_d 机制层-策略层适配（gen5 装配的策略挂点）。
 *
 * 服务单例 + 生命周期四钩子 + attach 动态注册。策略装配集中在
 * svc_prepare：config 缺省、DAG 级联/并行环境覆盖、服务创建与蓝图
 * 调度器（roadmap.* 方法族）初始化。业务逻辑在域层（sched_service_*
 * / sched_dag_* / sched_rpc_handlers）；agent_d 真实派发链在
 * sched_dispatch.c，经 svc_activate 注入为服务 executor。
 */

#include "svc_sched_d.h"

#include "airy_memory.h"
#include "daemon_heapstore_bootstrap.h"
#include "roadmap/roadmap_rpc.h"
#include "sched_daemon_internal.h"
#include "svc_logger.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* 服务单例：机制层经钩子间接驱动，不直接访问 */
sched_service_t *g_service = NULL;

/* O-65：健康检查/统计上报周期（来自 sched_config_t，供周期定时器消费） */
static uint32_t g_health_iv_ms = 0;
static uint32_t g_stats_iv_ms = 0;

static void sched_health_tick(airy_event_loop_t *loop, uint64_t timer_id, void *user_data)
{
    (void)loop;
    (void)timer_id;
    bool healthy = false;
    if (sched_service_health_check((sched_service_t *)user_data, &healthy) == AIRY_SUCCESS &&
        !healthy)
        SVC_LOG_WARN("sched: periodic health check reports unhealthy");
}

static void sched_stats_tick(airy_event_loop_t *loop, uint64_t timer_id, void *user_data)
{
    (void)loop;
    (void)timer_id;
    /* O-29：周期路径接入可观测性——真实产生 trace span 与 Prometheus
     * 指标导出（未初始化时该函数内部静默跳过）。 */
    daemon_observability_tick();
    void *stats = NULL;
    if (sched_service_get_stats((sched_service_t *)user_data, &stats) == AIRY_SUCCESS && stats) {
        SVC_LOG_INFO("sched: periodic stats %s", (const char *)stats);
        AIRY_FREE(stats);
    }
}

#define SCHED_CONFIG_DEFAULT "agentrt/manager/service/sched_d/sched.yaml"

static void sched_env_apply(sched_config_t *config)
{
    const char *fc = getenv("AIRY_DAG_FATAL_CASCADE");
    if (fc && *fc && strcmp(fc, "0") == 0) {
        config->dag_fatal_cascade = false;
        SVC_LOG_WARN("sched: DAG fatal-cascade disabled "
                     "(AIRY_DAG_FATAL_CASCADE=0) — any node failure aborts graph");
    }
    const char *par = getenv("AIRY_DAG_PARALLEL");
    if (par && *par) {
        unsigned long pv = strtoul(par, NULL, 10);
        if (pv > 0 && pv <= SCHED_DAG_MAX_NODES) {
            config->dag_max_parallel = (uint32_t)pv;
            SVC_LOG_INFO("sched: DAG parallel mode enabled via AIRY_DAG_PARALLEL=%lu", pv);
        } else {
            SVC_LOG_WARN("sched: invalid AIRY_DAG_PARALLEL=%s (1..%d), fallback serial",
                         par, SCHED_DAG_MAX_NODES);
        }
    }
}

int svc_prepare(const char *config_path)
{
    if (!config_path || !*config_path)
        config_path = SCHED_CONFIG_DEFAULT;

    /* WEIGHTED consumes the learned success-rate and load EMA written by
     * sched_feedback(); ROUND_ROBIN would ignore all runtime feedback. */
    sched_config_t config = {.strategy = SCHED_STRATEGY_WEIGHTED,
                             .health_check_interval_ms = 5000,
                             .stats_report_interval_ms = 10000,
                             .enable_ml_strategy = false,
                             .ml_model_path = NULL,
                             .max_agents = 100,
                             .dag_max_parallel = 0,
                             .dag_batch_size = 0,
                             .dag_fatal_cascade = true};
    sched_env_apply(&config);
    g_health_iv_ms = config.health_check_interval_ms;
    g_stats_iv_ms = config.stats_report_interval_ms;

    SVC_LOG_INFO("Scheduler service starting, manager=%s", config_path);
    int ret = sched_service_create(&config, &g_service);
    if (ret != AIRY_SUCCESS || !g_service) {
        SVC_LOG_ERROR("Failed to create scheduler service (error=%d)", ret);
        return -1;
    }

    if (roadmap_rpc_init() == AIRY_SUCCESS) {
        SVC_LOG_INFO("Roadmap scheduler (blueprint 3-tier) initialized");
    } else {
        SVC_LOG_WARN("Roadmap scheduler init failed - blueprint plan/absorb will be unavailable");
    }
    return 0;
}

int svc_activate(daemon_event_driver_t *driver, daemon_bootstrap_sd_t *bsd)
{
    (void)bsd;
    sched_service_set_executor(g_service, sched_dispatch_executor);
    sched_service_set_cancel_hook(g_service, sched_dispatch_cancel);
    if (sched_service_start_workers(g_service) != AIRY_SUCCESS) {
        SVC_LOG_ERROR("Failed to start scheduler worker thread");
        return -1;
    }
    /* O-65：把 health/stats 周期字段真正挂到事件循环定时器上。 */
    if (driver && g_service) {
        if (g_health_iv_ms > 0 &&
            daemon_event_driver_add_timer(driver, g_health_iv_ms, sched_health_tick,
                                          g_service) == 0)
            SVC_LOG_WARN("sched: failed to register health-check timer");
        if (g_stats_iv_ms > 0 &&
            daemon_event_driver_add_timer(driver, g_stats_iv_ms, sched_stats_tick,
                                          g_service) == 0)
            SVC_LOG_WARN("sched: failed to register stats-report timer");
    }
    return 0;
}

void svc_destroy(void)
{
    roadmap_rpc_cleanup();
    if (g_service) {
        sched_service_destroy(g_service);
        g_service = NULL;
    }
}

/* 蓝图调度方法族（plan/absorb/cancel/replan/status）：注册逻辑内聚在
 * roadmap_rpc.c，此处仅透传 dispatcher */
int svc_attach(void *dispatcher)
{
    return roadmap_rpc_register(dispatcher);
}
