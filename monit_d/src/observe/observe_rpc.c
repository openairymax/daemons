// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file observe_rpc.c
 * @brief monit_d 观测域：动态指标表与 /status、/traces 快照导出。
 */

#include "airy_memory.h"
#include "airyrt_version.h"
#include "daemon_main.h"
#include "error.h"
#include "jsonrpc_helpers.h"
#include "method_dispatcher.h"
#include "observe_rpc.h"
#include "observe_http.h"
#include "export/prometheus_exporter.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define OBS_RPC_MAX_METRICS 256


typedef struct {
    char *name;
    char *help;
    obs_metric_type_t type;
    double value;
    char *unit;
    uint64_t updated_at;
} obs_metric_t;

static airy_mtx_t g_obs_lock;
static obs_metric_t g_obs_metrics[OBS_RPC_MAX_METRICS];
static size_t g_obs_metric_count;
static uint64_t g_obs_start_time;
static uint64_t g_obs_requests;
static uint64_t g_obs_errors;
static uint64_t g_obs_http_requests;
static int g_obs_ready;
static obs_probe_t g_obs_ready_probe;
static obs_health_t g_obs_health_probe;

static obs_trace_provider_t g_obs_trace_provider;

void obs_trace_set(obs_trace_provider_t provider)
{
    g_obs_trace_provider = provider;
}

void obs_probe_set(obs_probe_t ready, obs_health_t health)
{
    g_obs_ready_probe = ready;
    g_obs_health_probe = health;
}

int obs_rpc_ready(void)
{
    if (g_obs_ready_probe)
        return g_obs_ready_probe();
    return g_obs_ready;
}

int obs_rpc_health(char *msg, size_t cap)
{
    if (g_obs_health_probe)
        return g_obs_health_probe(msg, cap);
    if (msg && cap)
        snprintf(msg, cap, "%s", g_obs_ready ? "ok" : "starting");
    return g_obs_ready;
}

void obs_rpc_err(void)
{
    airy_mtx_lock(&g_obs_lock);
    uint64_t n = ++g_obs_errors;
    airy_mtx_unlock(&g_obs_lock);
    obs_rpc_record("airy_observe_errors_total", (double)n, "count", OBS_GAUGE);
}

uint64_t obs_rpc_uptime(void)
{
    return (uint64_t)time(NULL) - g_obs_start_time;
}

uint64_t obs_http_tick(void)
{
    airy_mtx_lock(&g_obs_lock);
    uint64_t n = ++g_obs_http_requests;
    airy_mtx_unlock(&g_obs_lock);
    return n;
}

int obs_rpc_status(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size < 128)
        return -1;
    obs_sync_self();
    airy_mtx_lock(&g_obs_lock);
    uint64_t http_reqs = g_obs_http_requests;
    uint64_t errors = g_obs_errors;
    size_t metrics = g_obs_metric_count;
    int ready = g_obs_ready;
    airy_mtx_unlock(&g_obs_lock);
    int n = snprintf(buffer, buffer_size,
                     "{\"status\":\"%s\",\"service\":\"monit_d\",\"version\":\"%s\","
                     "\"uptime_sec\":%llu,\"metrics_count\":%zu,"
                     "\"http_requests\":%llu,\"errors\":%llu}",
                     ready ? "ready" : "starting", AIRYRT_VERSION,
                     (unsigned long long)obs_rpc_uptime(), metrics,
                     (unsigned long long)http_reqs, (unsigned long long)errors);
    return (n > 0 && (size_t)n < buffer_size) ? n : -1;
}

int obs_rpc_traces(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size < 32)
        return -1;
    if (g_obs_trace_provider) {
        int n = g_obs_trace_provider(buffer, buffer_size);
        if (n > 0 && (size_t)n < buffer_size)
            return n;
    }
    int n = snprintf(buffer, buffer_size, "{\"count\":0,\"traces\":[]}");
    return (n > 0 && (size_t)n < buffer_size) ? n : -1;
}

