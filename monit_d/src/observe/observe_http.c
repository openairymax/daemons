// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file observe_http.c
 * @brief monit_d 观测面 HTTP 端点：/metrics、/health、/ready、/status、/traces。
 */

#include "airy_memory.h"
#include "daemon_platform_ext.h"
#include "observe_http.h"
#include "observe_rpc.h"
#include "platform.h"
#include "svc_logger.h"

#include <stdio.h>
#include <string.h>

static airy_sock_t g_http_fd = AIRY_INVALID_SOCKET;
static airy_thread_t g_http_thread;
static atomic_int g_http_running;
static int g_http_started;

static int obs_is_get(const char *path, size_t len, const char *want)
{
    return len == strlen(want) && memcmp(path, want, len) == 0;
}

static void obs_send_json(airy_sock_t client, int status_code, const char *reason,
                          const char *body, size_t body_len)
{
    char header[256];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        status_code, reason, body_len);
    if (hlen > 0)
        airy_sock_send_all(client, header, (size_t)hlen);
    airy_sock_send_all(client, body, body_len);
}

static int obs_http_read(airy_sock_t client, char *buf, size_t cap)
{
    size_t n = 0;
    airy_sock_rcv_tmo(client, 2000);
    while (n < cap - 1) {
        ssize_t got = airy_sock_recv_block(client, buf + n, cap - 1 - n);
        if (got <= 0)
            break;
        n += (size_t)got;
        buf[n] = '\0';
        if (strstr(buf, "\r\n\r\n"))
            break;
    }
    return (int)n;
}

static int obs_http_path(const char *buf, const char *want, const char *alt)
{
    const char *p = (strncmp(buf, "GET ", 4) == 0) ? buf + 4 : "";
    size_t len = strcspn(p, " ?\r\n");
    return obs_is_get(p, len, want) || (alt && obs_is_get(p, len, alt));
}

static void obs_http_ready(airy_sock_t client)
{
    int ready = obs_rpc_ready();
    char body[128];
    int blen = snprintf(body, sizeof(body), "{\"status\":\"%s\"}",
                        ready ? "ready" : "not_ready");
    if (!ready)
        obs_rpc_err();
    obs_send_json(client, ready ? 200 : 503,
                  ready ? "OK" : "Service Unavailable", body, (size_t)blen);
}

static void obs_http_health(airy_sock_t client)
{
    char msg[128];
    int healthy = obs_rpc_health(msg, sizeof(msg));
    obs_sync_self();
    char body[384];
    int blen = snprintf(body, sizeof(body),
                        "{\"status\":\"%s\",\"healthy\":%s,\"service\":\"monit_d\","
                        "\"message\":\"%s\",\"uptime_sec\":%llu,\"metrics_count\":%zu}",
                        healthy ? "ok" : "unhealthy", healthy ? "true" : "false", msg,
                        (unsigned long long)obs_rpc_uptime(), obs_rpc_metric_count());
    if (!healthy)
        obs_rpc_err();
    obs_send_json(client, healthy ? 200 : 503,
                  healthy ? "OK" : "Service Unavailable", body, (size_t)blen);
}

static void obs_http_status(airy_sock_t client, const char *req)
{
    char body[OBS_HTTP_BUF];
    int blen = obs_http_path(req, "/traces", NULL)
                   ? obs_rpc_traces(body, sizeof(body))
                   : obs_rpc_status(body, sizeof(body));
    if (blen > 0) {
        obs_send_json(client, 200, "OK", body, (size_t)blen);
    } else {
        obs_rpc_err();
        obs_send_json(client, 500, "Internal Server Error",
                      "{\"error\":\"observe\"}",
                      sizeof("{\"error\":\"observe\"}") - 1);
    }
}

static void obs_http_reply(airy_sock_t client, const char *req, int n)
{
    obs_rpc_record("airy_observe_http_requests_total",
                   (double)obs_http_tick(), NULL, OBS_GAUGE);

    char *response = NULL;
    size_t response_len = 0;
    if (obs_rpc_handle_http(req, (size_t)n, &response, &response_len) == 0) {
        airy_sock_send_all(client, response, response_len);
        AIRY_FREE(response);
    } else if (obs_http_path(req, "/ready", "/readyz")) {
        obs_http_ready(client);
    } else if (obs_http_path(req, "/health", "/healthz")) {
        obs_http_health(client);
    } else if (obs_http_path(req, "/status", "/traces")) {
        obs_http_status(client, req);
    } else {
        obs_rpc_err();
        static const char not_found[] = "HTTP/1.1 404 Not Found\r\n"
                                        "Content-Type: text/plain\r\n"
                                        "Content-Length: 9\r\n"
                                        "Connection: close\r\n"
                                        "\r\n"
                                        "Not Found";
        airy_sock_send_all(client, not_found, sizeof(not_found) - 1);
    }
}

static int obs_http_serve(airy_sock_t client)
{
    char buffer[OBS_HTTP_BUF];
    int n = obs_http_read(client, buffer, sizeof(buffer));
    if (n <= 0) {
        airy_sock_close(client);
        return -1;
    }
    obs_http_reply(client, buffer, n);
    airy_sock_close(client);
    return 0;
}

static void *obs_http_loop(void *arg)
{
    (void)arg;
    while (atomic_load_explicit(&g_http_running, memory_order_relaxed)) {
        airy_sock_t client = airy_sock_accept(g_http_fd, 1000);
        if (client != AIRY_INVALID_SOCKET)
            obs_http_serve(client);
    }
    return NULL;
}

int obs_http_start(void)
{
    g_http_fd = airy_sock_create_tcp_server("0.0.0.0", OBS_HTTP_PORT);
    if (g_http_fd < 0) {
        SVC_LOG_WARN("observe_http: endpoint :%d unavailable", OBS_HTTP_PORT);
        g_http_fd = AIRY_INVALID_SOCKET;
        return -1;
    }
    atomic_store_explicit(&g_http_running, 1, memory_order_relaxed);
    if (airy_thread_create(&g_http_thread, obs_http_loop, NULL) != 0) {
        SVC_LOG_WARN("observe_http: failed to start thread");
        atomic_store_explicit(&g_http_running, 0, memory_order_relaxed);
        airy_sock_close(g_http_fd);
        g_http_fd = AIRY_INVALID_SOCKET;
        return -1;
    }
    g_http_started = 1;
    SVC_LOG_INFO("observe_http: metrics endpoint on :%d/metrics", OBS_HTTP_PORT);
    return 0;
}

void obs_http_stop(void)
{
    atomic_store_explicit(&g_http_running, 0, memory_order_release);
    if (g_http_started) {
        airy_thread_join(g_http_thread, NULL);
        g_http_started = 0;
    }
    if (g_http_fd != AIRY_INVALID_SOCKET) {
        airy_sock_close(g_http_fd);
        g_http_fd = AIRY_INVALID_SOCKET;
    }
}
