/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc.c
 * @brief monit_d 机制层-策略层适配（gen5 装配的策略挂点）。
 *
 * monitor 服务单例 + 生命周期五钩子。本户为常量户：端点由
 * 生成头 svc_endpoint 经 daemon_ep_base 常量直填回填，cmdline use_tcp
 * 只升不降；服务参数不依赖 config 文件，svc_prepare 仅以 config_path
 * 落启动日志。
 * observe/info 两个内建域按原语义非阻断降级（init 失败仅记日志，
 * 对应方法族不可用）。业务逻辑在 service/observe/info/export 四域与
 * rpc/monit_rpc.c，30s 指标自监控定时器在 svc_activate 挂载。
 */

#include "svc_monit_d.h"

#include "monit_d_internal.h"
#include "export/prometheus_exporter.h"
#include "info/info_rpc.h"
#include "observe/observe_rpc.h"
#include "rpc/monit_rpc_trace.h"
#include "svc_logger.h"

#include <stdio.h>
#include <time.h>

#define METRICS_REPORT_INTERVAL_MS 30000

monitor_service_t *g_service = NULL;
uint64_t g_service_start_time = 0;

/* 观测面真实依赖探针：均以 monitor_service_health_check 的实时判据为准，
 * 未创建服务时明确不就绪/不健康，不再用进程静态标志冒充。 */
static int monit_health_probe(char *msg, size_t cap)
{
    if (!g_service) {
        if (msg && cap)
            snprintf(msg, cap, "service not created");
        return 0;
    }
    health_check_result_t *hr = NULL;
    int rc = monitor_service_health_check(g_service, "monit_d", &hr);
    int healthy = (rc == AIRY_SUCCESS && hr && hr->is_healthy);
    if (msg && cap) {
        snprintf(msg, cap, "%s",
                 (hr && hr->status_message) ? hr->status_message
                                            : (healthy ? "Healthy" : "Unhealthy"));
    }
    if (hr) {
        AIRY_FREE(hr->service_name);
        AIRY_FREE(hr->status_message);
        AIRY_FREE(hr);
    }
    return healthy;
}

static int monit_ready_probe(void)
{
    return monit_health_probe(NULL, 0);
}

static void metrics_tick(airy_event_loop_t *loop, uint64_t timer_id, void *user_data)
{
    (void)loop;
    (void)timer_id;
    (void)user_data;

    uint64_t scrape_count = 0, scrape_errors = 0;
    prometheus_exporter_get_scrape_stats(&scrape_count, &scrape_errors);
    SVC_LOG_INFO("C-L10: Metrics report — scrapes=%llu errors=%llu",
                 (unsigned long long)scrape_count, (unsigned long long)scrape_errors);

    prometheus_gauge_set("airy_monit_scrape_count", (double)scrape_count);
    prometheus_gauge_set("airy_monit_scrape_errors", (double)scrape_errors);
}

/* Base cadence for the periodic subsystem tick: the smallest configured
 * health/log/alert interval (metrics has its own timer). */
static uint32_t monit_tick_iv(const monitor_config_t *cfg)
{
    if (!cfg) {
        return 1000;
    }
    uint32_t iv = 0;
    const uint32_t cand[3] = {cfg->health_check_interval_ms, cfg->log_flush_interval_ms,
                              cfg->alert_check_interval_ms};
    for (size_t i = 0; i < 3; i++) {
        if (cand[i] && (!iv || cand[i] < iv)) {
            iv = cand[i];
        }
    }
    return iv ? iv : 1000;
}

static void monit_tick(airy_event_loop_t *loop, uint64_t timer_id, void *user_data)
{
    (void)loop;
    (void)timer_id;
    (void)user_data;
    monit_svc_tick(g_service);
}

