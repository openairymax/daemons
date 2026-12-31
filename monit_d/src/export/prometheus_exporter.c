// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file prometheus_exporter.c
 * @brief C-L10: Prometheus scrape endpoint implementation.
 *
 * Implements the /metrics HTTP endpoint exposing the 14 required metrics
 * for Prometheus scraping. Metrics defined in engineering-standards manual
 * 16.1:
 *   1-10: core observability metrics
 *   11-14: memory-observability metrics
 */

#include "prometheus_exporter.h"

#include "airy_memory.h"
#include "daemon_platform_ext.h"
#include "svc_logger.h"
#include "unified_metrics.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *REQUIRED_METRICS[][5] = {
    /* {name, type, help, labels} */
    {"airy_cognition_latency_ms", "histogram", "Cognitive phase latency in milliseconds",
     "agent_id"},
    {"airy_llm_request_duration_ms", "histogram", "LLM request duration in milliseconds",
     "provider,model"},
    {"airy_llm_cost_usd_total", "counter", "Total LLM cost in USD", "provider"},
    {"airy_tool_call_total", "counter", "Total tool call count", "tool_name,status"},
    {"airy_memory_operations_total", "counter", "Total memory operations count", "layer,operation"},
    {"airy_hook_execution_ms", "histogram", "Hook execution latency in milliseconds",
     "hook_name,event"},
    {"airy_connection_health", "gauge", "Connection line health status (0=down, 1=up)",
     "connection_id"},
    {"airy_plugin_lifecycle_total", "counter", "Plugin lifecycle events total",
     "plugin_name,event"},
    {"airy_llm_retry_total", "counter", "Total LLM retry count", "provider,error_category"},
    {"airy_config_reload_total", "counter", "Total config reload count", "status"},

    {"airy_memory_rss_bytes", "gauge", "Resident memory size in bytes", ""},
    {"airy_memory_heap_bytes", "gauge", "Heap memory usage in bytes", ""},
    {"airy_memory_pool_utilization", "gauge", "Memory allocator pool utilization (0.0~1.0)", ""},
    {"airy_oom_events_total", "counter", "Total system OOM kill events", "level=\"system\""},

    {"airy_monit_scrape_count", "gauge", "Total Prometheus scrape requests handled", ""},
    {"airy_monit_scrape_errors", "gauge", "Total Prometheus scrape errors", ""},
};

#define REQUIRED_METRICS_COUNT (sizeof(REQUIRED_METRICS) / sizeof(REQUIRED_METRICS[0]))

static char g_module_name[UM_MODULE_NAME_LEN] = "monit_d";
static int g_initialized = 0;
static uint64_t g_scrape_count = 0;
static uint64_t g_scrape_errors = 0;

/* GCC/Clang 的 __atomic_load_n/__atomic_fetch_add 内建在 MSVC 无实现
 * （#120 实证 monit_d LNK2001 x2）。两个计数器为 uint64_t 且 fetch_add
 * 结果不使用：Windows 走 Interlocked*64（seq_cst；load=CompareExchange 哨
 * 兵 0，fetch_add=ExchangeAdd 返回旧值），POSIX 保持原 relaxed 语义。 */
#ifdef _WIN32
static uint64_t pmx_atomic_load_u64(volatile uint64_t *p)
{
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static uint64_t pmx_atomic_fetch_add_u64(volatile uint64_t *p, uint64_t v)
{
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, (LONG64)v);
}
#define PMX_ATOMIC_LOAD(p)       pmx_atomic_load_u64((p))
#define PMX_ATOMIC_FETCH_ADD(p, v) pmx_atomic_fetch_add_u64((p), (v))
#else
#define PMX_ATOMIC_LOAD(p)       __atomic_load_n((p), __ATOMIC_RELAXED)
#define PMX_ATOMIC_FETCH_ADD(p, v) __atomic_fetch_add((p), (v), __ATOMIC_RELAXED)
#endif

/** @brief Get the metric-type enum from a string name. */
static um_metric_type_t parse_metric_type(const char *type_str)
{
    if (!type_str)
        return UM_TYPE_GAUGE;
    if (strcmp(type_str, "counter") == 0)
        return UM_TYPE_COUNTER;
    if (strcmp(type_str, "gauge") == 0)
        return UM_TYPE_GAUGE;
    if (strcmp(type_str, "histogram") == 0)
        return UM_TYPE_HISTOGRAM;
    if (strcmp(type_str, "summary") == 0)
        return UM_TYPE_SUMMARY;
    return UM_TYPE_GAUGE;
}

