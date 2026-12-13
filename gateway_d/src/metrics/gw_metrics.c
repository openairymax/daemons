// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gw_metrics.c
 * @brief 请求度量的记录与导出（契约见 gateway_d_internal.h 的度量段）。
 *
 * 失败判据沿用 O-68 的既有语义：处理器返回的 JSON 带 "error" 键即算失败，
 * 响应为 NULL 也算失败——此处不改判定口径，只补时延与并发两维。
 */

#include "gw_metrics.h"

#include <string.h>

#include "airy_time.h"

static void keep_max(atomic_uint_fast64_t *slot, uint64_t value)
{
    uint64_t seen = atomic_load(slot);

    while (value > seen) {
        if (atomic_compare_exchange_weak(slot, &seen, value)) {
            return;
        }
    }
}

static void keep_min(atomic_uint_fast64_t *slot, uint64_t value)
{
    uint64_t seen = atomic_load(slot);

    while (value < seen) {
        if (atomic_compare_exchange_weak(slot, &seen, value)) {
            return;
        }
    }
}

void gw_metrics_init(gw_metrics_t *metrics)
{
    if (!metrics) {
        return;
    }
    atomic_init(&metrics->total, 0);
    atomic_init(&metrics->failed, 0);
    atomic_init(&metrics->inflight, 0);
    atomic_init(&metrics->peak, 0);
    atomic_init(&metrics->total_ms, 0);
    atomic_init(&metrics->max_ms, 0);
    atomic_init(&metrics->min_ms, UINT64_MAX);
}

char *gw_metrics_run(gw_metrics_t *metrics, gateway_service_handler_t handler,
                     void *data, void *request)
{
    if (!metrics || !handler) {
        return NULL;
    }

    uint64_t began = airy_time_monotonic_ms();
    atomic_fetch_add(&metrics->total, 1);
    keep_max(&metrics->peak, atomic_fetch_add(&metrics->inflight, 1) + 1);

    char *resp = handler(request, data);
    uint64_t spent = airy_time_monotonic_ms() - began;

    if (!resp || strstr(resp, "\"error\"") != NULL) {
        atomic_fetch_add(&metrics->failed, 1);
    }
    atomic_fetch_add(&metrics->total_ms, spent);
    keep_max(&metrics->max_ms, spent);
    keep_min(&metrics->min_ms, spent);
    atomic_fetch_sub(&metrics->inflight, 1);
    return resp;
}

void gw_metrics_fill(gw_metrics_t *metrics, airy_svc_stats_t *stats)
{
    if (!metrics || !stats) {
        return;
    }

    uint64_t total = atomic_load(&metrics->total);
    uint64_t failed = atomic_load(&metrics->failed);
    uint64_t sum = atomic_load(&metrics->total_ms);

    stats->request_count = total;
    stats->error_count = failed;
    stats->success_count = total > failed ? total - failed : 0;
    stats->total_time_ms = sum;
    stats->avg_time_ms = total ? (double)sum / (double)total : 0.0;
    stats->min_time_ms = total ? atomic_load(&metrics->min_ms) : 0;
    stats->max_time_ms = atomic_load(&metrics->max_ms);
    stats->current_concurrent = (uint32_t)atomic_load(&metrics->inflight);
    stats->peak_concurrent = (uint32_t)atomic_load(&metrics->peak);
}
