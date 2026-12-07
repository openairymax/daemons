// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

#include "airy_memory.h"
/**
 * @file service.c
 * @brief Gateway service core implementation.
 */

#include "gateway_service.h"
#include "atomic_compat.h"
#include "daemon_platform_ext.h"
#include "airy_defaults.h"
/* stdio 网关线程经 platform 线程抽象（airy_thread_*）。airy_core 以
 * PUBLIC 传播 AIRY_USE_SCHEDULER_THREAD_IMPL（corekern CMakeLists 经
 * gateway OBJECT 库传递到本 TU），故别名不生效、声明由 corekern task.h
 * 提供（线程纳入调度器任务表记账）。无该定义的构建经 platform_process.h
 * 别名解析为平台原语——两腿原型一致，调用点无需区分。 */
#include "platform_process.h"
#ifdef AIRY_USE_SCHEDULER_THREAD_IMPL
#include "task.h"
#endif
#ifdef GATEWAY_HAS_HTTP
#include "http_gateway.h"
#endif
#ifdef GATEWAY_HAS_WS
#include "ws_gateway.h"
#include "ws_gateway_internal.h"
#endif

#include "stdio_gateway.h"
#ifdef AIRY_HAS_PROTOCOLS
#include "protocol_registry.h"
#endif
#ifdef GATEWAY_HAS_HTTP2
#include "http2_gateway.h"
#endif
/* 入口鉴权纯策略（0.1.15 WS-2 T-11a bind 侧 fail-closed） */
#include "gateway/auth/gateway_auth.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logging.h"

typedef enum {
    GW_STATE_CREATED = 0,
    GW_STATE_INITIALIZED,
    GW_STATE_RUNNING,
    GW_STATE_STOPPED
} gw_state_t;

struct gateway_service_s {
    gateway_service_config_t config;
    gw_state_t state;
    atomic_uint_fast64_t requests_total;
    atomic_uint_fast64_t requests_failed;
#ifdef GATEWAY_HAS_HTTP
    gateway_t *http_gateway;
#endif
#ifdef GATEWAY_HAS_WS
    gateway_t *ws_gateway;
#endif
    gateway_t *stdio_gateway;
    airy_thread_t stdio_thread;
    int stdio_thread_started;
#ifdef GATEWAY_HAS_HTTP2
    gateway_t *http2_gateway;
#endif
    gateway_service_handler_t handler;
    void *handler_data;
};

/* O-68：请求计数包装器。所有传输绑定此入口，真实累加请求数/失败数，
 * 使 gateway_service_get_stats 返回非零统计。 */
static char *gw_counted_handler(void *request, void *user_data)
{
    gateway_service_t svc = (gateway_service_t)user_data;
    if (!svc || !svc->handler)
        return NULL;
    atomic_fetch_add(&svc->requests_total, 1);
    char *resp;
    resp = svc->handler(request, svc->handler_data);
    if (!resp || strstr(resp, "\"error\"") != NULL)
        atomic_fetch_add(&svc->requests_failed, 1);
    return resp;
}

/* The stdio gateway start is a blocking event loop (select loop); run it on a
 * dedicated thread so it does not block the startup of the other transports
 * (HTTP/WS/HTTP2). */
static void *gateway_stdio_thread_main(void *arg)
{
    gateway_t *gw = (gateway_t *)arg;
    if (gw) {
        gateway_start(gw);
    }
    return NULL;
}

/**
 * @brief bind 侧 fail-closed 收敛（0.1.15 WS-2 T-11a）
 *
 * 未配置 GATEWAY_API_KEY 时，非回环监听地址强制收敛为 127.0.0.1，
 * 与 WARN 日志同源（DoD：绑定地址与日志一致）。配置 GATEWAY_API_KEY
 * 后用户显式声明的监听面原样生效（由请求侧门禁强制凭证）。
 *
 * @param transport 传输名（仅用于日志）
 * @param host 配置内的监听地址缓冲（可被收敛改写）
 */
