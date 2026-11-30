// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file tool_service_internal.h
 * @brief Tool service 拆分文件间的共享声明（2026-08-27）。
 *
 * service.c 按单一职责拆分为三个文件：
 *   - service.c           生命周期/注册表/统计/资源释放/交互审批域
 *   - service_builtin.c   builtin 工具注册与 AIRY_AGENT_ACL 预授权域
 *   - service_execute.c   工具执行域（同步/流式 + 缓存）
 * 被 service_builtin.c 与 service.c 共享的注册函数经此头声明；
 * struct tool_service 定义见 service.h。
 */

#ifndef AIRY_RT_TOOL_SERVICE_INTERNAL_H
#define AIRY_RT_TOOL_SERVICE_INTERNAL_H

#include "rpc/service.h"
#include "tool_service.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Builtin 工具注册域（service_builtin.c） ---- */
void tool_service_register_acl_from_env(void);
/* 返回 0 全部注册成功；-1 存在注册失败（service_create 据此 fail-closed，
 * 避免工具静默消失而 ACL 仍放行）。 */
int register_builtin_tools(tool_service_t *svc);

/* ---- 工具可用性视图（service.c） ---- */
tool_avail_t *tool_service_avail(tool_service_t *svc);

/* ---- 审批干跑（service_execute.c） ----
 * 只判本次调用是否会走到交互等待，不裁决、不阻塞；返回 JSON
 * {"needed":bool,"timeout_ms":n}（OWNER，调用方 AIRY_FREE），异常返回
 * NULL 由调用方按「无需审批」继续。 */
char *tool_service_approval_probe(tool_service_t *svc, const char *tool_id,
                                  const char *params_json, const char *agent_id,
                                  int allow_dangerous);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_TOOL_SERVICE_INTERNAL_H */
