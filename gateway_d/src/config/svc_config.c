// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file svc_config.c
 * @brief Gateway 服务配置域：默认配置与 key=value/YAML 配置文件加载。
 *
 * 自 svc.c 拆出（G24 单文件体量）。此处只承载配置策略面：默认值基线与
 * 配置文件键值解析；生命周期、传输装配与 RPC 分发仍在 svc.c。
 */

#include "airy_memory.h"
#include "gateway_config.h"
#include "airy_defaults.h"
#include "airyrt_version.h"
#include "gw_cfg_table.h"

#include <ctype.h>
#include <errno.h>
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

static const gw_cfg_row_t GW_CFG_TABLE[] = {
    {GW_CFG_HTTP_HOST, 'h', "gateway.bind_address", "http.host", "0.0.0.0", 1},
    {GW_CFG_HTTP_PORT, 'p', "gateway.port", "http.port", "AIRY_PORT_GATEWAY_HTTP", 1},
    {GW_CFG_HTTP_ON, 0, "gateway.protocols.http.enabled", "http.enabled", "true", 1},
    {GW_CFG_HTTP_MAX, 0, "gateway.protocols.http.max_request_size_mb",
     "http.max_request_size", "1048576", 1048576},
    {GW_CFG_HTTP_MS, 0, "gateway.protocols.http.read_timeout_ms", "http.timeout_ms", "30000", 1},
    {GW_CFG_WS_HOST, 0, "gateway.protocols.websocket.host", "ws.host", "0.0.0.0", 1},
    {GW_CFG_WS_PORT, 'w', "gateway.protocols.websocket.port", "ws.port",
     "AIRY_PORT_GATEWAY_WS", 1},
    {GW_CFG_WS_ON, 0, "gateway.protocols.websocket.enabled", "ws.enabled", "true", 1},
    {GW_CFG_WS_MAX, 0, "gateway.protocols.websocket.max_message_size_mb",
     "ws.max_request_size", "1048576", 1048576},
    {GW_CFG_WS_MS, 0, "gateway.protocols.websocket.timeout_ms", "ws.timeout_ms", "30000", 1},
    {GW_CFG_STDIO_ON, 's', "gateway.protocols.stdio.enabled", "stdio.enabled", "false", 1},
    {GW_CFG_STDIO_MAX, 0, "gateway.protocols.stdio.max_request_size",
     "stdio.max_request_size", "1048576", 1},
    {GW_CFG_STDIO_MS, 0, "gateway.protocols.stdio.timeout_ms", "stdio.timeout_ms", "30000", 1},
    {GW_CFG_METRICS, 'v', "gateway.observability.metrics.enabled", "enable_metrics", "true", 1},
    {GW_CFG_TRACING, 0, "gateway.observability.tracing.enabled", "enable_tracing", "false", 1},
    {GW_CFG_SHUTDOWN, 0, "gateway.shutdown_timeout_ms", "shutdown_timeout_ms", "5000", 1},
};

const gw_cfg_row_t *gw_cfg_by_arg(char arg)
{
    for (size_t i = 0; arg && i < sizeof(GW_CFG_TABLE) / sizeof(GW_CFG_TABLE[0]); i++) {
        if (GW_CFG_TABLE[i].arg == arg)
            return &GW_CFG_TABLE[i];
    }
    return NULL;
}

static const gw_cfg_row_t *gw_cfg_find(const char *key, bool yaml)
{
    if (!key)
        return NULL;
    for (size_t i = 0; i < sizeof(GW_CFG_TABLE) / sizeof(GW_CFG_TABLE[0]); i++) {
        if (strcmp(yaml ? GW_CFG_TABLE[i].yaml : GW_CFG_TABLE[i].kv, key) == 0)
            return &GW_CFG_TABLE[i];
    }
    return NULL;
}

const gw_cfg_row_t *gw_cfg_by_yaml(const char *key) { return gw_cfg_find(key, true); }
const gw_cfg_row_t *gw_cfg_by_kv(const char *key) { return gw_cfg_find(key, false); }

static bool gw_cfg_num(const char *val, uint32_t scale, size_t *out)
{
    char *end = NULL;
    unsigned long long n = 0;
    if (!val || val[0] < '0' || val[0] > '9')
        return false;
    errno = 0;
    n = strtoull(val, &end, 10);
    if (errno || !end || *end || n > (uint64_t)(size_t)-1 / scale)
        return false;
    *out = (size_t)(n * scale);
    return true;
}

