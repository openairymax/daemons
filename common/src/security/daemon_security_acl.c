// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file daemon_security_acl.c
 * @brief Daemon Layer Security - ACL permission domain.
 *
 * Phase 2.3a split from daemon_security.c: zero-trust permission checks
 * for tool resources against the shared ACL table, plus ACL rule
 * management (add/update rules, load rules from a YAML file).
 * 单元（五十三）：daemon_check_llm_permission 为零消费死面删除，
 * LLM 资源授权归 §3.3 授权能力格统一处置。
 *
 * All checks are fail-closed: uninitialized module, disabled permission
 * subsystem or missing ACL entry denies access (K-4, E-1).
 *
 * The public API surface (daemon_security.h) is unchanged by this split.
 *
 * @see agentrt/daemons/common/src/security/daemon_security.c (init/sanitize domain)
 * @see agentrt/daemons/common/src/security/daemon_security_internal.h
 */

#include "daemon_security_internal.h"

#include "error.h"
#include "yaml_minimal.h"

#include <stdio.h>
#include <string.h>

/* ACL 动作位：read/write/execute/delete 必须真正参与判定，不能只看
 * 主体与对象。0xFFFFFFFF 表示规则未限定动作（历史行为）。 */
#define ACL_OP_READ (1u << 0)
#define ACL_OP_WRITE (1u << 1)
#define ACL_OP_EXECUTE (1u << 2)
#define ACL_OP_DELETE (1u << 3)
#define ACL_OP_ALL 0xFFFFFFFFu

static uint32_t acl_action_mask(const char *action)
{
    if (!action || !action[0])
        return 0;
    if (strcmp(action, "read") == 0 || strcmp(action, "get") == 0 ||
        strcmp(action, "list") == 0 || strcmp(action, "query") == 0)
        return ACL_OP_READ;
    if (strcmp(action, "write") == 0 || strcmp(action, "create") == 0 ||
        strcmp(action, "update") == 0 || strcmp(action, "put") == 0)
        return ACL_OP_WRITE;
    if (strcmp(action, "execute") == 0 || strcmp(action, "run") == 0 ||
        strcmp(action, "invoke") == 0 || strcmp(action, "call") == 0)
        return ACL_OP_EXECUTE;
    if (strcmp(action, "delete") == 0 || strcmp(action, "remove") == 0 ||
        strcmp(action, "unlink") == 0)
        return ACL_OP_DELETE;
    return 0; /* 未知动作 fail-closed */
}

static uint32_t acl_actions_mask(const char *spec)
{
    uint32_t mask = 0;
    char token[32];
    size_t len = 0;

    if (!spec)
        return 0;

    for (const char *p = spec;; p++) {
        int sep = (*p == '\0' || *p == ',' || *p == ' ' || *p == '\t' || *p == '|');
        if (sep) {
            if (len > 0) {
                token[len] = '\0';
                mask |= acl_action_mask(token);
                len = 0;
            }
            if (*p == '\0')
                break;
        } else if (len < sizeof(token) - 1) {
            token[len++] = *p;
        }
    }
    return mask;
}

#if defined(__GNUC__)
extern void gateway_dispatch_pep_invalidate(void) __attribute__((weak));
#endif

static void acl_notify_pep_changed(void)
{
#if defined(__GNUC__)
    if (gateway_dispatch_pep_invalidate)
        gateway_dispatch_pep_invalidate();
#endif
}

int daemon_check_tool_permission(const char *agent_id, const char *tool_name, const char *action)
{
    if (!agent_id || !tool_name || !action) {
        return AIRY_ERR_INVALID_PARAM;
    }

    uint32_t need = acl_action_mask(action);
    if (need == 0) {
        SVC_LOG_SECURITY("Permission DENIED (unknown action): agent=%s tool=%s action=%s", agent_id,
                         tool_name, action);
        return AIRY_ERR_PERMISSION_DENIED;
    }

    airy_err_t ctx_rc = sec_ctx_lock(__func__, AIRY_EPERM);
    if (ctx_rc != AIRY_OK) {
        return ctx_rc;
    }

    if (!g_security_ctx.permission_enabled) {
        airy_mtx_unlock(&g_security_mutex);
        SVC_LOG_WARN("Permission check: disabled by configuration, DENYING %s/%s (fail-closed)",
                     agent_id, tool_name);
        return AIRY_EPERM;
    }

    int result = AIRY_ERR_PERMISSION_DENIED;
    for (size_t i = 0; i < g_security_ctx.acl_count; i++) {
        if (strcmp(g_security_ctx.acl_table[i].agent_id, agent_id) == 0 &&
            strcmp(g_security_ctx.acl_table[i].resource, tool_name) == 0) {

            if (g_security_ctx.acl_table[i].allowed &&
                (g_security_ctx.acl_table[i].operations & need) != 0) {
                result = AIRY_OK;
            }
            break;
        }
    }
    airy_mtx_unlock(&g_security_mutex);

    if (result == AIRY_OK) {
        SVC_LOG_DEBUG("Permission GRANTED: agent=%s tool=%s action=%s", agent_id, tool_name,
                      action);
    } else {
        SVC_LOG_SECURITY("Permission DENIED: agent=%s tool=%s action=%s", agent_id, tool_name,
                         action);
    }
    return result;
}