static void gw_guard_bind(const char *transport, char *host)
{
    if (gw_auth_key_configured())
        return; /* 有凭证：显式监听面原样生效 */
    if (gw_auth_addr_is_loopback(host))
        return; /* 已是回环 */
    if (!host[0]) {
        /* 空 host 在多数监听实现中等价于通配（0.0.0.0/::），不能当作
         * “未配置”放过，必须一并收敛。 */
        AIRY_LOG_WARN("gateway auth: GATEWAY_API_KEY not set; %s empty bind host treated as "
                      "wildcard, constrained to 127.0.0.1 (loopback-only)",
                      transport);
    } else {
        AIRY_LOG_WARN("gateway auth: GATEWAY_API_KEY not set; %s bind host '%s' constrained "
                      "to 127.0.0.1 (loopback-only)",
                      transport, host);
    }
    AIRY_STRNCPY_TERM(host, "127.0.0.1", GATEWAY_HOST_MAX);
}

void gateway_service_get_default_config(gateway_service_config_t *config)
{
    if (!config)
        return;
    AIRY_MEMSET(config, 0, sizeof(*config));

    config->name = "agentrt-gateway";
    config->version = AIRYRT_VERSION;

    config->http.type = GATEWAY_DAEMON_TYPE_HTTP;
    AIRY_STRNCPY_TERM(config->http.host, "0.0.0.0", GATEWAY_HOST_MAX);
    config->http.port = AIRY_PORT_GATEWAY_HTTP;
    config->http.enabled = true;
    config->http.max_request_size = 1048576;
    config->http.timeout_ms = 30000;

    config->ws.type = GATEWAY_DAEMON_TYPE_WS;
    AIRY_STRNCPY_TERM(config->ws.host, "0.0.0.0", GATEWAY_HOST_MAX);
    config->ws.port = AIRY_PORT_GATEWAY_WS;
    config->ws.enabled = true;
    config->ws.max_request_size = 1048576;
    config->ws.timeout_ms = 30000;

    config->stdio.type = GATEWAY_DAEMON_TYPE_STDIO;
    /* stdio transport is off by default: it starts only when -s is passed
     * explicitly (or enabled in the config file). If enabled by default, in
     * gateway_d's -h/-p TCP mode stdin is usually redirected (/dev/null or a
     * closed pipe), select stays readable and the stdio thread busy-loops at
     * 100% CPU. */
    config->stdio.enabled = false;
    config->stdio.max_request_size = 1048576;
    config->stdio.timeout_ms = 30000;

    config->enable_metrics = true;
    config->enable_tracing = false;
    config->shutdown_timeout_ms = 5000;
}

airy_err_t gateway_service_load_config(gateway_service_config_t *config, const char *config_path)
{
    if (!config)
        return AIRY_EINVAL;
    gateway_service_get_default_config(config);
    if (!config_path || config_path[0] == '\0')
        return AIRY_SUCCESS;

    FILE *f = fopen(config_path, "r");
    if (!f) {
        /* O-72：显式指定的配置文件打不开属于配置错误，不得伪装成功。 */
        AIRY_LOG_ERROR("gateway config open failed: %s", config_path);
        return AIRY_EIO;
    }

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        char *cr = strchr(line, '\r');
        if (cr)
            *cr = '\0';

        if (line[0] == '#' || line[0] == '\0')
            continue;

        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;

        if (strcmp(key, "http.port") == 0) {
            config->http.port = (uint16_t)strtol(val, NULL, 10);
        } else if (strcmp(key, "http.host") == 0) {
            AIRY_STRNCPY_TERM(config->http.host, val, GATEWAY_HOST_MAX);
        } else if (strcmp(key, "http.enabled") == 0) {
            config->http.enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
        } else if (strcmp(key, "http.max_request_size") == 0) {
            config->http.max_request_size = (size_t)atol(val);
        } else if (strcmp(key, "http.timeout_ms") == 0) {
            config->http.timeout_ms = (uint32_t)strtol(val, NULL, 10);
        } else if (strcmp(key, "ws.host") == 0) {
            AIRY_STRNCPY_TERM(config->ws.host, val, GATEWAY_HOST_MAX);
        } else if (strcmp(key, "ws.port") == 0) {
            config->ws.port = (uint16_t)strtol(val, NULL, 10);
        } else if (strcmp(key, "ws.enabled") == 0) {
            config->ws.enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
        } else if (strcmp(key, "ws.max_request_size") == 0) {
            config->ws.max_request_size = (size_t)atol(val);
        } else if (strcmp(key, "ws.timeout_ms") == 0) {
            config->ws.timeout_ms = (uint32_t)strtol(val, NULL, 10);
        } else if (strcmp(key, "stdio.max_request_size") == 0) {
            config->stdio.max_request_size = (size_t)atol(val);
        } else if (strcmp(key, "stdio.timeout_ms") == 0) {
            config->stdio.timeout_ms = (uint32_t)strtol(val, NULL, 10);
        } else if (strcmp(key, "enable_metrics") == 0) {
            config->enable_metrics = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
        } else if (strcmp(key, "enable_tracing") == 0) {
            config->enable_tracing = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
        } else if (strcmp(key, "shutdown_timeout_ms") == 0) {
            config->shutdown_timeout_ms = (uint32_t)strtol(val, NULL, 10);
        }
    }

    fclose(f);
    return AIRY_SUCCESS;
}

