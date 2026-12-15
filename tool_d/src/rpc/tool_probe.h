/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file tool_probe.h
 * @brief 审批干跑窄头：仅声明 service_execute.c 与 tool.* 方法域共享的
 *        tool_approval_probe，避免把内置注册与可用性视图一并扇入。
 */

#ifndef AIRY_RT_TOOL_PROBE_H
#define AIRY_RT_TOOL_PROBE_H

#include "tool_service_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 只判本次调用是否会走到交互等待，不裁决、不阻塞；返回 JSON
 * {"needed":bool,"timeout_ms":n}（OWNER，调用方 AIRY_FREE），异常返回
 * NULL 由调用方按「无需审批」继续。 */
char *tool_approval_probe(tool_service_t *svc, const char *tool_id,
                          const char *params_json, const char *agent_id,
                          int allow_dangerous);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_TOOL_PROBE_H */
