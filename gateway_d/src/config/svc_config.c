// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file svc_config.c
 * @brief Gateway 服务配置域：默认配置与 key=value 配置文件加载。
 *
 * 自 svc.c 拆出（G24 单文件体量）。此处只承载配置策略面：默认值基线与
 * 配置文件键值解析；生命周期、传输装配与 RPC 分发仍在 svc.c。
 */

#include "airy_memory.h"
#include "gateway_config.h"
#include "airy_defaults.h"
#include "airyrt_version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logging.h"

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

static bool gw_cfg_on(const char *v)
{
    return strcmp(v, "true") == 0 || strcmp(v, "1") == 0;
}

static void gw_cfg_http(gateway_service_config_t *cfg, const char *k, const char *v)
{
    if (strcmp(k, "http.port") == 0) {
        cfg->http.port = (uint16_t)strtol(v, NULL, 10);
    } else if (strcmp(k, "http.host") == 0) {
        AIRY_STRNCPY_TERM(cfg->http.host, v, GATEWAY_HOST_MAX);
    } else if (strcmp(k, "http.enabled") == 0) {
        cfg->http.enabled = gw_cfg_on(v);
    } else if (strcmp(k, "http.max_request_size") == 0) {
        cfg->http.max_request_size = (size_t)atol(v);
    } else if (strcmp(k, "http.timeout_ms") == 0) {
        cfg->http.timeout_ms = (uint32_t)strtol(v, NULL, 10);
    }
}

static void gw_cfg_ws(gateway_service_config_t *cfg, const char *k, const char *v)
{
    if (strcmp(k, "ws.host") == 0) {
        AIRY_STRNCPY_TERM(cfg->ws.host, v, GATEWAY_HOST_MAX);
    } else if (strcmp(k, "ws.port") == 0) {
        cfg->ws.port = (uint16_t)strtol(v, NULL, 10);
    } else if (strcmp(k, "ws.enabled") == 0) {
        cfg->ws.enabled = gw_cfg_on(v);
    } else if (strcmp(k, "ws.max_request_size") == 0) {
        cfg->ws.max_request_size = (size_t)atol(v);
    } else if (strcmp(k, "ws.timeout_ms") == 0) {
        cfg->ws.timeout_ms = (uint32_t)strtol(v, NULL, 10);
    }
}

static void gw_cfg_stdio(gateway_service_config_t *cfg, const char *k, const char *v)
{
    if (strcmp(k, "stdio.max_request_size") == 0) {
        cfg->stdio.max_request_size = (size_t)atol(v);
    } else if (strcmp(k, "stdio.timeout_ms") == 0) {
        cfg->stdio.timeout_ms = (uint32_t)strtol(v, NULL, 10);
    }
}

static void gw_cfg_misc(gateway_service_config_t *cfg, const char *k, const char *v)
{
    if (strcmp(k, "enable_metrics") == 0) {
        cfg->enable_metrics = gw_cfg_on(v);
    } else if (strcmp(k, "enable_tracing") == 0) {
        cfg->enable_tracing = gw_cfg_on(v);
    } else if (strcmp(k, "shutdown_timeout_ms") == 0) {
        cfg->shutdown_timeout_ms = (uint32_t)strtol(v, NULL, 10);
    }
}

static void gw_cfg_apply(gateway_service_config_t *cfg, const char *key, const char *val)
{
    gw_cfg_http(cfg, key, val);
    gw_cfg_ws(cfg, key, val);
    gw_cfg_stdio(cfg, key, val);
    gw_cfg_misc(cfg, key, val);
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
        gw_cfg_apply(config, line, eq + 1);
    }

    fclose(f);
    return AIRY_SUCCESS;
}
