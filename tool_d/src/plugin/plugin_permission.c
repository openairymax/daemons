// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file plugin_permission.c
 * @brief P2.2.4: plugin permission checks - manifest permissions to
 *        Cupolas guard-type mapping.
 *
 * Maps permissions declared in a plugin manifest to the guard types of the
 * Cupolas security dome. Permissions are validated automatically at plugin
 * load; plugins that do not match the security policy are refused.
 */

#include "plugin_permission.h"
#include "safety_guard.h"
#include "safe_string_utils.h"

#include "logger.h"
#include "airy_memory.h"
#include "string_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 权限元数据单表（SSoT）：声明名、Cupolas guard 映射与人类可读描述
 * 三份平行数据合一，新增权限只改一处。 */
static const struct {
    const char *name;
    safety_guard_type_t guard;
    const char *desc;
} PERM_META[] = {
    {"file_read", SAFETY_GUARD_FILE_READ, "Read files from the filesystem"},
    {"file_write", SAFETY_GUARD_FILE_WRITE, "Write files to the filesystem"},
    {"network_outbound", SAFETY_GUARD_NETWORK, "Make outbound network connections"},
    {"network_inbound", SAFETY_GUARD_NETWORK, "Accept inbound network connections"},
    {"tool_execute", SAFETY_GUARD_TOOL_EXEC, "Execute tools via tool_d"},
    {"memory_access", SAFETY_GUARD_MEMORY, "Access agent memory via memory_d"},
    {"hook_register", SAFETY_GUARD_HOOK, "Register hooks in notify_d"},
    {"system_call", SAFETY_GUARD_SYSTEM, "Make system calls"},
    {"process_spawn", SAFETY_GUARD_PROCESS, "Spawn child processes"},
    {"ipc_connect", SAFETY_GUARD_IPC, "Connect to IPC bus"},
    {"service_discovery", SAFETY_GUARD_SERVICE_DISCOVERY, "Use service discovery"},
    {"config_read", SAFETY_GUARD_CONFIG, "Read configuration"},
    {"config_write", SAFETY_GUARD_CONFIG, "Write configuration"},
    {"log_write", SAFETY_GUARD_LOGGING, "Write log entries"},
    {"metrics_export", SAFETY_GUARD_METRICS, "Export metrics"},
    {"audit_trigger", SAFETY_GUARD_AUDIT, "Trigger audit events"},
};

#define PERM_META_COUNT (sizeof(PERM_META) / sizeof(PERM_META[0]))

static struct {
    plugin_permission_config_t config;
    safety_guard_context_t *guard_ctx;
    bool initialized;
} g_permission;

/* 策略允许的权限位（下标对应 PERM_META）。策略文件是唯一授权来源：
 * 未配置、不可读或未列出的权限一律拒绝（fail-closed），不再让「守卫表为空」
 * 等价于放行。 */
static bool g_perm_allowed[PERM_META_COUNT];

/* 跳过行首空白并就地切除行尾空白。 */
static char *perm_trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    size_t n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
            break;
        s[--n] = '\0';
    }
    return s;
}

/* 读取 safety_policy_path：一行一个权限名，# 起注释。 */
static void perm_policy_load(void)
{
    const char *path = g_permission.config.safety_policy_path;
    if (!path || path[0] == '\0') {
        AIRY_LOG_WARN("PluginPermission: safety_policy_path not configured; "
                      "all plugin permissions denied");
        return;
    }

    FILE *fp = fopen(path, "r");
    if (!fp) {
        AIRY_LOG_WARN("PluginPermission: safety policy '%s' unreadable; "
                      "all plugin permissions denied",
                      path);
        return;
    }

    char line[128];
    size_t granted = 0;
    while (fgets(line, sizeof(line), fp)) {
        char *name = perm_trim(line);
        if (name[0] == '\0' || name[0] == '#')
            continue;
        for (size_t i = 0; i < PERM_META_COUNT; i++) {
            if (strcmp(name, PERM_META[i].name) == 0) {
                if (!g_perm_allowed[i]) {
                    g_perm_allowed[i] = true;
                    granted++;
                }
                break;
            }
        }
    }
    fclose(fp);

    AIRY_LOG_INFO("PluginPermission: policy '%s' grants %zu permission(s)", path, granted);
}

