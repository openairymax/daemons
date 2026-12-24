// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file plugin_rpc.c
 * @brief 插件执行域 RPC 服务（0.1.9 M4：plugin_d → tool_d 整编）。
 *
 * plugin_d（dlopen 插件执行域）并入 tool_d（工具注册表与执行域）：
 * plugin.load/unload/start/stop/execute/get_metadata/get_state/get_stats/
 * list/install/uninstall/health_check 方法在 tool.* 命名空间登记；
 * gateway 旧 plugin.* cap 改路由到 tool 命名空间（§5 旧 namespace 保留
 * 转发）。dlopen 引擎本体（plugin_service/discovery/permission）随迁
 * tool_d/src，生命周期由本模块承载。
 *
 * 插件扫描目录：$AIRY_HOME/ecosystem/plugins（绝对路径，随进程 CWD 漂移
 * 的历史根因已修复）；扫描结果权限校验（fail-closed）后加载。
 */

#include "airy_memory.h"
#include "daemon_main.h"
#include "error.h"
#include "jsonrpc_helpers.h"
#include "method_dispatcher.h"
#include "platform_paths.h"
#include "plugin_discovery.h"
#include "plugin_permission.h"
#include "plugin_service.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static plugin_discovery_result_t *g_discovered = NULL;
static size_t g_discovered_count = 0;

static void prpc_scan_load(void)
{
    if (plugin_discovery_scan(&g_discovered, &g_discovered_count) != 0) {
        SVC_LOG_WARN("plugin_rpc: discovery scan failed");
        return;
    }
    if (g_discovered_count == 0) {
        SVC_LOG_INFO("plugin_rpc: no plugins found");
        return;
    }
    SVC_LOG_INFO("plugin_rpc: found %zu plugin(s)", g_discovered_count);
    size_t loaded = 0;
    for (size_t i = 0; i < g_discovered_count; i++) {
        if (!g_discovered[i].valid) {
            SVC_LOG_WARN("plugin_rpc: '%s' invalid: %s", g_discovered[i].name,
                         g_discovered[i].error_reason);
            continue;
        }
        char denied[512] = {0};
        plugin_permission_result_t perm_result =
            plugin_permission_check((const char(*)[64])g_discovered[i].permissions,
                                    g_discovered[i].permission_count, g_discovered[i].name,
                                    denied, sizeof(denied));
        if (perm_result != PLUGIN_PERM_ALLOWED) {
            SVC_LOG_WARN("plugin_rpc: skipping '%s' — permission denied: %s",
                         g_discovered[i].name, denied);
            continue;
        }
        const char *out_name = NULL;
        if (plugin_service_load(g_discovered[i].library_path, NULL, &out_name) == 0) {
            plugin_service_start(g_discovered[i].name);
            loaded++;
            SVC_LOG_INFO("plugin_rpc: loaded and started '%s'", g_discovered[i].name);
        } else {
            SVC_LOG_ERROR("plugin_rpc: failed to load '%s' from '%s'",
                          g_discovered[i].name, g_discovered[i].library_path);
        }
    }
    SVC_LOG_INFO("plugin_rpc: loaded %zu/%zu plugin(s)", loaded, g_discovered_count);
}

int plugin_rpc_init(void)
{
    plugin_permission_config_t perm_cfg;
    AIRY_MEMSET(&perm_cfg, 0, sizeof(perm_cfg));
    perm_cfg.enable_strict_mode = true;
    perm_cfg.enable_audit_log = true;
    perm_cfg.agent_id = "tool_d";
    /* 权限策略是插件授权的唯一来源：显式环境变量优先，否则取安装路径下的
     * 标准文件；文件缺失即全部拒绝（fail-closed），由启动告警指明路径。 */
    const char *policy_env = getenv("AIRY_PLUGIN_POLICY");
    if (policy_env && policy_env[0] != '\0') {
        snprintf(perm_cfg.safety_policy_path, sizeof(perm_cfg.safety_policy_path),
                 "%s", policy_env);
    } else {
        snprintf(perm_cfg.safety_policy_path, sizeof(perm_cfg.safety_policy_path),
                 "%s/config/plugin-permissions.conf", airy_home_dir());
    }
    if (plugin_permission_init(&perm_cfg) != 0)
        SVC_LOG_WARN("plugin_rpc: permission module init failed");

    /* plugins_dir 缺省时由 discovery 内置默认解析
     * $AIRY_HOME/ecosystem/plugins（P1-5 同源逻辑）。 */
    plugin_discovery_config_t disc_cfg;
    AIRY_MEMSET(&disc_cfg, 0, sizeof(disc_cfg));
    disc_cfg.fail_on_invalid = false;
    if (plugin_discovery_init(&disc_cfg) != 0)
        SVC_LOG_ERROR("plugin_rpc: plugin discovery init failed");

    prpc_scan_load();
    return 0;
}

void plugin_rpc_fini(void)
{
    plugin_discovery_free_results(g_discovered, g_discovered_count);
    g_discovered = NULL;
    g_discovered_count = 0;
    plugin_discovery_destroy();
    plugin_permission_destroy();
}