/* 调用方持有 g_obs_lock。 */
static obs_metric_t *obs_find(const char *name)
{
    for (size_t i = 0; i < g_obs_metric_count; i++) {
        if (g_obs_metrics[i].name && strcmp(g_obs_metrics[i].name, name) == 0)
            return &g_obs_metrics[i];
    }
    if (g_obs_metric_count >= OBS_RPC_MAX_METRICS)
        return NULL;

    obs_metric_t *m = &g_obs_metrics[g_obs_metric_count];
    m->name = AIRY_STRDUP(name);
    m->help = AIRY_STRDUP(name);
    m->type = OBS_GAUGE;
    m->value = 0.0;
    m->unit = AIRY_STRDUP("count");
    m->updated_at = (uint64_t)time(NULL);
    g_obs_metric_count++;
    return m;
}

static int obs_valid_name(const char *name)
{
    if (!name || !(name[0] == '_' || (name[0] >= 'A' && name[0] <= 'Z') ||
                   (name[0] >= 'a' && name[0] <= 'z')))
        return 0;
    size_t len = 0;
    for (; name[len]; len++) {
        char c = name[len];
        if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9')))
            return 0;
    }
    return len <= 128;
}

int obs_rpc_record(const char *name, double value, const char *unit, obs_metric_type_t type)
{
    if (!obs_valid_name(name))
        return AIRY_EINVAL;
    if (type != OBS_GAUGE && type != OBS_COUNTER)
        return AIRY_EINVAL;

    airy_mtx_lock(&g_obs_lock);
    obs_metric_t *m = obs_find(name);
    if (!m) {
        airy_mtx_unlock(&g_obs_lock);
        return AIRY_EOVERFLOW;
    }
    if (!m->name || !m->help || !m->unit) {
        airy_mtx_unlock(&g_obs_lock);
        return AIRY_ENOMEM;
    }

    if (type == OBS_COUNTER)
        m->value += value;
    else
        m->value = value;

    m->type = type;
    m->updated_at = (uint64_t)time(NULL);
    if (unit && (!m->unit || strcmp(m->unit, unit) != 0)) {
        AIRY_FREE(m->unit);
        m->unit = AIRY_STRDUP(unit);
    }
    double synced_value = m->value;
    airy_mtx_unlock(&g_obs_lock);
    prom_req_sync(name, synced_value);
    return 0;
}

int obs_rpc_format(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size < 128)
        return AIRY_EINVAL;

    size_t off = 0;
    int rc = 0;
    buffer[0] = '\0';
    airy_mtx_lock(&g_obs_lock);
    for (size_t i = 0; i < g_obs_metric_count; i++) {
        obs_metric_t *m = &g_obs_metrics[i];
        if (!m->name || prom_req(m->name))
            continue;
        const char *type_str = m->type == OBS_COUNTER ? "counter" : "gauge";
        size_t remain = buffer_size - off;
        int added = snprintf(buffer + off, remain,
                             "# HELP %s %s\n"
                             "# TYPE %s %s\n"
                             "%s %.6f %llu\n",
                             m->name, m->help ? m->help : m->name, m->name, type_str, m->name,
                             m->value, (unsigned long long)(m->updated_at * 1000));
        if (added < 0) {
            buffer[off] = '\0';
            rc = -1;
            break;
        }
        if ((size_t)added >= remain) {
            buffer[buffer_size - 1] = '\0';
            rc = -2;
            break;
        }
        off += (size_t)added;
    }
    airy_mtx_unlock(&g_obs_lock);
    return rc < 0 ? rc : (int)off;
}

size_t obs_rpc_metric_count(void)
{
    airy_mtx_lock(&g_obs_lock);
    size_t count = g_obs_metric_count;
    airy_mtx_unlock(&g_obs_lock);
    return count;
}