/* 为已授权的权限登记对应守卫；未登记的权限类型在
 * safety_guard_check_permission 内按未授权拒绝。 */
static void perm_register_guards(void)
{
    if (!g_permission.guard_ctx)
        return;

    for (size_t i = 0; i < PERM_META_COUNT; i++) {
        if (!g_perm_allowed[i])
            continue;

        safety_guard_descriptor_t desc;
        __builtin_memset(&desc, 0, sizeof(desc));
        snprintf(desc.name, sizeof(desc.name), "perm:%s", PERM_META[i].name);
        snprintf(desc.description, sizeof(desc.description), "%s", PERM_META[i].desc);
        desc.type = PERM_META[i].guard;
        desc.priority = SAFETY_PRIORITY_NORMAL;
        desc.enabled = true;
        desc.blocking = true;
        desc.audit_enabled = g_permission.config.enable_audit_log;

        if (safety_guard_register_guard(g_permission.guard_ctx, &desc, NULL, NULL) != 0)
            AIRY_LOG_WARN("PluginPermission: register guard '%s' failed", desc.name);
    }
}

int plugin_permission_init(const plugin_permission_config_t *config)
{
    if (g_permission.initialized)
        return 0;

    __builtin_memset(&g_permission, 0, sizeof(g_permission));

    if (config) {
        g_permission.config = *config;
    } else {
        g_permission.config.enable_strict_mode = true;
        g_permission.config.enable_audit_log = true;
        g_permission.config.safety_policy_path[0] = '\0';
        g_permission.config.agent_id = "tool_d";
    }

    __builtin_memset(g_perm_allowed, 0, sizeof(g_perm_allowed));

    g_permission.guard_ctx = safety_guard_create();
    if (!g_permission.guard_ctx) {
        AIRY_LOG_WARN("PluginPermission: safety_guard_create failed, "
                      "all plugin permissions will be denied");
    } else {
        perm_policy_load();
        perm_register_guards();
    }

    g_permission.initialized = true;

    AIRY_LOG_INFO("PluginPermission: initialized (strict=%d, audit=%d)",
                  g_permission.config.enable_strict_mode, g_permission.config.enable_audit_log);
    return 0;
}

void plugin_permission_destroy(void)
{
    if (g_permission.guard_ctx) {
        safety_guard_destroy(g_permission.guard_ctx);
        g_permission.guard_ctx = NULL;
    }

    AIRY_LOG_INFO("PluginPermission: destroyed");
    g_permission.initialized = false;
}

int plugin_permission_map_to_guard(const char *permission, safety_guard_type_t *out_guard)
{
    if (!permission || !out_guard)
        return AIRY_ERR_INVALID_PARAM;

    for (size_t i = 0; i < PERM_META_COUNT; i++) {
        if (strcmp(permission, PERM_META[i].name) == 0) {
            *out_guard = PERM_META[i].guard;
            return 0;
        }
    }

    AIRY_LOG_WARN("PluginPermission: unknown permission '%s'", permission);
    return AIRY_ERR_NOT_SUPPORTED;
}

/* 未声明权限：严格模式拒绝并给出原因，否则放行（默认非严格，兼容旧插件）。 */
static plugin_permission_result_t perm_none(const char *plugin_name, char *out_denied,
                                            size_t out_denied_size)
{
    if (!g_permission.config.enable_strict_mode)
        return PLUGIN_PERM_ALLOWED;
    if (out_denied && out_denied_size > 0)
        safe_strcpy(out_denied, "no permissions declared", out_denied_size);
    AIRY_LOG_WARN("PluginPermission: plugin '%s' has no permissions "
                  "(strict mode)",
                  plugin_name);
    return PLUGIN_PERM_DENIED;
}

