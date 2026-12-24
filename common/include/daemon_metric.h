/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_metric.h
 * @brief Daemon 域指标上报（best-effort，monit_d observe_record_metric）。
 *
 * 统一指标注册表是进程内的，而业务事件发生在各自 daemon 进程；monit_d 的
 * /metrics 通过 observe_record_metric RPC 汇聚跨进程标量。本机制件收敛请求
 * 构造、短超时与失败静默，策略侧只声明指标名与增量语义。
 */

#ifndef AIRY_RT_DAEMON_METRIC_H
#define AIRY_RT_DAEMON_METRIC_H

#ifdef __cplusplus
extern "C" {
#endif

/** 上报计数增量（type=counter，value 为本次增量）。 */
void dm_metric_add(const char *name, double delta, const char *unit);

/** 上报当前值（type=gauge）。 */
void dm_metric_set(const char *name, double value, const char *unit);

/** 底层入口：显式 type（counter|gauge），失败静默返回非 0。 */
int dm_metric_up(const char *name, double value, const char *type, const char *unit);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_METRIC_H */