int svc_prepare(const char *config_path)
{
    g_service_start_time = (uint64_t)time(NULL);

    SVC_LOG_INFO("Monitor service starting, manager=%s",
                 config_path ? config_path : "agentrt/manager/service/monit_d/monit.yaml");
    /* 本户不解析配置文件：显式声明 config_path 被忽略，实际使用内建默认值，
     * 避免运维修改文件后误以为已生效。 */
    if (config_path && config_path[0]) {
        SVC_LOG_WARN("config_path=%s is not parsed by monit_d; built-in defaults are used",
                     config_path);
    }

    monitor_config_t config = {.metrics_collection_interval_ms = 5000,
                               .health_check_interval_ms = 10000,
                               .log_flush_interval_ms = 30000,
                               .alert_check_interval_ms = 5000,
                               .log_file_path = "monitor.log",
                               .metrics_storage_path = "metrics",
                               .enable_tracing = true,
                               .enable_alerting = true};

    int ret = monitor_service_create(&config, &g_service);
    if (ret != AIRY_SUCCESS || !g_service) {
        SVC_LOG_ERROR("Failed to create monitor service (error=%d)", ret);
        g_service = NULL;
        return -1;
    }
    SVC_LOG_INFO("Monitor service created successfully");

    const monitor_config_t *cfg = monit_svc_config(g_service);
    if (cfg && cfg->metrics_storage_path && cfg->metrics_storage_path[0]) {
        (void)airy_mkdir_p(cfg->metrics_storage_path);
    }

    if (prometheus_exporter_init("monit_d") == 0) {
        int metrics_ret = prometheus_exporter_register_required_metrics();
        if (metrics_ret != 0) {
            SVC_LOG_WARN("C-L10: Some required metrics failed to register (ret=%d)", metrics_ret);
        }
    } else {
        SVC_LOG_ERROR("C-L10: Failed to initialize Prometheus exporter");
    }

    /* observe/info 为 monit_d 内建模块：失败仅降级，不阻断启动。 */
    obs_trace_set(mon_trace_fmt);
    obs_probe_set(monit_ready_probe, monit_health_probe);
    if (observe_rpc_init() != AIRY_SUCCESS) {
        SVC_LOG_ERROR("observe module init failed, observe_* methods unavailable");
    }
    if (info_rpc_init() != AIRY_SUCCESS) {
        SVC_LOG_ERROR("info module init failed, info_* methods unavailable");
    } else if (info_rpc_start() != AIRY_SUCCESS) {
        SVC_LOG_WARN("info collector thread not started, info history will be stale");
    }

    return 0;
}

int svc_activate(daemon_event_driver_t *driver, daemon_bootstrap_sd_t *bsd)
{
    (void)bsd;

    const monitor_config_t *cfg = monit_svc_config(g_service);
    uint32_t metrics_iv = (cfg && cfg->metrics_collection_interval_ms > 0)
                              ? cfg->metrics_collection_interval_ms
                              : METRICS_REPORT_INTERVAL_MS;
    daemon_event_driver_add_timer(driver, metrics_iv, metrics_tick, NULL);
    SVC_LOG_INFO("C-L10: Metrics report timer registered (%ums interval)", metrics_iv);

    uint32_t tick_iv = monit_tick_iv(cfg);
    daemon_event_driver_add_timer(driver, tick_iv, monit_tick, NULL);
    SVC_LOG_INFO("Monitor periodic tick registered (%ums interval)", tick_iv);
    return 0;
}

void svc_destroy(void)
{
    obs_trace_set(NULL);
    obs_probe_set(NULL, NULL);
    observe_rpc_cleanup();
    info_rpc_cleanup();
    prometheus_exporter_shutdown();
    if (g_service) {
        monitor_service_destroy(g_service);
        g_service = NULL;
    }
}

/* observe / info 方法族走动态注册（内建模块，不入 manifest
 * methods 静态表）；注册时点由生成态 main 在静态表落库后调用。 */
int svc_attach(void *dispatcher)
{
    if (observe_rpc_register(dispatcher) != 0)
        return -1;
    return info_rpc_register(dispatcher);
}