int obs_rpc_handle_http(const char *request, size_t request_len, char **response,
                        size_t *response_len)
{
    if (!request || !response || !response_len)
        return -1;
    if (strncmp(request, "GET /metrics", 12) != 0)
        return -1;

    char *dyn = AIRY_MALLOC(OBS_HTTP_BUF);
    if (!dyn)
        return -1;
    obs_sync_self();
    int dyn_len = obs_rpc_format(dyn, OBS_HTTP_BUF);
    if (dyn_len < 0)
        dyn_len = (int)strnlen(dyn, OBS_HTTP_BUF);

    /* unified-metrics 注册表文本经 exporter 渲染（保留其 scrape 统计）。 */
    char *um_resp = NULL;
    size_t um_len = 0;
    const char *um_body = NULL;
    size_t um_body_len = 0;
    if (prometheus_exporter_handle_http(request, request_len, &um_resp, &um_len) == 0 &&
        um_resp) {
        const char *sep = strstr(um_resp, "\r\n\r\n");
        if (sep) {
            um_body = sep + 4;
            um_body_len = um_len - (size_t)(um_body - um_resp);
        }
    }

    size_t total = (size_t)dyn_len + um_body_len;
    char header[256];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: text/plain; version=0.0.4\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        total);

    char *buf = AIRY_MALLOC((size_t)hlen + total + 1);
    if (!buf) {
        AIRY_FREE(dyn);
        AIRY_FREE(um_resp);
        return -1;
    }
    AIRY_MEMCPY(buf, header, (size_t)hlen);
    if (dyn_len > 0)
        AIRY_MEMCPY(buf + hlen, dyn, (size_t)dyn_len);
    if (um_body_len > 0)
        AIRY_MEMCPY(buf + hlen + dyn_len, um_body, um_body_len);

    AIRY_FREE(dyn);
    AIRY_FREE(um_resp);
    *response = buf;
    *response_len = (size_t)hlen + total;
    return 0;
}

/* ── RPC 处理器（自 observe_d main.c 移植，语义不变） ──────────────── */

static void obs_count(uint64_t *counter, const char *self_metric)
{
    airy_mtx_lock(&g_obs_lock);
    (*counter)++;
    airy_mtx_unlock(&g_obs_lock);
    obs_rpc_record(self_metric, (double)*counter, NULL, OBS_GAUGE);
}

void obs_sync_self(void)
{
    if (!g_obs_ready)
        return;
    uint64_t uptime = (uint64_t)time(NULL) - g_obs_start_time;
    obs_rpc_record("airy_observe_uptime_seconds", (double)uptime, "seconds", OBS_GAUGE);
    obs_rpc_record("airy_observe_metrics_count", (double)obs_rpc_metric_count(), "count",
                   OBS_GAUGE);
}

