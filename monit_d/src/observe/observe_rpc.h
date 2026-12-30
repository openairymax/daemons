// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file observe_rpc.h
 * @brief 动态指标观测域 RPC 服务（0.1.9 M4：observe_d → monit_d 整编）。
 *
 * monit_d 内承载 observe 动态指标域：observe_rpc_init 初始化指标表并
 * 启动 Prometheus HTTP 端点（:9091），observe_rpc_register 在 monit 调度器
 * 登记 observe_* 方法，observe_rpc_cleanup 对称回收。/metrics 导出融合
 * 动态指标表与 unified-metrics 注册表（双 Prometheus 出口收敛，§5）。
 */

#ifndef AIRY_RT_MONIT_D_OBSERVE_RPC_H
#define AIRY_RT_MONIT_D_OBSERVE_RPC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化观测域（指标表 + 自监控预注册 + :9091 HTTP 端点）。返回 0 成功。 */
int observe_rpc_init(void);

/* 对称清理（幂等）。 */
void observe_rpc_cleanup(void);

/* 在 monit_d 方法调度器上登记 observe_* 方法（3 个）。返回 0 全部成功。 */
int observe_rpc_register(void *disp);

/* ── 内部 API（供单元测试直接驱动指标表与 HTTP 导出） ─────────────── */

typedef enum { OBS_GAUGE = 0, OBS_COUNTER = 1 } obs_metric_type_t;

/* 记录一条动态指标：counter 累加、gauge 覆盖；unit 为 NULL 时保持原值。 */
int obs_rpc_record(const char *name, double value, const char *unit, obs_metric_type_t type);

/* 将动态指标表格式化为 Prometheus 文本，返回写入长度（<0 失败）。 */
int obs_rpc_format(char *buffer, size_t buffer_size);

/* 当前动态指标条数。 */
size_t obs_rpc_metric_count(void);

/* 处理 HTTP 抓取请求：GET /metrics 命中时输出融合导出（动态表 + um 注册表）
 * 的完整 HTTP 响应（调用方 AIRY_FREE），返回 0；非抓取请求返回 -1。 */
int obs_rpc_handle_http(const char *request, size_t request_len, char **response,
                        size_t *response_len);

/* 观测面状态与轨迹文本。轨迹由 monit 服务在启动时注册 provider，
 * 未注册或服务未就绪时返回空轨迹列表（仍是合法 JSON）。 */
int obs_rpc_status(char *buffer, size_t buffer_size);
int obs_rpc_traces(char *buffer, size_t buffer_size);
typedef int (*obs_trace_provider_t)(char *buffer, size_t buffer_size);
void obs_trace_set(obs_trace_provider_t provider);

/* 依赖探针：就绪探针返回 1 表示可服务；健康探针返回 1 表示健康并
 * 把状态说明写入 msg。未注册时回退进程内静态状态。 */
typedef int (*obs_probe_t)(void);
typedef int (*obs_health_t)(char *msg, size_t cap);
void obs_probe_set(obs_probe_t ready, obs_health_t health);

/* 汇总一次真实失败（HTTP 非 2xx、记录失败等）。 */
void obs_rpc_note_error(void);

/* 刷新自监控 uptime / metrics_count。 */
void obs_rpc_sync_self(void);

/* 询问真实健康状态，返回 1 健康 / 0 不健康。 */
int obs_rpc_health(char *msg, size_t cap);

/* 就绪状态与进程运行秒数（供 HTTP 端点与测试直接查询）。 */
int obs_rpc_ready(void);
uint64_t obs_rpc_uptime(void);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_MONIT_D_OBSERVE_RPC_H */
