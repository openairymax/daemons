// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file daemon_security_audit.c
 * @brief daemon 安全域 - 审计事件域。
 *
 * 单元（五十三）归位：原 daemon_security_vault.c 中凭据存取与状态查询
 * 为零消费死面（存取语义已由产品壳 vault provider 直连承载，见
 * products/cupolas/daemon/src/security_dome.c），随该单元消除；唯一
 * 活件 daemon_audit_log_event 迁入本文件，文件名与职责一致。
 *
 * 单元（六十六）实态收口：本域唯一生产消费方为 tool_d 审批域
 * （tool_approval.c 审批裁决三路径 + safety_guard_bridge.c 安全桥），
 * 事件面即工具审批合规追踪，非通用 daemon 审计面。
 *
 * 审计是安全追踪证据（E-6）：写后 fsync 落盘保证断电不丢事件（P1-4）；
 * SVC_LOG 移到解锁后调用，消除 security→logger 双锁序耦合（P2-4）。
 */

#include "daemon_security_internal.h"

#include "error.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

int daemon_audit_log_event(const char *service_name, const char *operation, const char *resource,
                           int result, const char *agent_id)
{
    if (!service_name || !operation) {
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_err_t ctx_rc = sec_ctx_lock(__func__, AIRY_ERR_STATE_ERROR);
    if (ctx_rc != AIRY_OK) {
        return ctx_rc;
    }
    if (!g_security_ctx.audit_enabled) {
        airy_mtx_unlock(&g_security_mutex);
        return 0;
    }

    time_t now = time(NULL);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    char timestamp[32];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S%z", &tm_info);

    const char *result_str = (result == 0) ? "SUCCESS" : "FAILED";
    char log_msg[MAX_AUDIT_LOG_SIZE];

    snprintf(log_msg, sizeof(log_msg),
             "[%s] [%s] service=%s operation=%s resource=%s agent=%s result=%s\n", timestamp,
             result_str, service_name, operation, resource ? resource : "N/A",
             agent_id ? agent_id : "system", result_str);

    if (g_security_ctx.audit_fp) {
        /* A-3：写前按「当前字节 + 本条字节」判限，超限先轮转再写，
         * 保证任何单条事件都落在阈值内文件，且不因轮转失败丢事件。 */
        size_t msg_len = strlen(log_msg);
        (void)aud_rot_apply((unsigned long long)msg_len);
        /* P1-4：审计是安全追踪证据（E-6），fflush 只刷到内核页缓存，
         * 断电/崩溃会丢事件；写后 fsync 保证落盘。写盘失败必须让调用方
         * 感知（O-62），不能把未落盘的事件当作成功。 */
        int write_failed = 0;
        if (!g_security_ctx.audit_fp ||
            fwrite(log_msg, 1, msg_len, g_security_ctx.audit_fp) != msg_len ||
            fflush(g_security_ctx.audit_fp) != 0) {
            write_failed = 1;
        } else {
            g_security_ctx.audit_bytes += (unsigned long long)msg_len;
#ifdef _WIN32
            if (_commit(_fileno(g_security_ctx.audit_fp)) != 0) {
                write_failed = 1;
            }
#else
            if (fsync(fileno(g_security_ctx.audit_fp)) != 0) {
                write_failed = 1;
            }
#endif
        }
        airy_mtx_unlock(&g_security_mutex);
        if (write_failed) {
            SVC_LOG_ERROR("[AUDIT] write failed: service=%s operation=%s", service_name,
                          operation);
            return AIRY_ERR_IO;
        }
        return AIRY_OK;
    }
    /* audit_fp 打开失败时按既有设计降级到 SVC_LOG（非静默）。 */
    airy_mtx_unlock(&g_security_mutex);
    if (result == 0) {
        SVC_LOG_INFO("[AUDIT] %s", log_msg);
    } else {
        SVC_LOG_WARN("[AUDIT] %s", log_msg);
    }
    return AIRY_OK;
}