/* Canonicalize a path across POSIX and Windows; fail rather than truncate so
 * the prefix confinement check only ever sees a fully resolved path. */
static int prpc_real(const char *path, char *out, size_t cap)
{
    if (!path || !path[0])
        return -1;
#if defined(_WIN32)
    return _fullpath(out, path, cap) ? 0 : -1;
#else
    char *real = realpath(path, NULL);
    if (!real)
        return -1;
    size_t len = strlen(real);
    if (len >= cap) {
        AIRY_FREE(real);
        return -1;
    }
    AIRY_MEMCPY(out, real, len + 1);
    AIRY_FREE(real);
    return 0;
#endif
}

static int prpc_is_sep(char c)
{
    return c == '/' || c == '\\';
}

/* RPC 路径只放行 $AIRY_HOME/ecosystem/plugins 内、已发现且通过策略授权的
 * 插件库，阻断任意路径 dlopen（本机客户端借此加载任意 .so 的 RCE 面）。 */
static int prpc_lib_ok(const char *path)
{
    char root[PLUGIN_DISCOVERY_MAX_PATH];
    char base[PLUGIN_DISCOVERY_MAX_PATH];
    char real[PLUGIN_DISCOVERY_MAX_PATH];
    if (prpc_real(path, real, sizeof(real)) != 0)
        return 0;
    snprintf(root, sizeof(root), "%s/ecosystem/plugins", airy_home_dir());
    if (prpc_real(root, base, sizeof(base)) != 0)
        return 0;
    size_t n = strlen(base);
    if (strncmp(real, base, n) != 0 || !prpc_is_sep(real[n]))
        return 0;
    for (size_t i = 0; i < g_discovered_count; i++) {
        char dreal[PLUGIN_DISCOVERY_MAX_PATH];
        if (!g_discovered[i].valid)
            continue;
        if (prpc_real(g_discovered[i].library_path, dreal, sizeof(dreal)) != 0 ||
            strcmp(dreal, real) != 0)
            continue;
        char denied[512] = {0};
        return plugin_permission_check((const char(*)[64])g_discovered[i].permissions,
                                       g_discovered[i].permission_count,
                                       g_discovered[i].name, denied,
                                       sizeof(denied)) == PLUGIN_PERM_ALLOWED;
    }
    return 0;
}

/* ── RPC 处理器（自 plugin_d main.c 移植，语义不变） ───────────────── */
static void prpc_load(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *library_path = cJSON_GetObjectItem(params, "library_path");
    cJSON *config_path = cJSON_GetObjectItem(params, "config_path");
    JSONRPC_REQUIRE(library_path && cJSON_IsString(library_path), client_fd,
                    "Missing library_path string", id);
    if (!prpc_lib_ok(library_path->valuestring)) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS,
                           "Plugin library not permitted", id);
        SVC_LOG_WARN("plugin.load rejected: %s", library_path->valuestring);
        return;
    }
    const char *out_name = NULL;
    int ret = plugin_service_load(library_path->valuestring,
                                  config_path && cJSON_IsString(config_path)
                                      ? config_path->valuestring
                                      : NULL,
                                  &out_name);
    if (ret != 0 || !out_name) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Plugin load failed", id);
        SVC_LOG_ERROR("plugin.load failed: library=%s error=%d", library_path->valuestring, ret);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "name", out_name);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    SVC_LOG_INFO("plugin.load OK: name=%s library=%s", out_name, library_path->valuestring);
}

