// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gw_probe.c
 * @brief 网关 /health 与统计快照探针（自 svc.c 拆出，G24）。
 */

#include "gw_metrics.h"

#include <stdio.h>

/* /health 探针：复用 gateway_service_healthcheck 的真实判定（状态 + 已配置
 * 传输后端存活），把结果如实交给传输层；/health 仍保持 200 liveness 契约。 */
int gw_health_probe(void *data, char *detail, size_t cap)
{
    gateway_service_t svc = (gateway_service_t)data;
    airy_err_t rc = gateway_service_healthcheck(svc);
    const char *d = (rc == AIRY_SUCCESS) ? "ok"
                    : (rc == AIRY_EALREADY) ? "not_running"
                                            : "degraded";
    if (detail && cap)
        snprintf(detail, cap, "%s", d);
    return rc == AIRY_SUCCESS ? 1 : 0;
}

int gw_stats_probe(void *data, gateway_stats_snapshot_t *out)
{
    airy_svc_stats_t st;
    if (!out || gateway_service_get_stats((gateway_service_t)data, &st) != AIRY_SUCCESS)
        return -1;
    out->request_count = st.request_count;
    out->error_count = st.error_count;
    out->success_count = st.success_count;
    out->avg_time_ms = st.avg_time_ms;
    out->min_time_ms = st.min_time_ms;
    out->max_time_ms = st.max_time_ms;
    out->current_concurrent = st.current_concurrent;
    out->peak_concurrent = st.peak_concurrent;
    return 0;
}
