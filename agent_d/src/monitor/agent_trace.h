// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_trace.h
 * @brief Agent 执行轨迹上报的窄接口（agent_trace.c 实现）。
 *
 * 独立于 agent_d_internal.h 的原因：引擎与轨迹上报分开编译后，
 * 两者都对内共享声明，但内部头扇入已到上限（v16-fanout 限制 5）。
 * 轨迹面只被引擎与实现两处引用，单独成头既守住扇入红线，也避免
 * 引擎为了三个符号拖入整个服务句柄/配置面。
 * 状态码是 monit_d 的 wire 契约（monitor_service.h 的
 * agent_execution_state_t），两端必须同步修改。AIRY_AGENT_TRACE=0 关闭。
 */

#ifndef AIRY_RT_DAEMON_AGENT_D_AGENT_TRACE_H
#define AIRY_RT_DAEMON_AGENT_D_AGENT_TRACE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGENT_TRACE_STATE_RUNNING 3
#define AGENT_TRACE_STATE_EXECUTING_TOOL 7
#define AGENT_TRACE_STATE_COMPLETED 9
#define AGENT_TRACE_STATE_FAILED 10
#define AGENT_TRACE_STATE_CANCELLED 11

int agent_trace_start(const char *agent_id, const char *task_id, char *trace_id,
                      size_t trace_id_cap);
void agent_trace_update(const char *trace_id, int state, const char *location);
void agent_trace_end(const char *trace_id, int state);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_AGENT_D_AGENT_TRACE_H */