airy_err_t gateway_service_create(gateway_service_t *service,
                                  const gateway_service_config_t *config)
{
    if (!service)
        return AIRY_EINVAL;
    gateway_service_t svc = (gateway_service_t)AIRY_CALLOC(1, sizeof(struct gateway_service_s));
    if (!svc) {
        AIRY_LOG_ERROR("service allocation failed, size=%zu", sizeof(struct gateway_service_s));
        return AIRY_ENOMEM;
    }
    if (config) {
        AIRY_MEMCPY(&svc->config, config, sizeof(gateway_service_config_t));
    } else {
        gateway_service_get_default_config(&svc->config);
    }
    svc->state = GW_STATE_CREATED;
    atomic_init(&svc->requests_total, 0);
    atomic_init(&svc->requests_failed, 0);
    *service = svc;
    return AIRY_SUCCESS;
}

void gateway_service_destroy(gateway_service_t service)
{
    if (!service)
        return;
    if (service->state == GW_STATE_RUNNING) {
        gateway_service_stop(service, true);
    }
#ifdef GATEWAY_HAS_HTTP
    if (service->http_gateway) {
        gateway_destroy(service->http_gateway);
    }
#endif
#ifdef GATEWAY_HAS_WS
    if (service->ws_gateway) {
        gateway_destroy(service->ws_gateway);
    }
#endif
    if (service->stdio_gateway) {
        gateway_destroy(service->stdio_gateway);
    }
#ifdef GATEWAY_HAS_HTTP2
    if (service->http2_gateway) {
        gateway_destroy(service->http2_gateway);
    }
#endif
    AIRY_FREE(service);
}

airy_err_t gateway_service_init(gateway_service_t service)
{
    if (!service)
        return AIRY_EINVAL;
    if (service->state != GW_STATE_CREATED)
        return AIRY_EPERM;
    service->state = GW_STATE_INITIALIZED;
    return AIRY_SUCCESS;
}

#ifdef GATEWAY_HAS_HTTP
/* HTTP/1.1 是 MCP/LLM-API 协议主端口：启动失败必须显性 fail（干净主机实测
 * daemon 假活的教训）——返回错误让上层退出，交给服务管理器重启；与 WS/H2
 * （可选传输，仅记日志）语义不同。 */