static int acl_add_rule_ops(const char *agent_id, const char *resource, bool allowed,
                            uint32_t operations)
{
    if (!agent_id || !resource || agent_id[0] == '\0' || resource[0] == '\0') {
        return AIRY_ERR_INVALID_PARAM;
    }
    if (strlen(agent_id) >= sizeof(g_security_ctx.acl_table[0].agent_id) ||
        strlen(resource) >= sizeof(g_security_ctx.acl_table[0].resource)) {
        SVC_LOG_ERROR("ACL rule rejected: agent_id or resource too long (agent=%s resource=%s)",
                      agent_id, resource);
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_err_t ctx_rc = sec_ctx_lock(__func__, AIRY_ERR_STATE_ERROR);
    if (ctx_rc != AIRY_OK) {
        return ctx_rc;
    }

    for (size_t i = 0; i < g_security_ctx.acl_count; i++) {
        if (strcmp(g_security_ctx.acl_table[i].agent_id, agent_id) == 0 &&
            strcmp(g_security_ctx.acl_table[i].resource, resource) == 0) {
            g_security_ctx.acl_table[i].allowed = allowed;
            g_security_ctx.acl_table[i].operations = operations;
            airy_mtx_unlock(&g_security_mutex);
            acl_notify_pep_changed();
            SVC_LOG_DEBUG("ACL rule updated: agent=%s resource=%s allowed=%d ops=0x%x", agent_id,
                          resource, allowed ? 1 : 0, operations);
            return AIRY_OK;
        }
    }

    if (g_security_ctx.acl_count >= MAX_ACL_ENTRIES) {
        airy_mtx_unlock(&g_security_mutex);
        SVC_LOG_ERROR("ACL table full (max=%d), cannot add rule for agent=%s resource=%s",
                      MAX_ACL_ENTRIES, agent_id, resource);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    acl_entry_t *entry = &g_security_ctx.acl_table[g_security_ctx.acl_count];
    snprintf(entry->agent_id, sizeof(entry->agent_id), "%s", agent_id);
    snprintf(entry->resource, sizeof(entry->resource), "%s", resource);
    entry->operations = operations;
    entry->allowed = allowed;
    g_security_ctx.acl_count++;
    airy_mtx_unlock(&g_security_mutex);
    acl_notify_pep_changed();

    SVC_LOG_INFO("ACL rule added: agent=%s resource=%s allowed=%d ops=0x%x (count=%zu/%d)", agent_id,
                 resource, allowed ? 1 : 0, operations, g_security_ctx.acl_count, MAX_ACL_ENTRIES);
    return AIRY_OK;
}

int daemon_security_add_acl_rule(const char *agent_id, const char *resource, bool allowed)
{
    /* 公共 API 未携带动作集，保持“全动作”语义。 */
    return acl_add_rule_ops(agent_id, resource, allowed, ACL_OP_ALL);
}

int daemon_security_load_rules_file(const char *path)
{
    if (!path || !path[0])
        return AIRY_ERR_INVALID_PARAM;

    FILE *fp = fopen(path, "r");
    if (!fp)
        return AIRY_ERR_NOT_FOUND;
    fclose(fp);

    yaml_document_t *doc = yaml_create();
    if (!doc)
        return AIRY_ERR_OUT_OF_MEMORY;
    if (yaml_parse_file(doc, path) != 0) {
        SVC_LOG_ERROR("daemon_security: failed to parse permission rules file: %s (%s)", path,
                      yaml_get_error(doc) ? yaml_get_error(doc) : "parse error");
        yaml_destroy(doc);
        return AIRY_ERR_PARSE_ERROR;
    }

    struct yaml_node *root = yaml_root(doc);
    struct yaml_node *rules = root ? yaml_get(root, "rules") : NULL;
    if (!rules) {
        SVC_LOG_WARN("daemon_security: permission rules file has no 'rules' section: %s", path);
        yaml_destroy(doc);
        return AIRY_ERR_PARSE_ERROR;
    }

    size_t total = yaml_size(rules);
    size_t added = 0;
    for (size_t i = 0; i < total; i++) {
        struct yaml_node *r = yaml_get_index(rules, i);
        if (!r)
            continue;
        const char *agent = yaml_as_string(yaml_get(r, "agent"), NULL);
        const char *tool = yaml_as_string(yaml_get(r, "tool"), NULL);
        const char *effect = yaml_as_string(yaml_get(r, "effect"), "deny");
        if (!agent || !tool || !effect || agent[0] == '\0' || tool[0] == '\0')
            continue;
        bool allowed = (strcmp(effect, "allow") == 0);

        uint32_t ops = ACL_OP_ALL;
        struct yaml_node *actions = yaml_get(r, "actions");
        if (actions) {
            const char *scalar = yaml_as_string(actions, NULL);
            if (scalar) {
                ops = acl_actions_mask(scalar);
            } else {
                size_t an = yaml_size(actions);
                ops = 0;
                for (size_t j = 0; j < an; j++) {
                    const char *a = yaml_as_string(yaml_get_index(actions, j), NULL);
                    if (a)
                        ops |= acl_action_mask(a);
                }
            }
            if (ops == 0) {
                SVC_LOG_WARN("daemon_security: rule %s/%s has no known actions, skipped", agent,
                             tool);
                continue;
            }
        } else {
            /* O-83 残留显式化：未声明 actions 的规则默认授予全操作位
             * （与便捷 API daemon_security_add_acl_rule 同语义）。匹配侧
             * 有位校验，此处留痕供审计对账，避免"全动作"被静默引入。 */
            SVC_LOG_WARN("daemon_security: rule %s/%s has no actions, defaulting to ALL operations",
                         agent, tool);
        }

        if (acl_add_rule_ops(agent, tool, allowed, ops) == AIRY_OK)
            added++;
    }
    yaml_destroy(doc);

    SVC_LOG_INFO("daemon_security: loaded %zu/%zu permission rules from %s", added, total, path);
    return AIRY_OK;
}