static void obs_h_record(cJSON *params, int id, airy_sock_t client_fd)
{
    JSONRPC_REQUIRE(cJSON_IsObject(params), client_fd, "params object required", id);
    cJSON *namej = cJSON_GetObjectItem(params, "name");
    cJSON *valuej = cJSON_GetObjectItem(params, "value");
    cJSON *typej = cJSON_GetObjectItem(params, "type");
    cJSON *unitj = cJSON_GetObjectItem(params, "unit");
    JSONRPC_REQUIRE(cJSON_IsString(namej) && cJSON_IsNumber(valuej), client_fd,
                    "name (string) and value (number) required", id);
    obs_metric_type_t mtype = OBS_GAUGE;
    if (cJSON_IsString(typej)) {
        if (strcmp(typej->valuestring, "counter") == 0)
            mtype = OBS_COUNTER;
        else if (strcmp(typej->valuestring, "gauge") == 0)
            mtype = OBS_GAUGE;
        else {
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS,
                               "type must be gauge or counter", id);
            return;
        }
    }
    const char *unit = cJSON_IsString(unitj) ? unitj->valuestring : NULL;
    if (obs_rpc_record(namej->valuestring, valuej->valuedouble, unit, mtype) != 0) {
        obs_count(&g_obs_errors, "airy_observe_errors_total");
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "failed to record metric", id);
        return;
    }
    obs_count(&g_obs_requests, "airy_observe_requests_total");

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "status", "recorded");
    cJSON_AddStringToObject(result, "name", namej->valuestring);
    cJSON_AddNumberToObject(result, "value", valuej->valuedouble);
    cJSON_AddStringToObject(result, "type", mtype == OBS_COUNTER ? "counter" : "gauge");
    if (unit)
        cJSON_AddStringToObject(result, "unit", unit);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void obs_h_query(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *filter = NULL;
    if (cJSON_IsObject(params)) {
        cJSON *namej = cJSON_GetObjectItem(params, "name");
        if (cJSON_IsString(namej))
            filter = namej->valuestring;
    }
    obs_sync_self();

    cJSON *result = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    size_t count = 0;
    airy_mtx_lock(&g_obs_lock);
    for (size_t i = 0; i < g_obs_metric_count; i++) {
        obs_metric_t *mtr = &g_obs_metrics[i];
        if (!mtr->name)
            continue;
        if (filter && strcmp(mtr->name, filter) != 0)
            continue;
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", mtr->name);
        cJSON_AddNumberToObject(item, "value", mtr->value);
        cJSON_AddStringToObject(item, "type", mtr->type == OBS_COUNTER ? "counter" : "gauge");
        cJSON_AddStringToObject(item, "unit", mtr->unit ? mtr->unit : "");
        cJSON_AddItemToArray(arr, item);
        count++;
    }
    airy_mtx_unlock(&g_obs_lock);
    cJSON_AddNumberToObject(result, "count", (double)count);
    cJSON_AddItemToObject(result, "metrics", arr);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

#define OBS_DECLARE(name, fn)                                                                   \
    static void obs_m_##name(cJSON *params, int id, void *user_data)                            \
    {                                                                                           \
        fn(params, id, *(airy_sock_t *)user_data);                                               \
    }

OBS_DECLARE(record_metric, obs_h_record)
OBS_DECLARE(query_metrics, obs_h_query)
OBS_DECLARE(get_metrics, obs_h_query)

int observe_rpc_init(void)
{
    if (g_obs_ready)
        return 0;

    AIRY_MEMSET(g_obs_metrics, 0, sizeof(g_obs_metrics));
    g_obs_metric_count = 0;
    g_obs_requests = 0;
    g_obs_errors = 0;
    g_obs_http_requests = 0;
    g_obs_start_time = (uint64_t)time(NULL);
    airy_mtx_init(&g_obs_lock);
    g_obs_ready = 1;

    obs_rpc_record("airy_observe_requests_total", 0.0, "count", OBS_COUNTER);
    obs_rpc_record("airy_observe_errors_total", 0.0, "count", OBS_COUNTER);
    obs_rpc_record("airy_observe_http_requests_total", 0.0, "count", OBS_COUNTER);
    obs_rpc_record("airy_observe_metrics_count", 0.0, "count", OBS_GAUGE);
    obs_rpc_record("airy_observe_uptime_seconds", 0.0, "seconds", OBS_GAUGE);

    obs_http_start();
    SVC_LOG_INFO("observe_rpc: init complete (prometheus_port=%d)", OBS_HTTP_PORT);
    return 0;
}

void observe_rpc_cleanup(void)
{
    if (!g_obs_ready)
        return;

    obs_http_stop();
    airy_mtx_lock(&g_obs_lock);
    for (size_t i = 0; i < g_obs_metric_count; i++) {
        AIRY_FREE(g_obs_metrics[i].name);
        AIRY_FREE(g_obs_metrics[i].help);
        AIRY_FREE(g_obs_metrics[i].unit);
        g_obs_metrics[i].name = NULL;
        g_obs_metrics[i].help = NULL;
        g_obs_metrics[i].unit = NULL;
    }
    g_obs_metric_count = 0;
    airy_mtx_unlock(&g_obs_lock);
    airy_mtx_destroy(&g_obs_lock);
    g_obs_ready = 0;
    SVC_LOG_INFO("observe_rpc: cleaned up");
}

int observe_rpc_register(void *disp)
{
    /* observe_* 前缀登记：与 monit 原生 record_metric/get_metrics（嵌套
     * metric 对象语义）区分，避免覆盖 monit 语义；get_stats/health_check
     * 复用 monit 原生方法，不在此登记。 */
    static const method_desc_t methods[] = {
        {"observe_record_metric", obs_m_record_metric},
        {"observe_query_metrics", obs_m_query_metrics},
        {"observe_get_metrics", obs_m_get_metrics},
    };
    int rc = disp_register_all((method_dispatcher_t *)disp, methods,
                               sizeof(methods) / sizeof(methods[0]));
    if (rc == 0)
        SVC_LOG_INFO("observe_rpc: registered observe.* methods on monit_d dispatcher");
    return rc;
}