static airy_err_t gw_start_http(gateway_service_t svc)
{
    if (!svc->config.http.enabled)
        return AIRY_SUCCESS;
    svc->http_gateway = http_gateway_create(svc->config.http.host, svc->config.http.port);
    if (!svc->http_gateway) {
        AIRY_LOG_ERROR("http_gateway_create failed: host=%s, port=%d", svc->config.http.host,
                       svc->config.http.port);
        return AIRY_ENOMEM;
    }
    /* O-72：把配置里的传输参数传递到真实后端。 */
    http_gateway_t *hg = (http_gateway_t *)svc->http_gateway->impl;
    if (hg) {
        if (svc->config.http.max_request_size > 0)
            hg->max_request_size = svc->config.http.max_request_size;
        if (svc->config.http.timeout_ms > 0) {
            uint32_t secs = (svc->config.http.timeout_ms + 999u) / 1000u;
            if (secs > 0)
                hg->connection_timeout = secs;
        }
    }
    if (svc->handler)
        gw_handler_bind(&svc->http_gateway->handler_slot, gw_counted_handler, svc);
    if (gateway_start(svc->http_gateway) != AIRY_SUCCESS) {
        AIRY_LOG_ERROR("HTTP gateway start failed on %s:%d", svc->config.http.host,
                       svc->config.http.port);
        gateway_destroy(svc->http_gateway);
        svc->http_gateway = NULL;
        return AIRY_EBUSY;
    }
    AIRY_LOG_INFO("HTTP gateway started on %s:%d", svc->config.http.host, svc->config.http.port);
    return AIRY_SUCCESS;
}
#endif

#ifdef GATEWAY_HAS_WS
static void gw_start_ws(gateway_service_t svc)
{
    if (!svc->config.ws.enabled) {
        AIRY_LOG_INFO("WS gateway disabled by config");
        return;
    }
    const char *off = getenv("AIRY_GATEWAY_DISABLE_WS");
    if (off && strcmp(off, "1") == 0)
        return;
    svc->ws_gateway = ws_gateway_create(svc->config.ws.host, svc->config.ws.port);
    if (!svc->ws_gateway) {
        AIRY_LOG_ERROR("ws_gateway_create failed: host=%s, port=%d", svc->config.ws.host,
                       svc->config.ws.port);
        return;
    }
    /* O-72：把配置里的 ws.max_request_size 传递到真实后端。 */
    ws_gateway_t *wg = (ws_gateway_t *)svc->ws_gateway->impl;
    if (wg && svc->config.ws.max_request_size > 0)
        wg->max_request_size = svc->config.ws.max_request_size;
    if (svc->handler)
        gw_handler_bind(&svc->ws_gateway->handler_slot, gw_counted_handler, svc);
    if (gateway_start(svc->ws_gateway) == AIRY_SUCCESS)
        AIRY_LOG_INFO("WS gateway started on %s:%d", svc->config.ws.host, svc->config.ws.port);
    else
        AIRY_LOG_ERROR("WS gateway start failed on %s:%d", svc->config.ws.host,
                       svc->config.ws.port);
}
#endif

static void gw_start_stdio(gateway_service_t svc)
{
    if (!svc->config.stdio.enabled)
        return;
    svc->stdio_gateway = stdio_gateway_create();
    if (!svc->stdio_gateway) {
        AIRY_LOG_ERROR("stdio_gateway_create failed");
        return;
    }
    if (svc->handler)
        gw_handler_bind(&svc->stdio_gateway->handler_slot, gw_counted_handler, svc);
    if (airy_thread_create(&svc->stdio_thread, gateway_stdio_thread_main, svc->stdio_gateway) !=
        0) {
        AIRY_LOG_ERROR("stdio gateway thread create failed");
        gateway_destroy(svc->stdio_gateway);
        svc->stdio_gateway = NULL;
        return;
    }
    svc->stdio_thread_started = 1;
    AIRY_LOG_INFO("Stdio gateway started");
}