/* 逗号分隔追加被拒权限；容量不足即停止追加（保留已收集项）。 */
static void perm_append(char *list, size_t cap, size_t *off, const char *perm)
{
    if (*off >= cap - 1)
        return;
    *off += (size_t)snprintf(list + *off, cap - *off, "%s%s", *off > 0 ? "," : "", perm);
}

/* 单条权限映射 + 检查；未知/被拒由调用方按 strict 模式处置。 */
static plugin_permission_result_t perm_check_one(const char *perm, const char *plugin_name)
{
    safety_guard_type_t guard_type;
    if (plugin_permission_map_to_guard(perm, &guard_type) != 0) {
        AIRY_LOG_WARN("PluginPermission: plugin '%s' declares unknown "
                      "permission '%s'",
                      plugin_name, perm);
        return PLUGIN_PERM_UNKNOWN;
    }

    /* 策略按权限名逐条授权：guard 类型会合并近义权限（如 config_read /
     * config_write 同为 SAFETY_GUARD_CONFIG），仅凭类型判定会放大授权面。 */
    bool granted = false;
    for (size_t i = 0; i < PERM_META_COUNT; i++) {
        if (strcmp(perm, PERM_META[i].name) == 0) {
            granted = g_perm_allowed[i];
            break;
        }
    }
    if (!granted) {
        AIRY_LOG_WARN("PluginPermission: permission '%s' not granted by policy "
                      "for plugin '%s'",
                      perm, plugin_name);
        return PLUGIN_PERM_DENIED;
    }

    if (!g_permission.guard_ctx)
        return PLUGIN_PERM_DENIED;

    bool allowed = false;
    /* O-35：g_perm_allowed 已完成策略授权，向守卫声明显式授权位；
     * 未授权的权限在上方已被拒绝，不会走到这里。 */
    int check_ret = safety_guard_check_permission_ex(
        g_permission.guard_ctx, guard_type,
        g_permission.config.agent_id ? g_permission.config.agent_id : "tool_d",
        SAFETY_EVENT_FLAG_AUTHORIZED, &allowed);
    if (check_ret != 0 || !allowed) {
        AIRY_LOG_WARN("PluginPermission: permission '%s' denied "
                      "for plugin '%s'",
                      perm, plugin_name);
        return PLUGIN_PERM_DENIED;
    }
    AIRY_LOG_DEBUG("PluginPermission: permission '%s' allowed "
                   "for plugin '%s'",
                   perm, plugin_name);
    return PLUGIN_PERM_ALLOWED;
}

plugin_permission_result_t plugin_permission_check(const char (*permissions)[64],
                                                   uint32_t permission_count,
                                                   const char *plugin_name, char *out_denied,
                                                   size_t out_denied_size)
{
    if (!permissions || permission_count == 0)
        return perm_none(plugin_name, out_denied, out_denied_size);

    if (!g_permission.initialized) {
        plugin_permission_init(NULL);
    }

    plugin_permission_result_t overall = PLUGIN_PERM_ALLOWED;
    char denied_list[512] = {0};
    size_t denied_offset = 0;

    for (uint32_t i = 0; i < permission_count; i++) {
        const char *perm = permissions[i];
        if (!perm || perm[0] == '\0')
            continue;

        plugin_permission_result_t one = perm_check_one(perm, plugin_name);
        if (one == PLUGIN_PERM_UNKNOWN && g_permission.config.enable_strict_mode) {
            overall = PLUGIN_PERM_UNKNOWN;
            perm_append(denied_list, sizeof(denied_list), &denied_offset, perm);
        } else if (one == PLUGIN_PERM_DENIED) {
            overall = PLUGIN_PERM_DENIED;
            perm_append(denied_list, sizeof(denied_list), &denied_offset, perm);
        }
    }

    if (out_denied && out_denied_size > 0) {
        safe_strcpy(out_denied, denied_list, out_denied_size);
    }

    if (overall != PLUGIN_PERM_ALLOWED && g_permission.config.enable_audit_log) {
        AIRY_LOG_INFO("PluginPermission: AUDIT plugin='%s' result=%d "
                      "denied='%s'",
                      plugin_name, overall, denied_list);
    }

    return overall;
}
