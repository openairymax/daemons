// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

#include "airy_memory.h"
#include "error.h"
#include "platform.h"
/*
 *
 * daemon_security.c - Daemon Layer Security Integration Implementation
 */

/**
 * @file daemon_security.c
 * @brief Daemon Layer Security Integration - Unified Security for All Daemon Services
 * @author SPHARX Ltd. - Airymax Team
 * @date 2026-04-02
 *
 * This module provides unified security integration for all AgentRT daemon services:
 * - tool_d: Tool execution security (sanitization + permission)
 * - llm_d: LLM service security (input sanitization + API key protection)
 *
 * Design Principles:
 * - E-1 Security by Default: All services must use these functions
 * - K-4 Zero Trust Authorization: Every request validated
 * - E-6 Error Traceability: Complete error handling with audit trail
 *
 * Phase 2.3a split: this file keeps module init/shutdown, shared global
 * state and input sanitization; the other domains were split out:
 * - ACL permission checks + rule management -> daemon_security_acl.c
 * - audit event logging                     -> daemon_security_audit.c
 * Shared state is declared in daemon_security_internal.h (internal to this
 * static lib, not public API).
 */

#include "daemon_security_internal.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

/* pthread.h provided by platform.h — no direct pthread include (CROSS-01) */

/* ---------- Initialization and Shutdown ---------- */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

daemon_security_ctx_t g_security_ctx = {0};

airy_mtx_t g_security_mutex; /* CROSS-01: initialized via airy_mtx_init() */
/* 三态惰性初始化（P1-3）：0=未初始化，2=初始化中，1=就绪。
 * 对齐 hall_event/gateway_hall_store 的 CAS 范式，杜绝并发重复
 * pthread_mutex_init（UB）。 */
static atomic_int g_security_mutex_ready = 0;

static void ensure_mutex_initialized(void)
{
    while (atomic_load_explicit(&g_security_mutex_ready, memory_order_acquire) != 1) {
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(&g_security_mutex_ready, &expected, 2,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            airy_mtx_init(&g_security_mutex);
            atomic_store_explicit(&g_security_mutex_ready, 1, memory_order_release);
            break;
        }
    }
}

airy_err_t sec_ctx_lock(const char *who, airy_err_t deny)
{
    ensure_mutex_initialized();
    airy_mtx_lock(&g_security_mutex);
    if (g_security_ctx.initialized) {
        return AIRY_OK;
    }
    airy_mtx_unlock(&g_security_mutex);
    SVC_LOG_ERROR("%s: daemon_security not initialized — initialize at startup. "
                  "DENIED (fail-closed).",
                  who ? who : "daemon_security");
    return deny;
}

static void sanitize_string(char *output, const char *input, size_t max_len)
{
    if (!output || !input || max_len == 0)
        return;

    size_t j = 0;
    for (size_t i = 0; input[i] && j < max_len - 1; i++) {
        unsigned char c = (unsigned char)input[i];
        if (isprint(c) && c != '\\' && c != '\n' && c != '\r' && c != '\t') {
            output[j++] = (char)c;
        }
    }
    output[j] = '\0';
}