static void prpc_unload(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *name = cJSON_GetObjectItem(params, "name");
    JSONRPC_REQUIRE(name && cJSON_IsString(name), client_fd, "Missing name string", id);
    int ret = plugin_service_unload(name->valuestring);
    if (ret != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Plugin unload failed", id);
        SVC_LOG_ERROR("plugin.unload failed: name=%s error=%d", name->valuestring, ret);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "unloaded", true);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void prpc_start(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *name = cJSON_GetObjectItem(params, "name");
    JSONRPC_REQUIRE(name && cJSON_IsString(name), client_fd, "Missing name string", id);
    int ret = plugin_service_start(name->valuestring);
    if (ret != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Plugin start failed", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "started", true);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void prpc_stop(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *name = cJSON_GetObjectItem(params, "name");
    JSONRPC_REQUIRE(name && cJSON_IsString(name), client_fd, "Missing name string", id);
    int ret = plugin_service_stop(name->valuestring);
    if (ret != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Plugin stop failed", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "stopped", true);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void prpc_exec(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *name = cJSON_GetObjectItem(params, "name");
    cJSON *input = cJSON_GetObjectItem(params, "input");
    JSONRPC_REQUIRE(name && cJSON_IsString(name) && input && cJSON_IsString(input), client_fd,
                    "Missing name/input strings", id);
    char *output = NULL;
    int ret = plugin_service_execute(name->valuestring, input->valuestring, &output);
    if (ret != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Plugin execute failed", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "output", output ? output : "");
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    AIRY_FREE(output);
}

static void prpc_meta(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *name = cJSON_GetObjectItem(params, "name");
    JSONRPC_REQUIRE(name && cJSON_IsString(name), client_fd, "Missing name string", id);
    plugin_metadata_t metadata;
    AIRY_MEMSET(&metadata, 0, sizeof(metadata));
    if (plugin_service_get_metadata(name->valuestring, &metadata) != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_NOT_FOUND, "Plugin not found", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "name", metadata.name);
    cJSON_AddStringToObject(result, "version", metadata.version);
    cJSON_AddStringToObject(result, "author", metadata.author);
    cJSON_AddStringToObject(result, "description", metadata.description);
    cJSON_AddNumberToObject(result, "type", (double)metadata.type);
    cJSON_AddNumberToObject(result, "api_version", (double)metadata.api_version);
    cJSON_AddNumberToObject(result, "min_airy_version", (double)metadata.min_airy_version);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void prpc_state(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *name = cJSON_GetObjectItem(params, "name");
    JSONRPC_REQUIRE(name && cJSON_IsString(name), client_fd, "Missing name string", id);
    cJSON *result = cJSON_CreateObject();
    cJSON_AddNumberToObject(result, "state", (double)plugin_service_get_state(name->valuestring));
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void prpc_stats(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *name = cJSON_GetObjectItem(params, "name");
    if (!name || !cJSON_IsString(name)) {
        size_t count = 0;
        uint64_t loads = 0, errors = 0;
        if (plugin_service_get_daemon_stats(&count, &loads, &errors) != 0) {
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Aggregate stats failed", id);
            return;
        }
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "daemon", "tool_d");
        cJSON_AddNumberToObject(result, "plugins", (double)count);
        cJSON_AddNumberToObject(result, "load_total", (double)loads);
        cJSON_AddNumberToObject(result, "error_total", (double)errors);
        JSONRPC_SEND_SUCCESS(client_fd, result, id);
        return;
    }
    plugin_stats_t stats;
    AIRY_MEMSET(&stats, 0, sizeof(stats));
    if (plugin_service_get_stats(name->valuestring, &stats) != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_NOT_FOUND, "Plugin not found", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddNumberToObject(result, "load_count", (double)stats.load_count);
    cJSON_AddNumberToObject(result, "error_count", (double)stats.error_count);
    cJSON_AddNumberToObject(result, "uptime_ns", (double)stats.uptime_ns);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void prpc_list(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *type_filter = cJSON_GetObjectItem(params, "type_filter");
    int filter = type_filter && cJSON_IsNumber(type_filter) ? type_filter->valueint : -1;
    char **names = NULL;
    size_t count = 0;
    if (plugin_service_list(&names, &count, filter) != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Plugin list failed", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < count; i++) {
        if (names[i])
            cJSON_AddItemToArray(arr, cJSON_CreateString(names[i]));
    }
    cJSON_AddItemToObject(result, "plugins", arr);
    cJSON_AddNumberToObject(result, "total", (double)count);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    if (names) {
        for (size_t i = 0; i < count; i++)
            AIRY_FREE(names[i]);
        AIRY_FREE(names);
    }
}

static void prpc_health(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    (void)params;
    bool healthy = true;
    size_t plugin_count = 0;
    char **names = NULL;
    if (plugin_service_list(&names, &plugin_count, -1) != 0)
        healthy = false;
    if (names) {
        for (size_t i = 0; i < plugin_count; i++)
            AIRY_FREE(names[i]);
        AIRY_FREE(names);
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "service", "tool_d");
    cJSON_AddBoolToObject(result, "healthy", healthy);
    cJSON_AddNumberToObject(result, "plugin_count", (double)plugin_count);
    cJSON_AddNumberToObject(result, "timestamp", (double)(uint64_t)time(NULL) * 1000);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

int plugin_rpc_reg(void *disp)
{
    method_dispatcher_t *d = (method_dispatcher_t *)disp;
    /* plugin_* 前缀登记：与 tool.execute/list 等既有方法名区分，避免
     * 覆盖 tool 语义（tool.execute=工具执行，plugin_execute=插件执行）。
     * L2 协议标准方法 + 别名（plugin.install / uninstall / health_check）。 */
    static const method_desc_t methods[] = {
        {"plugin_load", prpc_load},
        {"plugin_unload", prpc_unload},
        {"plugin_start", prpc_start},
        {"plugin_stop", prpc_stop},
        {"plugin_execute", prpc_exec},
        {"plugin_get_metadata", prpc_meta},
        {"plugin_get_state", prpc_state},
        {"plugin_get_stats", prpc_stats},
        {"plugin_list", prpc_list},
        {"plugin_install", prpc_load},
        {"plugin_uninstall", prpc_unload},
        {"plugin_health_check", prpc_health},
    };
    int rc = disp_register_all(d, methods, sizeof(methods) / sizeof(methods[0]));
    if (rc == 0)
        SVC_LOG_INFO("plugin_rpc: registered %zu plugin.* methods on tool_d dispatcher",
                     sizeof(methods) / sizeof(methods[0]));
    return rc;
}