#ifdef GATEWAY_HAS_HTTP2
static void gw_start_http2(gateway_service_t svc)
{
    if (!svc->config.http.enabled)
        return;
    /* HTTP/2 专用监听口：SSoT 固化 AIRY_PORT_GATEWAY_HTTP2，环境变量
     * AIRY_GATEWAY_HTTP2_PORT 可显式覆盖。与 HTTP/1.1 网关分端口绑定，
     * 避免同口冲突（弃 http.port+2 隐式推导：HTTP 口可经 -p / 配置改写，
     * 推导值会漂出私有带，破坏坐标唯一性）。 */
    const char *env = getenv("AIRY_GATEWAY_HTTP2_PORT");
    uint16_t port = (env && *env) ? (uint16_t)atoi(env) : (uint16_t)AIRY_PORT_GATEWAY_HTTP2;
    svc->http2_gateway = http2_gateway_create(svc->config.http.host, port);
    if (!svc->http2_gateway) {
        AIRY_LOG_ERROR("http2_gateway_create failed: host=%s, port=%d", svc->config.http.host,
                       port);
        return;
    }
    if (svc->handler)
        gw_handler_bind(&svc->http2_gateway->handler_slot, gw_counted_handler, svc);
    if (gateway_start(svc->http2_gateway) == AIRY_SUCCESS)
        AIRY_LOG_INFO("HTTP/2 gateway started on %s:%d", svc->config.http.host, port);
    else
        AIRY_LOG_ERROR("HTTP/2 gateway start failed on %s:%d", svc->config.http.host, port);
}
#endif

/* O-71：判断是否真的有传输后端在运行，以及配置是否请求了传输。 */
static bool gw_backend_live(gateway_service_t svc)
{
    if (svc->stdio_gateway)
        return true;
#ifdef GATEWAY_HAS_HTTP
    if (svc->http_gateway)
        return true;
#endif
#ifdef GATEWAY_HAS_WS
    if (svc->ws_gateway)
        return true;
#endif
#ifdef GATEWAY_HAS_HTTP2
    if (svc->http2_gateway)
        return true;
#endif
    return false;
}

static bool gw_transport_req(const gateway_service_config_t *cfg)
{
    return cfg->http.enabled || cfg->ws.enabled || cfg->stdio.enabled;
}

airy_err_t gateway_service_start(gateway_service_t service)
{
    if (!service)
        return AIRY_EINVAL;
    if (service->state == GW_STATE_RUNNING)
        return AIRY_SUCCESS;
    if (service->state != GW_STATE_INITIALIZED && service->state != GW_STATE_STOPPED) {
        AIRY_LOG_ERROR("service start rejected: invalid state=%d", service->state);
        return AIRY_EPERM;
    }
    service->state = GW_STATE_RUNNING;

    /* WS-2 T-11a bind 侧 fail-closed：无凭证时非回环监听面强制收敛
     * （HTTP/WS 共用 http.host 的 HTTP/2 随 http 收敛自动覆盖） */
    gw_guard_bind("http", service->config.http.host);
    gw_guard_bind("ws", service->config.ws.host);

#ifdef GATEWAY_HAS_HTTP
    airy_err_t rc = gw_start_http(service);
    if (rc != AIRY_SUCCESS) {
        service->state = GW_STATE_STOPPED;
        return rc;
    }
#endif
#ifdef GATEWAY_HAS_WS
    gw_start_ws(service);
#endif
    gw_start_stdio(service);
#ifdef GATEWAY_HAS_HTTP2
    gw_start_http2(service);
#endif
    /* O-71：没有任何传输后端时不得伪装 RUNNING。配置请求了传输却起不来
     * （例如本构建未编译 HTTP/WS 分支）→ 失败返回；纯“无传输”配置保持
     * 既有可运行语义（供库模式/生命周期测试使用）。 */
    if (!gw_backend_live(service)) {
        if (gw_transport_req(&service->config)) {
            AIRY_LOG_ERROR("gateway start: no HTTP/WS/stdio backend available");
            service->state = GW_STATE_STOPPED;
            return AIRY_ENOTSUP;
        }
        AIRY_LOG_WARN("gateway start: no transport backend active");
    }
    return AIRY_SUCCESS;
}

airy_err_t gateway_service_set_handler(gateway_service_t service, gateway_service_handler_t handler,
                                       void *user_data)
{
    if (!service)
        return AIRY_EINVAL;
    if (service->state == GW_STATE_RUNNING) {
        AIRY_LOG_ERROR("gateway_service_set_handler rejected: service running");
        return AIRY_EPERM;
    }
    service->handler = handler;
    service->handler_data = user_data;
    return AIRY_SUCCESS;
}

