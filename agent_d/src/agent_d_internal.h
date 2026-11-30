// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_d_internal.h
 * @brief agent_d 翻译单元间的内部共享声明。
 *
 * 五件套化后（L3 生成器推广）：main.c / svc_agent_d.h / sources.cmake
 * 由 daemon_gen.py 从 .manifest 生成，daemon 配置与端点解析策略在
 * svc.c；RPC 方法入口（m_*）与生命周期钩子声明于生成头
 * svc_agent_d.h（L3 SSoT），此处只承载跨文件的内部符号。
 */

#ifndef AIRY_RT_DAEMON_AGENT_D_INTERNAL_H
#define AIRY_RT_DAEMON_AGENT_D_INTERNAL_H

#include "service/agent_service.h"

#include "daemon_event_driver.h"

#include <cjson/cJSON.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 服务句柄 / 启动时间 / daemon 配置（svc.c 定义，RPC 与监控文件引用） ---- */
extern agent_service_t *g_service;
extern uint64_t g_start_time;

/* 端点三元组与容量上限为 daemon_cfg_file 机制件与 svc.c 策略件内聚，
 * 此处只暴露跨文件业务消费的容量键。 */
typedef struct {
    size_t max_agents;
    /* N-8：子任务委派配额。0 = 未配置，交策略面（环境变量/缺省）裁决。 */
    int sub_depth;
    int sub_conc;
} agent_daemon_config_t;

extern agent_daemon_config_t g_config;

/* ---- 监控线程域（agent_d_monitor.c） ---- */
void idle_reaper_start(void);
void idle_reaper_stop(void);
void perf_monitor_start(daemon_event_driver_t *driver);
void perf_monitor_stop(void);
uint64_t perf_now_us(void);
int64_t perf_slow_threshold_us(void);

/* ---- O-51：Agent 执行轨迹上报（monit_d trace_* RPC，best-effort） ----
 * 状态码是 monit_d 的 wire 契约（monitor_service.h 的
 * agent_execution_state_t），两端必须同步修改。AIRY_AGENT_TRACE=0 关闭。 */
#define AGENT_TRACE_STATE_RUNNING 3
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

#endif /* AIRY_RT_DAEMON_AGENT_D_INTERNAL_H */