int prometheus_exporter_init(const char *service_name)
{
    if (g_initialized) {
        SVC_LOG_WARN("C-L10: Prometheus exporter already initialized");
        return 0;
    }

    if (service_name && service_name[0]) {
        AIRY_STRNCPY_TERM(g_module_name, service_name, sizeof(g_module_name));
    }

    um_config_t config = um_create_default_config();
    AIRY_STRNCPY_TERM(config.service_name, g_module_name, sizeof(config.service_name));
    config.enable_default_metrics = true;
    config.scrape_interval_ms = 15000; /* 15s scrape interval */

    if (um_init(&config) != 0) {
        SVC_LOG_ERROR("C-L10: Failed to initialize unified metrics for '%s'", g_module_name);
        return AIRY_ERR_GENERIC_FAIL;
    }

    if (um_register_module(g_module_name, NULL) != 0) {
        SVC_LOG_ERROR("C-L10: Failed to register metrics module '%s'", g_module_name);
        um_shutdown();
        return AIRY_ERR_GENERIC_FAIL;
    }

    airy_mtx_init(&g_req_lock);
    g_initialized = 1;
    SVC_LOG_INFO("C-L10: Prometheus exporter initialized for '%s'", g_module_name);
    return 0;
}

void prometheus_exporter_shutdown(void)
{
    if (!g_initialized)
        return;

    um_unregister_module(g_module_name);
    um_shutdown();
    airy_mtx_destroy(&g_req_lock);
    g_initialized = 0;
    SVC_LOG_INFO("C-L10: Prometheus exporter shutdown");
}

int prometheus_exporter_register_required_metrics(void)
{
    if (!g_initialized) {
        SVC_LOG_ERROR("C-L10: Prometheus exporter not initialized, cannot register metrics");
        return AIRY_ERR_SYS_NOT_INIT;
    }

    int registered = 0;
    int failed = 0;

    for (size_t i = 0; i < REQUIRED_METRICS_COUNT; i++) {
        const char *name = REQUIRED_METRICS[i][0];
        const char *type_str = REQUIRED_METRICS[i][1];
        const char *help = REQUIRED_METRICS[i][2];
        const char *labels = REQUIRED_METRICS[i][3];

        um_metric_type_t type = parse_metric_type(type_str);

        if (um_register_metric(g_module_name, name, type, help, labels) == 0) {
            SVC_LOG_DEBUG("C-L10: Registered metric [%zu/%zu] %s (type=%s, labels=%s)", i + 1,
                          REQUIRED_METRICS_COUNT, name, type_str, labels[0] ? labels : "none");
            registered++;
        } else {
            SVC_LOG_WARN("C-L10: Failed to register metric %s", name);
            failed++;
        }
    }

    SVC_LOG_INFO("C-L10: Registered %d/%zu required metrics (%d failed)", registered,
                 REQUIRED_METRICS_COUNT, failed);

    return (failed > 0) ? -1 : 0;
}