airy_err_t gateway_service_stop(gateway_service_t service, bool force)
{
    if (!service)
        return AIRY_EINVAL;
    if (service->state != GW_STATE_RUNNING)
        return AIRY_SUCCESS;
    AIRY_LOG_INFO("gateway_service_stop: begin (http/ws/stdio/http2 teardown)");
#ifdef GATEWAY_HAS_HTTP
    if (service->http_gateway) {
        gateway_destroy(service->http_gateway);
        service->http_gateway = NULL;
        AIRY_LOG_INFO("gateway_service_stop: HTTP gateway destroyed");
    }
#endif
#ifdef GATEWAY_HAS_WS
    if (service->ws_gateway) {
        gateway_destroy(service->ws_gateway);
        service->ws_gateway = NULL;
        AIRY_LOG_INFO("gateway_service_stop: WS gateway destroyed");
    }
#endif
    if (service->stdio_gateway) {
        gateway_destroy(service->stdio_gateway);
        service->stdio_gateway = NULL;
        if (service->stdio_thread_started) {
            airy_thread_join(service->stdio_thread, NULL);
            service->stdio_thread_started = 0;
        }
        AIRY_LOG_INFO("gateway_service_stop: Stdio gateway destroyed");
    }
#ifdef GATEWAY_HAS_HTTP2
    if (service->http2_gateway) {
        gateway_destroy(service->http2_gateway);
        service->http2_gateway = NULL;
        AIRY_LOG_INFO("gateway_service_stop: HTTP/2 gateway destroyed");
    }
#endif
    service->state = GW_STATE_STOPPED;
    AIRY_LOG_INFO("gateway_service_stop: complete");
    return AIRY_SUCCESS;
}

airy_svc_state_t gateway_service_get_state(gateway_service_t service)
{
    if (!service)
        return AIRY_SVC_STATE_NONE;
    switch (service->state) {
    case GW_STATE_CREATED:
        return AIRY_SVC_STATE_CREATED;
    case GW_STATE_INITIALIZED:
        return AIRY_SVC_STATE_READY;
    case GW_STATE_RUNNING:
        return AIRY_SVC_STATE_RUNNING;
    case GW_STATE_STOPPED:
        return AIRY_SVC_STATE_STOPPED;
    default:
        return AIRY_SVC_STATE_ERROR;
    }
}

bool gateway_service_is_running(gateway_service_t service)
{
    if (!service)
        return false;
    return service->state == GW_STATE_RUNNING;
}

const gateway_service_config_t *gateway_get_config(gateway_service_t service)
{
    if (!service)
        return NULL;
    return &service->config;
}

airy_err_t gateway_service_get_stats(gateway_service_t service, airy_svc_stats_t *stats)
{
    if (!service || !stats)
        return AIRY_EINVAL;
    AIRY_MEMSET(stats, 0, sizeof(*stats));
    uint64_t total = atomic_load(&service->requests_total);
    uint64_t failed = atomic_load(&service->requests_failed);
    stats->request_count = total;
    stats->error_count = failed;
    stats->success_count = total > failed ? total - failed : 0;
    return AIRY_SUCCESS;
}

airy_err_t gateway_service_healthcheck(gateway_service_t service)
{
    if (!service)
        return AIRY_EINVAL;
    if (service->state != GW_STATE_RUNNING)
        return AIRY_EALREADY;
#ifdef AIRY_HAS_PROTOCOLS
    {
        /* O-50：协议健康检查真实调用 adapter->is_connected；有降级条目即上报 EIO。 */
        protocol_registry_t *registry = proto_registry_get();
        size_t degraded = 0;

        if (registry &&
            proto_registry_health_check(registry, NULL, &degraded) == 0 && degraded > 0) {
            AIRY_LOG_WARN("gateway healthcheck: %zu protocol(s) degraded", degraded);
            return AIRY_EIO;
        }
    }
#endif
    return AIRY_SUCCESS;
}
