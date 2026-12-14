// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file service.c
 * @brief Monitor service 生命周期、配置与健康探针域：monitor_service_create /
 *        monitor_service_destroy / monitor_service_health_check。
 *
 * 2026-08-27 域拆分（原 900 行 → 3 文件）：指标/日志/告警/报告域见
 * service_subsystems.c，Agent 执行追踪域见 service_agent_trace.c；
 * struct monitor_service 与各子系统条目类型经 monitor_service_internal.h
 * 共享。
 */

#include "airy_memory.h"
#include "daemon_errors.h"
#include "daemon_platform_ext.h"
#include "monitor_service_internal.h"
#include "svc_logger.h"

#include <stdlib.h>
#include <string.h>

int monitor_service_create(const monitor_config_t *config, monitor_service_t **service)
{
    if (!service) {
        return AIRY_ERR_INVALID_PARAM;
    }

    monitor_service_t *svc = (monitor_service_t *)AIRY_CALLOC(1, sizeof(monitor_service_t));
    if (!svc) {
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to allocate monitor service");
    }

    if (config) {
        AIRY_MEMCPY(&svc->config, config, sizeof(monitor_config_t));
        if (config->log_file_path) {
            svc->config.log_file_path = AIRY_STRDUP(config->log_file_path);
            if (!svc->config.log_file_path) {
                AIRY_FREE(svc);
                AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to duplicate log_file_path");
            }
        }
        if (config->metrics_storage_path) {
            svc->config.metrics_storage_path = AIRY_STRDUP(config->metrics_storage_path);
            if (!svc->config.metrics_storage_path) {
                AIRY_FREE(svc->config.log_file_path);
                AIRY_FREE(svc);
                AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to duplicate metrics_storage_path");
            }
        }
    } else {
        svc->config.metrics_collection_interval_ms = 5000;
        svc->config.health_check_interval_ms = 10000;
        svc->config.log_flush_interval_ms = 30000;
        svc->config.alert_check_interval_ms = 5000;
        svc->config.log_file_path = AIRY_STRDUP("monitor.log");
        if (!svc->config.log_file_path) {
            AIRY_FREE(svc);
            AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to duplicate default log_file_path");
        }
        svc->config.metrics_storage_path = AIRY_STRDUP("metrics");
        if (!svc->config.metrics_storage_path) {
            AIRY_FREE(svc->config.log_file_path);
            AIRY_FREE(svc);
            AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to duplicate default metrics_storage_path");
        }
        svc->config.enable_tracing = true;
        svc->config.enable_alerting = true;
    }

    /* loop_threshold 原先恒为 0（calloc 或调用方未填），check_loop 的
     * ratio > 0 判定因此对任何重复都会成立。这里统一归一化到 (0,1]，
     * 非法值（0/负数/NaN/>1）回落默认 0.5。 */
    if (!(svc->config.loop_threshold > 0.0 && svc->config.loop_threshold <= 1.0)) {
        svc->config.loop_threshold = MONITOR_DEFAULT_LOOP_THRESHOLD;
    }

    airy_mtx_init(&svc->alert_lock);
    airy_mtx_init(&svc->log_lock);
    airy_mtx_init(&svc->trace_lock);
    airy_mtx_init(&svc->metric_lock);

    svc->alert_count = 0;
    svc->log_count = 0;
    svc->log_write_idx = 0;
    svc->trace_count = 0;
    for (size_t i = 0; i < MAX_ACTIVE_AGENT_TRACES; i++) {
        svc->active_agent_traces[i] = NULL;
    }
    svc->metric_cache_count = 0;
    svc->last_health_ms = airy_time_wall_ms();
    svc->last_log_flush_ms = svc->last_health_ms;
    svc->last_alert_ms = svc->last_health_ms;
    svc->initialized = 1;
    svc->running = 0;

    *service = svc;

    SVC_LOG_INFO("Monitor service created (metrics_interval=%ums, tracing=%s, alerting=%s)",
                 svc->config.metrics_collection_interval_ms,
                 svc->config.enable_tracing ? "on" : "off",
                 svc->config.enable_alerting ? "on" : "off");
    return AIRY_SUCCESS;
}