int daemon_security_init(const daemon_security_config_t *config, airy_err_t *error)
{
    if (error) {
        *error = AIRY_OK;
    }
    ensure_mutex_initialized();
    airy_mtx_lock(&g_security_mutex);
    if (g_security_ctx.initialized) {
        airy_mtx_unlock(&g_security_mutex);
        SVC_LOG_INFO("Daemon security: already initialized");
        return 0;
    }

    AIRY_MEMSET(&g_security_ctx, 0, sizeof(g_security_ctx));
    g_security_ctx.current_sanitize_level = SANITIZE_LEVEL_HIGH;
    g_security_ctx.permission_enabled = true;
    g_security_ctx.vault_enabled = true;
    g_security_ctx.audit_enabled = true;

    if (config) {
        g_security_ctx.current_sanitize_level = config->sanitize_level;
        g_security_ctx.permission_enabled = config->enable_permission_cache;
        g_security_ctx.vault_enabled = config->enable_vault;
        g_security_ctx.audit_enabled = config->enable_audit_logging;

        if (config->audit_log_dir && strlen(config->audit_log_dir) > 0) {
            snprintf(g_security_ctx.audit_log_path, sizeof(g_security_ctx.audit_log_path),
                     "%s/daemon_audit.log", config->audit_log_dir);
        }
    }

    if (g_security_ctx.audit_enabled && g_security_ctx.audit_log_path[0] == '\0') {

        snprintf(g_security_ctx.audit_log_path, sizeof(g_security_ctx.audit_log_path),
                 "%s/daemon_audit.log", airy_log_dir());
    }

    if (g_security_ctx.audit_enabled) {
        g_security_ctx.audit_fp = fopen(g_security_ctx.audit_log_path, "a");
        if (!g_security_ctx.audit_fp) {
            SVC_LOG_WARN("Cannot open audit log: %s, falling back to syslog",
                         g_security_ctx.audit_log_path);
        } else {
            if (aud_rot_init() != 0) {
                /* O-63：加密策略无法兑现（密钥不可用）——轮转保持
                 * fail-closed，审计继续追加到当前文件，明文备份不产生。 */
                SVC_LOG_ERROR("audit rotation init failed: encryption policy cannot be "
                              "honored (rotation disabled until key is available)");
            }
        }
    }

    /* Credential storage is delegated to the injected vault provider
     * (mechanism/policy separation): the core holds no concrete vault
     * dependency and never reads vault identity/passphrase policy. With
     * no provider configured, storage stays disabled (fail-closed). */
    g_security_ctx.vault_provider = config ? config->vault_provider : NULL;
    if (g_security_ctx.vault_enabled && g_security_ctx.vault_provider &&
        g_security_ctx.vault_provider->open) {
        void *vault = NULL;
        airy_err_t vault_rc = g_security_ctx.vault_provider->open(&vault);
        if (vault_rc == AIRY_OK && vault) {
            g_security_ctx.vault = vault;
            SVC_LOG_INFO("daemon_security: vault provider opened");
        } else {
            /* 显式要求 vault 却打不开（如生产缺口令）不是降级条件：
             * 静默关掉存储会让守护带着无凭据能力继续跑，故障要等到
             * 首个取凭证请求才暴露。此处直接失败，由引导层拒启。 */
            if (g_security_ctx.audit_fp) {
                fclose(g_security_ctx.audit_fp);
                g_security_ctx.audit_fp = NULL;
            }
            AIRY_MEMSET(&g_security_ctx, 0, sizeof(g_security_ctx));
            airy_mtx_unlock(&g_security_mutex);
            SVC_LOG_ERROR("daemon_security: vault provider open FAILED (rc=%d) "
                          "— refusing to initialize (fail-closed)",
                          (int)vault_rc);
            if (error) {
                *error = vault_rc;
            }
            return -1;
        }
    } else if (g_security_ctx.vault_enabled) {
        g_security_ctx.vault_enabled = false;
        SVC_LOG_WARN("daemon_security: no vault provider configured — "
                     "credential storage disabled (fail-closed)");
    }

    g_security_ctx.initialized = true;
    airy_mtx_unlock(&g_security_mutex);
    SVC_LOG_INFO("Daemon security: initialized in production mode (sanitize_level=%d)",
                 g_security_ctx.current_sanitize_level);

    /* Load tool-level permission rules (fail-closed: absent file means no
     * ACL entries, so every tool permission check denies). */
    if (config && config->permission_rules_path && config->permission_rules_path[0]) {
        int lrc = daemon_security_load_rules_file(config->permission_rules_path);
        if (lrc == AIRY_ERR_NOT_FOUND) {
            SVC_LOG_WARN("daemon_security: no permission rules file at %s — "
                         "tool permission checks will deny (fail-closed)",
                         config->permission_rules_path);
        } else if (lrc != AIRY_OK) {
            SVC_LOG_WARN("daemon_security: permission rules load skipped for %s (rc=%d)",
                         config->permission_rules_path, lrc);
        } else {
            /* 正向见证：只有缺失才告警会让"规则已生效"无法从日志证实。 */
            SVC_LOG_INFO("daemon_security: permission rules loaded from %s (acl_rules=%zu)",
                         config->permission_rules_path, g_security_ctx.acl_count);
        }
    }
    return 0;
}