static bool gw_cfg_bool(const char *val, bool *out)
{
    if (!val)
        return false;
    if (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "yes") == 0 ||
        strcmp(val, "on") == 0) {
        *out = true;
        return true;
    }
    if (strcmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcmp(val, "no") == 0 ||
        strcmp(val, "off") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool gw_cfg_port(gateway_service_config_t *cfg, gw_cfg_id_t id, size_t n)
{
    if (n == 0 || n > 65535)
        return false;
    if (id == GW_CFG_HTTP_PORT) {
        cfg->http.port = (uint16_t)n;
        cfg->http.enabled = true;
        return true;
    }
    if (id == GW_CFG_WS_PORT) {
        cfg->ws.port = (uint16_t)n;
        cfg->ws.enabled = true;
        return true;
    }
    return false;
}

static bool gw_cfg_size(gateway_service_config_t *cfg, gw_cfg_id_t id, size_t n)
{
    if (id == GW_CFG_HTTP_MAX)
        cfg->http.max_request_size = n;
    else if (id == GW_CFG_WS_MAX)
        cfg->ws.max_request_size = n;
    else if (id == GW_CFG_STDIO_MAX)
        cfg->stdio.max_request_size = n;
    else
        return false;
    return true;
}

static bool gw_cfg_ms(gateway_service_config_t *cfg, gw_cfg_id_t id, size_t n)
{
    if (n > UINT32_MAX)
        return false;
    if (id == GW_CFG_HTTP_MS)
        cfg->http.timeout_ms = (uint32_t)n;
    else if (id == GW_CFG_WS_MS)
        cfg->ws.timeout_ms = (uint32_t)n;
    else if (id == GW_CFG_STDIO_MS)
        cfg->stdio.timeout_ms = (uint32_t)n;
    else if (id == GW_CFG_SHUTDOWN)
        cfg->shutdown_timeout_ms = (uint32_t)n;
    else
        return false;
    return true;
}

static bool gw_cfg_on_set(gateway_service_config_t *cfg, gw_cfg_id_t id, const char *val)
{
    bool on = false;
    if (!gw_cfg_bool(val, &on))
        return false;
    if (id == GW_CFG_HTTP_ON)
        cfg->http.enabled = on;
    else if (id == GW_CFG_WS_ON)
        cfg->ws.enabled = on;
    else if (id == GW_CFG_STDIO_ON)
        cfg->stdio.enabled = on;
    else if (id == GW_CFG_METRICS)
        cfg->enable_metrics = on;
    else
        cfg->enable_tracing = on;
    return true;
}

bool gw_cfg_set(gateway_service_config_t *cfg, const gw_cfg_row_t *row, const char *val)
{
    size_t n = 0;
    if (!cfg || !row || !val || !val[0])
        return false;
    if (row->id == GW_CFG_HTTP_HOST) {
        AIRY_STRNCPY_TERM(cfg->http.host, val, sizeof(cfg->http.host));
        return true;
    }
    if (row->id == GW_CFG_WS_HOST) {
        AIRY_STRNCPY_TERM(cfg->ws.host, val, sizeof(cfg->ws.host));
        return true;
    }
    if (row->id == GW_CFG_HTTP_ON || row->id == GW_CFG_WS_ON || row->id == GW_CFG_STDIO_ON ||
        row->id == GW_CFG_METRICS || row->id == GW_CFG_TRACING)
        return gw_cfg_on_set(cfg, row->id, val);
    if (!gw_cfg_num(val, row->scale, &n))
        return false;
    return gw_cfg_port(cfg, row->id, n) || gw_cfg_size(cfg, row->id, n) ||
           gw_cfg_ms(cfg, row->id, n);
}

typedef struct {
    char key[64];
    int indent;
} gw_ytag_t;

static char *gw_trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

static void gw_strip_comment(char *s)
{
    char quote = '\0';
    for (char *p = s; *p; p++) {
        if (quote) {
            if (*p == quote)
                quote = '\0';
            continue;
        }
        if (*p == '"' || *p == '\'') {
            quote = *p;
            continue;
        }
        if (*p == '#' && (p == s || isspace((unsigned char)p[-1]))) {
            *p = '\0';
            return;
        }
    }
}

static void gw_env_eval(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    const char *p = in;
    while (*p && o + 1 < cap) {
        const char *s = strstr(p, "${");
        if (!s) {
            size_t n = strlen(p);
            if (n > cap - o - 1)
                n = cap - o - 1;
            AIRY_MEMCPY(out + o, p, n);
            o += n;
            break;
        }
        while (p < s && o + 1 < cap)
            out[o++] = *p++;
        const char *e = strchr(s + 2, '}');
        if (!e || e - (s + 2) >= 128)
            break;
        char expr[128];
        size_t elen = (size_t)(e - (s + 2));
        AIRY_MEMCPY(expr, s + 2, elen);
        expr[elen] = '\0';
        char *name = expr;
        char *def = NULL;
        char *sep = strstr(expr, ":-");
        if (sep) {
            *sep = '\0';
            def = sep + 2;
        }
        const char *val = getenv(name);
        if (!val || !val[0])
            val = def ? def : "";
        size_t vlen = strlen(val);
        if (vlen > cap - o - 1)
            vlen = cap - o - 1;
        AIRY_MEMCPY(out + o, val, vlen);
        o += vlen;
        p = e + 1;
    }
    out[o] = '\0';
}

static int gw_yaml_leaf(gateway_service_config_t *cfg, const char *path, char *val)
{
    const gw_cfg_row_t *row = gw_cfg_by_yaml(path);
    if (!row)
        return 0;
    char *v = val;
    size_t n = strlen(v);
    if (n >= 2 && ((v[0] == '"' && v[n - 1] == '"') || (v[0] == '\'' && v[n - 1] == '\''))) {
        v[n - 1] = '\0';
        v++;
    }
    char resolved[512];
    gw_env_eval(v, resolved, sizeof(resolved));
    if (!resolved[0] || !gw_cfg_set(cfg, row, resolved)) {
        AIRY_LOG_ERROR("gateway config invalid %s: %s", path, resolved);
        return -1;
    }
    return 0;
}

static int gw_path_push(char *path, size_t cap, size_t *off, const char *part)
{
    int w = snprintf(path + *off, cap - *off, "%s%s", *off ? "." : "", part);
    if (w < 0 || (size_t)w >= cap - *off)
        return -1;
    *off += (size_t)w;
    return 0;
}

static int gw_yaml_line(gateway_service_config_t *cfg, char *line, gw_ytag_t *stk, int *depth)
{
    char *p = line;
    int indent = 0;
    while (*p == ' ' || *p == '\t') {
        indent++;
        p++;
    }
    if (*p == '\0' || *p == '-')
        return 0;
    char *colon = strchr(p, ':');
    if (!colon)
        return 0;
    *colon = '\0';
    char *key = gw_trim(p);
    char *val = gw_trim(colon + 1);
    if (!key[0])
        return 0;
    while (*depth > 0 && stk[*depth - 1].indent >= indent)
        (*depth)--;
    if (!*val) {
        if (*depth < 16) {
            snprintf(stk[*depth].key, sizeof(stk[*depth].key), "%s", key);
            stk[*depth].indent = indent;
            (*depth)++;
        }
        return 0;
    }
    char path[512];
    size_t off = 0;
    path[0] = '\0';
    for (int i = 0; i < *depth; i++) {
        if (gw_path_push(path, sizeof(path), &off, stk[i].key) != 0)
            return 0;
    }
    if (gw_path_push(path, sizeof(path), &off, key) != 0)
        return 0;
    return gw_yaml_leaf(cfg, path, val);
}

static int gw_kv_line(gateway_service_config_t *cfg, char *key, char *eq)
{
    *eq = '\0';
    const gw_cfg_row_t *row = gw_cfg_by_kv(gw_trim(key));
    char *v = gw_trim(eq + 1);
    if (row && !gw_cfg_set(cfg, row, v)) {
        AIRY_LOG_ERROR("gateway config invalid %s: %s", key, v);
        return -1;
    }
    return 0;
}

static int gw_line_parse(gateway_service_config_t *cfg, char *line, gw_ytag_t *stk, int *depth)
{
    gw_strip_comment(line);
    char *p = line;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '\0')
        return 0;
    char *eq = strchr(p, '=');
    char *colon = strchr(p, ':');
    if (eq && (!colon || eq < colon) && *p != '-')
        return gw_kv_line(cfg, p, eq);
    return gw_yaml_line(cfg, line, stk, depth);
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
    gw_ytag_t stk[16];
    int depth = 0;
    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        char *cr = strchr(line, '\r');
        if (cr)
            *cr = '\0';
        if (gw_line_parse(config, line, stk, &depth) != 0) {
            fclose(f);
            return AIRY_EINVAL;
        }
    }

    fclose(f);
    return AIRY_SUCCESS;
}