int monitor_service_destroy(monitor_service_t *service)
{
    if (!service) {
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&service->alert_lock);
    for (size_t i = 0; i < service->alert_count; i++) {
        AIRY_FREE(service->alerts[i].alert_id);
        AIRY_FREE(service->alerts[i].message);
        AIRY_FREE(service->alerts[i].service_name);
        AIRY_FREE(service->alerts[i].resource_id);
    }
    airy_mtx_unlock(&service->alert_lock);
    airy_mtx_destroy(&service->alert_lock);

    airy_mtx_lock(&service->log_lock);
    for (size_t i = 0; i < service->log_count; i++) {
        size_t idx = (service->log_write_idx - service->log_count + i) % MAX_LOG_ENTRIES;
        AIRY_FREE(service->logs[idx].message);
        AIRY_FREE(service->logs[idx].service_name);
        AIRY_FREE(service->logs[idx].file);
        AIRY_FREE(service->logs[idx].function);
    }
    airy_mtx_unlock(&service->log_lock);
    airy_mtx_destroy(&service->log_lock);

    /* 未结束的活跃轨迹必须先 end 释放；end 自身取 trace_lock，故先在锁内
     * 整体摘除活跃表，解锁后再逐个结束，避免死锁。 */
    agent_execution_trace_t *leftover[MAX_ACTIVE_AGENT_TRACES];
    airy_mtx_lock(&service->trace_lock);
    for (size_t i = 0; i < MAX_ACTIVE_AGENT_TRACES; i++) {
        leftover[i] = service->active_agent_traces[i];
        service->active_agent_traces[i] = NULL;
    }
    for (size_t i = 0; i < service->trace_count; i++) {
        AIRY_FREE(service->traces[i].trace_id);
        AIRY_FREE(service->traces[i].operation_name);
        AIRY_FREE(service->traces[i].service_name);
        /* AIRY_FREE 不置空调用方指针（宏内只释放副本），残留的 trace_id
         * 会成为悬垂指针；随后 end_agent_trace 要按 trace_id 匹配，必须先
         * 清空并归零计数，避免比较已释放内存。 */
        service->traces[i].trace_id = NULL;
        service->traces[i].operation_name = NULL;
        service->traces[i].service_name = NULL;
    }
    service->trace_count = 0;
    airy_mtx_unlock(&service->trace_lock);
    for (size_t i = 0; i < MAX_ACTIVE_AGENT_TRACES; i++) {
        if (leftover[i]) {
            (void)monitor_service_end_agent_trace(service, leftover[i], AGENT_STATE_CANCELLED);
        }
    }
    airy_mtx_destroy(&service->trace_lock);

    airy_mtx_lock(&service->metric_lock);
    for (size_t i = 0; i < service->metric_cache_count; i++) {
        if (service->metric_cache[i]) {
            AIRY_FREE(service->metric_cache[i]->name);
            AIRY_FREE(service->metric_cache[i]->description);
            AIRY_FREE(service->metric_cache[i]);
        }
    }
    airy_mtx_unlock(&service->metric_lock);
    airy_mtx_destroy(&service->metric_lock);

    AIRY_FREE(service->config.log_file_path);
    AIRY_FREE(service->config.metrics_storage_path);

    service->initialized = 0;
    AIRY_FREE(service);

    SVC_LOG_INFO("Monitor service destroyed");
    return AIRY_SUCCESS;
}

const monitor_config_t *monit_svc_config(const monitor_service_t *service)
{
    return service ? &service->config : NULL;
}

/* 健康探针与 create/destroy 同域：它答的是「这个服务实例自身是否可用」，
 * 判据取 initialized 与未决告警计数——后者只经 alert_lock 读，告警的登记、
 * 解除与查询仍在 service_subsystems.c。 */
int monitor_service_health_check(monitor_service_t *service, const char *service_name,
                                 health_check_result_t **result)
{
    if (!service || !result) {
        return AIRY_ERR_INVALID_PARAM;
    }

    health_check_result_t *hr =
        (health_check_result_t *)AIRY_CALLOC(1, sizeof(health_check_result_t));
    if (!hr) {
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to allocate health check result");
    }

    hr->service_name = service_name ? AIRY_STRDUP(service_name) : AIRY_STRDUP("monitor_service");
    hr->is_healthy = service->initialized ? true : false;
    hr->timestamp = airy_time_wall_ms();
    hr->error_code = 0;

    airy_mtx_lock(&service->alert_lock);
    size_t unresolved_critical = 0;
    for (size_t i = 0; i < service->alert_count; i++) {
        if (!service->alerts[i].is_resolved && service->alerts[i].level >= ALERT_LEVEL_ERROR) {
            unresolved_critical++;
        }
    }
    airy_mtx_unlock(&service->alert_lock);

    if (unresolved_critical > 5) {
        hr->is_healthy = false;
        hr->status_message = AIRY_STRDUP("Too many unresolved critical alerts");
        hr->error_code = 1;
    } else if (unresolved_critical > 0) {
        hr->status_message = AIRY_STRDUP("Some unresolved alerts present");
    } else {
        hr->status_message = AIRY_STRDUP("Healthy");
    }

    *result = hr;
    return AIRY_SUCCESS;
}