void daemon_security_shutdown(void)
{
    ensure_mutex_initialized();
    airy_mtx_lock(&g_security_mutex);
    if (!g_security_ctx.initialized) {
        airy_mtx_unlock(&g_security_mutex);
        return;
    }

    if (g_security_ctx.vault && g_security_ctx.vault_provider &&
        g_security_ctx.vault_provider->close) {
        g_security_ctx.vault_provider->close(g_security_ctx.vault);
    }
    g_security_ctx.vault = NULL;
    g_security_ctx.vault_provider = NULL;

    for (size_t i = 0; i < g_security_ctx.acl_count; i++) {
        g_security_ctx.acl_table[i].agent_id[0] = '\0';
        g_security_ctx.acl_table[i].resource[0] = '\0';
    }
    g_security_ctx.acl_count = 0;

    if (g_security_ctx.audit_fp) {
        fclose(g_security_ctx.audit_fp);
        g_security_ctx.audit_fp = NULL;
    }

    g_security_ctx.initialized = false;
    g_security_ctx.permission_enabled = false;
    g_security_ctx.vault_enabled = false;
    g_security_ctx.audit_enabled = false;
    airy_mtx_unlock(&g_security_mutex);
    airy_mtx_destroy(&g_security_mutex);
    atomic_store_explicit(&g_security_mutex_ready, 0, memory_order_release);
    SVC_LOG_INFO("Daemon security: shutdown complete");
}

int daemon_sanitize_tool_params(const char *tool_name, const char *params, char *sanitized_tool,
                                size_t tool_buf_size, char *sanitized_params, size_t param_buf_size)
{
    if (!tool_name || !params || !sanitized_tool || !sanitized_params) {
        return AIRY_ERR_INVALID_PARAM;
    }

    ensure_mutex_initialized();
    airy_mtx_lock(&g_security_mutex);
    /* P3.15 ACC-DT16: fail-safe — no more lazy-init. When uninitialized,
     * still sanitize (sanitizing is a protective operation), only warn. */
    bool sec_uninitialized = !g_security_ctx.initialized;
    airy_mtx_unlock(&g_security_mutex);
    if (sec_uninitialized) {
        SVC_LOG_WARN("daemon_sanitize_tool_params: daemon_security not initialized — "
                     "initialize at startup. Proceeding with default sanitize (fail-safe).");
    }

    sanitize_string(sanitized_tool, tool_name, tool_buf_size);

    /* 0.1.14 修复：移除对工具参数 JSON 的 SEC-014 注入模式子串拒绝。
     * 原实现对 | < > \ && 等字符的整段子串扫描应用于所有工具参数：
     *  - fs_write 写 HTML/XML（含 >）、grep 正则含 | 等合法数据必然被拒
     *    （0.1.13 实机回归：SEC-014 VIOLATION 误杀 fs_grep/fs_write）；
     *  - 对 shell_run 亦无实际防护价值：命令串本就来自模型并以 agent
     *    权限执行，真正防线是 ACL + 审批（tool_approval）+ 沙箱配额。
     * 参数仍经 sanitize_string 剥离控制字符后留痕（审计/展示用），
     * 执行永远使用原始 params_json。命令白名单化设计记入 0.2.x。 */
    sanitize_string(sanitized_params, params, param_buf_size);

    if (strlen(params) > param_buf_size - 1) {
        SVC_LOG_WARN("Tool params truncated: %zu -> %zu bytes", strlen(params), param_buf_size - 1);
    }

    return AIRY_OK;
}