int prometheus_exporter_handle_http(const char *request, size_t request_len, char **response,
                                    size_t *response_len)
{
    if (!request || !response || !response_len)
        return AIRY_ERR_INVALID_PARAM;

    if (request_len < 14)
        return AIRY_ERR_INVALID_PARAM;

    if (strncmp(request, "GET /metrics", 12) != 0)
        return AIRY_ERR_INVALID_PARAM;

    SVC_LOG_DEBUG("C-L10: Prometheus scrape request received (scrape #%llu)",
                  (unsigned long long)(PMX_ATOMIC_LOAD(&g_scrape_count) + 1));

    char *metrics_text = prometheus_exporter_get_metrics();
    if (!metrics_text) {
        /* P2: counters are updated from HTTP handler threads and read from the
         * monitor thread; use atomic ops instead of plain increments. */
        PMX_ATOMIC_FETCH_ADD(&g_scrape_errors, 1);
        SVC_LOG_ERROR("C-L10: Failed to collect metrics for scrape #%llu",
                      (unsigned long long)(PMX_ATOMIC_LOAD(&g_scrape_count) + 1));
        /* 500 Internal Server Error */
        const char *err_body = "Failed to collect metrics\n";
        size_t body_len = strlen(err_body);

        size_t buf_size = 256 + body_len;
        char *resp = (char *)AIRY_MALLOC(buf_size);
        if (!resp)
            return AIRY_ERR_OUT_OF_MEMORY;

        int header_len = snprintf(resp, buf_size,
                                  "HTTP/1.1 500 Internal Server Error\r\n"
                                  "Content-Type: text/plain\r\n"
                                  "Content-Length: %zu\r\n"
                                  "Connection: close\r\n"
                                  "\r\n",
                                  body_len);
        AIRY_MEMCPY(resp + header_len, err_body, body_len);
        *response = resp;
        *response_len = (size_t)header_len + body_len;
        return 0;
    }

    PMX_ATOMIC_FETCH_ADD(&g_scrape_count, 1);
    size_t metrics_len = strlen(metrics_text);

    SVC_LOG_INFO("C-L10: Prometheus scrape #%llu — %zu bytes of metrics",
                 (unsigned long long)(PMX_ATOMIC_LOAD(&g_scrape_count)),
                 metrics_len);

    char header_buf[256];
    int header_len = snprintf(header_buf, sizeof(header_buf),
                              "HTTP/1.1 200 OK\r\n"
                              "Content-Type: text/plain; version=0.0.4\r\n"
                              "Content-Length: %zu\r\n"
                              "Connection: close\r\n"
                              "\r\n",
                              metrics_len);

    size_t total_len = (size_t)header_len + metrics_len;
    char *resp = (char *)AIRY_MALLOC(total_len + 1);
    if (!resp) {
        AIRY_FREE(metrics_text);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    AIRY_MEMCPY(resp, header_buf, (size_t)header_len);
    AIRY_MEMCPY(resp + header_len, metrics_text, metrics_len);
    resp[total_len] = '\0';

    AIRY_FREE(metrics_text);

    *response = resp;
    *response_len = total_len;
    return 0;
}

void prometheus_gauge_set(const char *name, double value)
{
    if (!g_initialized || !name)
        return;
    um_gauge_set(g_module_name, name, value);
}

int prom_req(const char *name)
{
    if (!name)
        return 0;
    for (size_t i = 0; i < REQUIRED_METRICS_COUNT; i++) {
        if (strcmp(REQUIRED_METRICS[i][0], name) == 0)
            return 1;
    }
    return 0;
}

/* 直方图同步基线：obs 侧累计的是观测值总和，这里按增量喂给 um_observe，
 * 使 _sum 等于累计总和且 _count 等于观测次数。 */
static double g_req_sum[REQUIRED_METRICS_COUNT];
static airy_mtx_t g_req_lock;

void prom_req_sync(const char *name, double value)
{
    const char *type = NULL;
    size_t idx = 0;
    if (!name || !g_initialized)
        return;
    for (idx = 0; idx < REQUIRED_METRICS_COUNT; idx++) {
        if (strcmp(REQUIRED_METRICS[idx][0], name) == 0) {
            type = REQUIRED_METRICS[idx][1];
            break;
        }
    }
    if (!type)
        return;
    /* 直方图导出只读 sum/count，gauge_set 只写 value 会让 _sum/_count 恒 0。 */
    if (strcmp(type, "histogram") == 0 || strcmp(type, "summary") == 0) {
        airy_mtx_lock(&g_req_lock);
        double delta = value - g_req_sum[idx];
        if (delta < 0)
            delta = value;
        g_req_sum[idx] = value;
        um_observe(g_module_name, name, delta);
        airy_mtx_unlock(&g_req_lock);
    } else {
        um_gauge_set(g_module_name, name, value);
    }
}

char *prometheus_exporter_get_metrics(void)
{
    if (!g_initialized) {
        SVC_LOG_WARN("C-L10: Prometheus exporter not initialized");
        return NULL;
    }

    um_update_default_metrics();

    um_proc_sample_t proc_sample;
    if (um_sample_proc(&proc_sample) == 0) {
        prometheus_gauge_set("airy_memory_rss_bytes", proc_sample.rss_bytes);
        prometheus_gauge_set("airy_memory_heap_bytes", proc_sample.heap_bytes);
        prometheus_gauge_set("airy_memory_pool_utilization", proc_sample.pool_utilization);
        prometheus_gauge_set("airy_oom_events_total", proc_sample.oom_events);
    }

    prometheus_gauge_set("airy_monit_scrape_count",
                         (double)(PMX_ATOMIC_LOAD(&g_scrape_count)));
    prometheus_gauge_set("airy_monit_scrape_errors",
                         (double)(PMX_ATOMIC_LOAD(&g_scrape_errors)));

    char *result = um_export_prometheus_module(g_module_name);
    if (!result) {
        SVC_LOG_WARN("C-L10: Failed to export Prometheus metrics");
    }

    return result;
}

void prometheus_exporter_get_scrape_stats(uint64_t *out_count, uint64_t *out_errors)
{
    if (out_count)
        *out_count = PMX_ATOMIC_LOAD(&g_scrape_count);
    if (out_errors)
        *out_errors = PMX_ATOMIC_LOAD(&g_scrape_errors);
}
