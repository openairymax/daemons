// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_feedback.c
 * @brief 调度自适应统计回写单元测试
 * @details 白盒验证 inflight 负载、成功/延迟指数滑动平均、未知 agent 回写、
 *          反馈对选择结果的影响、注销压缩后的统计对齐、ML_BASED 诚实降级，
 *          以及心跳式重注册不覆盖已学到的统计。
 */

#include "service/sched_service_internal.h"
#include "airy_memory.h"
#include "error.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static sched_service_t *make_svc(sched_strategy_t strategy)
{
    sched_config_t cfg = {0};
    cfg.strategy = strategy;
    cfg.dag_max_parallel = 4;
    sched_service_t *svc = NULL;
    assert(sched_service_create(&cfg, &svc) == 0);
    return svc;
}

static void reg(sched_service_t *svc, const char *id, float success, float weight)
{
    agent_info_t a = {0};
    a.agent_id = (char *)id;
    a.agent_name = (char *)id;
    a.success_rate = success;
    a.weight = weight;
    a.is_available = true;
    a.reports_stats = true;
    assert(sched_service_register_agent(svc, &a) == 0);
}

static int near(float value, float want)
{
    float d = value - want;
    return d < 0.001f && d > -0.001f;
}

static void test_inflight_ema(void)
{
    printf("=== Testing inflight load and EMA feedback ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    reg(svc, "a", 0.5f, 1.0f);

    assert(sched_busy(svc, "a") == 0);
    assert(svc->agent_inflight[0] == 1);
    assert(near(svc->agents[0]->load_factor, 0.25f));

    assert(sched_feedback(svc, "a", true, 100) == 0);
    assert(svc->agent_inflight[0] == 0);
    assert(near(svc->agents[0]->load_factor, 0.0f));
    assert(near(svc->agents[0]->success_rate, 1.0f));
    assert(svc->agents[0]->avg_response_time_ms == 100);

    assert(sched_feedback(svc, "a", false, 200) == 0);
    assert(near(svc->agents[0]->success_rate, 0.8f));
    assert(svc->agents[0]->avg_response_time_ms == 120);
    assert(sched_feedback(svc, "ghost", true, 1) == AIRY_ERR_NOT_FOUND);

    sched_service_destroy(svc);
    printf("inflight/EMA test passed\n\n");
}

static void test_select_after_feedback(void)
{
    printf("=== Testing feedback drives selection ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    reg(svc, "b", 0.0f, 1.0f);
    reg(svc, "a", 0.0f, 1.0f);
    assert(sched_feedback(svc, "a", true, 10) == 0);

    sched_task_info_t task = {0};
    task.task_id = (char *)"t1";
    task.task_description = (char *)"task";
    task.priority = TASK_PRIORITY_NORMAL;
    sched_result_t *res = NULL;
    assert(sched_service_schedule_task(svc, &task, &res) == 0);
    assert(res->selected_agent_id != NULL);
    assert(strcmp(res->selected_agent_id, "a") == 0);
    AIRY_FREE(res->selected_agent_id);
    AIRY_FREE(res);

    sched_service_destroy(svc);
    printf("selection feedback test passed\n\n");
}

static void test_unregister_compacts(void)
{
    printf("=== Testing statistics follow unregister compaction ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    reg(svc, "a", 0.5f, 1.0f);
    reg(svc, "b", 0.5f, 1.0f);
    assert(sched_busy(svc, "a") == 0);
    assert(sched_busy(svc, "b") == 0);

    assert(sched_service_unregister_agent(svc, "a") == 0);
    assert(svc->agent_count == 1);
    assert(strcmp(svc->agents[0]->agent_id, "b") == 0);
    assert(svc->agent_inflight[0] == 1);
    assert(near(svc->agents[0]->load_factor, 0.25f));

    assert(sched_feedback(svc, "b", true, 30) == 0);
    assert(svc->agent_inflight[0] == 0);
    assert(near(svc->agents[0]->success_rate, 1.0f));

    sched_service_destroy(svc);
    printf("unregister compaction test passed\n\n");
}

static void test_ml_degrades(void)
{
    printf("=== Testing ML_BASED honest degradation ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_ML_BASED);
    reg(svc, "b", 0.0f, 1.0f);
    reg(svc, "a", 0.9f, 1.0f);

    sched_task_info_t task = {0};
    task.task_id = (char *)"t1";
    task.task_description = (char *)"task";
    sched_result_t *res = NULL;
    assert(sched_service_schedule_task(svc, &task, &res) == 0);
    assert(res->selected_agent_id != NULL);
    assert(strcmp(res->selected_agent_id, "a") == 0);
    assert(svc->ml_warned);
    AIRY_FREE(res->selected_agent_id);
    AIRY_FREE(res);

    sched_service_destroy(svc);
    printf("ML degradation test passed\n\n");
}

static void test_rereg_preserves(void)
{
    printf("=== Testing re-registration preserves learned statistics ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    reg(svc, "a", 0.5f, 1.0f);
    assert(sched_feedback(svc, "a", true, 10) == 0);

    agent_info_t again = {0};
    again.agent_id = (char *)"a";
    again.agent_name = (char *)"a";
    again.is_available = true;
    again.weight = 2.0f;
    assert(sched_service_register_agent(svc, &again) == 0);
    assert(near(svc->agents[0]->success_rate, 1.0f));
    assert(svc->agents[0]->avg_response_time_ms == 10);
    assert(near(svc->agents[0]->weight, 2.0f));

    sched_service_destroy(svc);
    printf("re-registration preservation test passed\n\n");
}

static void test_overload_report(void)
{
    printf("=== Testing out-of-range load report ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    reg(svc, "a", 1.0f, 1.0f);
    svc->agents[0]->load_factor = 3.0f;
    sched_task_info_t task = {0};
    task.task_id = (char *)"t-overload";
    task.task_description = (char *)"task";
    task.priority = TASK_PRIORITY_NORMAL;
    sched_result_t *res = NULL;
    assert(sched_service_schedule_task(svc, &task, &res) == 0);
    assert(res->selected_agent_id != NULL);
    assert(strcmp(res->selected_agent_id, "a") == 0);
    AIRY_FREE(res->selected_agent_id);
    AIRY_FREE(res);
    sched_service_destroy(svc);
    printf("overload report test passed\n\n");
}

static void test_lat_select(void)
{
    printf("=== Testing latency drives selection ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    reg(svc, "slow", 1.0f, 1.0f);
    reg(svc, "fast", 1.0f, 1.0f);
    svc->agents[0]->avg_response_time_ms = 5000;
    svc->agents[1]->avg_response_time_ms = 50;

    sched_task_info_t task = {0};
    task.task_id = (char *)"t-lat";
    task.task_description = (char *)"task";
    task.priority = TASK_PRIORITY_NORMAL;
    sched_result_t *res = NULL;
    assert(sched_service_schedule_task(svc, &task, &res) == 0);
    assert(res->selected_agent_id != NULL);
    assert(strcmp(res->selected_agent_id, "fast") == 0);
    AIRY_FREE(res->selected_agent_id);
    AIRY_FREE(res);

    sched_service_destroy(svc);
    printf("latency selection test passed\n\n");
}

static void test_hb_full(void)
{
    printf("=== Testing heartbeat refresh when full ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    char ids[AIRY_CAP_MAX_AGENTS][16];
    for (size_t i = 0; i < AIRY_CAP_MAX_AGENTS; i++) {
        snprintf(ids[i], sizeof(ids[i]), "a%zu", i);
        reg(svc, ids[i], 0.5f, 1.0f);
    }
    assert(svc->agent_count == AIRY_CAP_MAX_AGENTS);
    agent_info_t again = {0};
    again.agent_id = ids[0];
    again.agent_name = ids[0];
    again.is_available = true;
    again.weight = 3.0f;
    assert(sched_service_register_agent(svc, &again) == 0);
    assert(svc->agent_count == AIRY_CAP_MAX_AGENTS);
    assert(near(svc->agents[0]->weight, 3.0f));
    agent_info_t extra = {0};
    extra.agent_id = (char *)"overflow";
    extra.is_available = true;
    assert(sched_service_register_agent(svc, &extra) == AIRY_ERR_OVERFLOW);
    sched_service_destroy(svc);
    printf("full heartbeat test passed\n\n");
}

static void test_health_fresh(void)
{
    printf("=== Testing heartbeat-based health ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    bool ok = true;
    assert(sched_service_health_check(svc, &ok) == 0);
    assert(!ok);
    agent_info_t a = {0};
    a.agent_id = (char *)"off";
    a.agent_name = (char *)"off";
    a.is_available = false;
    a.weight = 1.0f;
    assert(sched_service_register_agent(svc, &a) == 0);
    assert(sched_service_health_check(svc, &ok) == 0);
    assert(!ok);
    a.agent_id = (char *)"on";
    a.agent_name = (char *)"on";
    a.is_available = true;
    assert(sched_service_register_agent(svc, &a) == 0);
    assert(sched_service_health_check(svc, &ok) == 0);
    assert(ok);
    svc->agent_last_seen[1] = 0;
    assert(sched_service_health_check(svc, &ok) == 0);
    assert(!ok);
    sched_service_destroy(svc);
    printf("health freshness test passed\n\n");
}

static sched_service_t *g_fb_svc;

static void *fb_worker(void *arg)
{
    const char *id = (const char *)arg;
    for (int i = 0; i < 50; i++)
        assert(sched_feedback(g_fb_svc, id, true, (uint64_t)(10 + i)) == 0);
    return NULL;
}

static void test_fb_concurrent(void)
{
    printf("=== Testing concurrent feedback persistence ===\n");
    sched_service_t *svc = make_svc(SCHED_STRATEGY_WEIGHTED);
    char ids[4][16];
    pthread_t th[4];
    g_fb_svc = svc;
    for (int i = 0; i < 4; i++) {
        snprintf(ids[i], sizeof(ids[i]), "cf-%d", i);
        reg(svc, ids[i], 0.5f, 1.0f);
    }
    for (int i = 0; i < 4; i++)
        assert(pthread_create(&th[i], NULL, fb_worker, ids[i]) == 0);
    for (int i = 0; i < 4; i++)
        assert(pthread_join(th[i], NULL) == 0);
    for (int i = 0; i < 4; i++) {
        uint32_t n = 0;
        assert(sched_lookup(ids[i], NULL, NULL, NULL, &n) == 0);
        assert(n == 50);
    }
    sched_service_destroy(svc);
    printf("concurrent feedback test passed\n\n");
}

int main(void)
{
    int ret = 0;
    test_inflight_ema();
    test_select_after_feedback();
    test_unregister_compacts();
    test_ml_degrades();
    test_rereg_preserves();
    test_overload_report();
    test_lat_select();
    test_hb_full();
    test_health_fresh();
    test_fb_concurrent();
    printf("All feedback tests passed!\n");
    return ret;
}
