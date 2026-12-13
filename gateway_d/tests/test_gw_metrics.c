// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_gw_metrics.c
 * @brief 请求度量用例：成败计数、并发峰值、时延区间与空处理器。
 *
 * 判据取「统计面必须与运行态同源」：每次 run 都要在读数里留下痕迹，
 * 并发峰值必须能在嵌套调用中观察到——这正是旧实现恒 0 的反面。
 */

#include "metrics/gw_metrics.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int calls;
static gw_metrics_t *nested;

static char *ok_handler(void *request, void *data)
{
    (void)request;
    (void)data;
    calls++;
    return "{\"ok\":true}";
}

static char *err_handler(void *request, void *data)
{
    (void)request;
    (void)data;
    return "{\"error\":\"boom\"}";
}

static char *outer_handler(void *request, void *data)
{
    (void)request;
    (void)data;
    return gw_metrics_run(nested, ok_handler, NULL, NULL);
}

static void stats_of(gw_metrics_t *metrics, airy_svc_stats_t *stats)
{
    memset(stats, 0, sizeof(*stats));
    gw_metrics_fill(metrics, stats);
}

static void test_success(void)
{
    gw_metrics_t metrics;
    airy_svc_stats_t stats;

    printf("Test: success counters... ");
    gw_metrics_init(&metrics);
    calls = 0;
    for (int i = 0; i < 3; i++) {
        assert(strcmp(gw_metrics_run(&metrics, ok_handler, NULL, NULL),
                      "{\"ok\":true}") == 0);
    }
    assert(calls == 3);
    stats_of(&metrics, &stats);
    assert(stats.request_count == 3);
    assert(stats.success_count == 3);
    assert(stats.error_count == 0);
    assert(stats.current_concurrent == 0);
    assert(stats.peak_concurrent == 1);
    assert(stats.total_time_ms == stats.max_time_ms);
    assert(stats.min_time_ms <= stats.max_time_ms);
    assert(stats.avg_time_ms >= 0.0);
    assert(stats.avg_time_ms <= (double)stats.max_time_ms + 1.0);
    printf("PASSED\n");
}

static void test_failure(void)
{
    gw_metrics_t metrics;
    airy_svc_stats_t stats;

    printf("Test: failure counters... ");
    gw_metrics_init(&metrics);
    assert(gw_metrics_run(&metrics, err_handler, NULL, NULL) != NULL);
    stats_of(&metrics, &stats);
    assert(stats.request_count == 1);
    assert(stats.error_count == 1);
    assert(stats.success_count == 0);
    printf("PASSED\n");
}

static void test_null_handler(void)
{
    gw_metrics_t metrics;
    airy_svc_stats_t stats;

    printf("Test: null handler... ");
    gw_metrics_init(&metrics);
    assert(gw_metrics_run(&metrics, NULL, NULL, NULL) == NULL);
    stats_of(&metrics, &stats);
    assert(stats.request_count == 0);
    assert(stats.peak_concurrent == 0);
    assert(stats.min_time_ms == 0);
    printf("PASSED\n");
}

static void test_peak(void)
{
    gw_metrics_t metrics;
    airy_svc_stats_t stats;

    printf("Test: nested peak... ");
    gw_metrics_init(&metrics);
    nested = &metrics;
    assert(gw_metrics_run(&metrics, outer_handler, NULL, NULL) != NULL);
    stats_of(&metrics, &stats);
    assert(stats.request_count == 2);
    assert(stats.success_count == 2);
    assert(stats.peak_concurrent == 2);
    assert(stats.current_concurrent == 0);
    printf("PASSED\n");
}

int main(void)
{
    test_success();
    test_failure();
    test_null_handler();
    test_peak();
    printf("All gw_metrics tests PASSED\n");
    return 0;
}
