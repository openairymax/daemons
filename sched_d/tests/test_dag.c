// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_dag.c
 * @brief DAG 任务图执行引擎单元测试主文件（共享状态/辅助函数/main）
 *
 * 覆盖：拓扑执行顺序 / 依赖就绪 / 环检测拒绝 / 失败级联取消 /
 *       用户取消 / 状态看板查询。注入假 executor 记录派发顺序，
 *       不依赖真实 agent_d（与 test_scheduler.c 同构）。
 * 各测试函数拆分至 test_dag_core.c / test_dag_failure.c /
 * test_dag_parallel.c，经 test_dag_internal.h 声明后由 main() 调用。
 */

#include "test_dag_internal.h"
#include "service/scheduler_service.h"
#include "airy_memory.h"
#include "error.h"
#include "multi_agent_collaboration.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 共享全局测试状态（非 static：各域文件经 test_dag_internal.h 访问） ---- */
char g_exec_log[64][256];
_Atomic size_t g_exec_count;
_Atomic size_t g_exec_reserved;
const char *g_fail_goal;
const char *g_fatal_goal;
const char *g_flaky_goal;
const char *g_empty_goal;
const char *g_slow_goal;
_Atomic int g_flaky_left;
_Atomic int g_block;
_Atomic int g_concurrent_now;
_Atomic int g_concurrent_max;
_Atomic unsigned g_last_timeout_ms;
_Atomic int g_cancel_count;
char g_cancel_ids[4][64];

int test_cancel_hook(const char *request_id)
{
    int i = atomic_fetch_add(&g_cancel_count, 1);
    if (i >= 0 && i < 4)
        snprintf(g_cancel_ids[i], sizeof(g_cancel_ids[0]), "%s", request_id ? request_id : "");
    return 0;
}

static void exec_log_push(const char *role, const char *goal)
{
    /* 并行 executor 多线程调用：reserved 占位选槽，snprintf 写回完成
     * 后再递增发布计数——count 达标即全部槽位写回可见（RMW 链传递） */
    size_t slot = atomic_fetch_add(&g_exec_reserved, 1);
    if (slot < 64)
        snprintf(g_exec_log[slot], sizeof(g_exec_log[0]), "%s|%s", role, goal);
    atomic_fetch_add(&g_exec_count, 1);
}

void exec_log_reset(void)
{
    g_exec_count = 0;
    g_exec_reserved = 0;
}

int fake_executor(const char *agent_id, const char *task_description, const char *workspace_dir,
                  const char *request_id, uint32_t timeout_ms, char **out_output)
{
    (void)workspace_dir;
    (void)request_id;
    g_last_timeout_ms = timeout_ms;
    exec_log_push(agent_id ? agent_id : "?", task_description ? task_description : "");

    if (g_block) {
        while (g_block)
            TEST_SLEEP_MS(20);
    }
    /* Hung-node simulation: consume the propagated budget, then report the
     * deadline as a terminal timeout instead of hanging the worker. */
    if (g_slow_goal && task_description && strstr(task_description, g_slow_goal)) {
        TEST_SLEEP_MS(timeout_ms > 0 ? (int)timeout_ms : 0);
        return AIRY_ERR_TIMEOUT;
    }
    if (g_fatal_goal && task_description && strstr(task_description, g_fatal_goal)) {
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    if (g_fail_goal && task_description && strstr(task_description, g_fail_goal)) {
        return AIRY_ERR_EXEC_FAIL;
    }
    if (g_flaky_goal && task_description && strstr(task_description, g_flaky_goal)) {
        if (g_flaky_left > 0) {
            g_flaky_left--;
            return AIRY_ERR_EXEC_TIMEOUT;
        }
    }

    /* Semantic-failure injection: the executor exits successfully but hands
     * back no usable artifact (whitespace only), which must be graded as
     * SEMANTIC_FAILED rather than COMPLETED. */
    if (g_empty_goal && task_description && strstr(task_description, g_empty_goal)) {
        *out_output = AIRY_STRDUP("  \n\t ");
        return AIRY_SUCCESS;
    }

    char buf[128];
    snprintf(buf, sizeof(buf), "done[%s]", task_description ? task_description : "");
    *out_output = AIRY_STRDUP(buf);
    return AIRY_SUCCESS;
}

sched_service_t *make_service(void)
{
    sched_config_t cfg = {.strategy = SCHED_STRATEGY_ROUND_ROBIN,
                          .health_check_interval_ms = 5000,
                          .stats_report_interval_ms = 10000,
                          .enable_ml_strategy = false,
                          .ml_model_path = NULL,
                          .max_agents = 10};
    sched_service_t *svc = NULL;
    if (sched_service_create(&cfg, &svc) != 0)
        return NULL;

    agent_info_t agent = {.agent_id = "coding",
                          .agent_name = "Coding Agent",
                          .load_factor = 0.2,
                          .success_rate = 0.98,
                          .avg_response_time_ms = 200,
                          .is_available = true,
                          .weight = 1.0};
    sched_service_register_agent(svc, &agent);
    sched_service_set_executor(svc, fake_executor);
    sched_service_start_workers(svc);
    return svc;
}

/* Graded-semantics service factory (improvements 3/4): explicitly configure
 * dag_fatal_cascade and parallelism.
 * fatal_cascade=true -> only FATAL cascades the whole graph (production
 * default); false -> legacy behavior.
 * parallel>0 -> mac delegated batch dispatch (registers 3 agents for
 * selection). */
sched_service_t *make_service_graded(bool fatal_cascade, uint32_t parallel)
{
    sched_config_t cfg = {.strategy = SCHED_STRATEGY_ROUND_ROBIN,
                          .health_check_interval_ms = 5000,
                          .stats_report_interval_ms = 10000,
                          .enable_ml_strategy = false,
                          .ml_model_path = NULL,
                          .max_agents = 10,
                          .dag_max_parallel = parallel,
                          .dag_batch_size = parallel,
                          .dag_fatal_cascade = fatal_cascade};
    sched_service_t *svc = NULL;
    if (sched_service_create(&cfg, &svc) != 0)
        return NULL;
    for (int i = 0; i < 3; i++) {
        char id[32], name[64];
        snprintf(id, sizeof(id), "agent_%d", i);
        snprintf(name, sizeof(name), "Agent %d", i);
        agent_info_t agent = {.agent_id = id,
                              .agent_name = name,
                              .load_factor = 0.2,
                              .success_rate = 0.98,
                              .avg_response_time_ms = 200,
                              .is_available = true,
                              .weight = 1.0};
        sched_service_register_agent(svc, &agent);
    }
    sched_service_set_executor(svc, fake_executor);
    sched_service_start_workers(svc);
    return svc;
}

/* Parallel-mode service: dag_max_parallel>0 enables mac_framework delegated
 * batch dispatch. Registers 3 agents (equal weight); mac select picks by
 * performance score and applies concurrency throttling. */
sched_service_t *make_parallel_service(void)
{
    sched_config_t cfg = {.strategy = SCHED_STRATEGY_ROUND_ROBIN,
                          .health_check_interval_ms = 5000,
                          .stats_report_interval_ms = 10000,
                          .enable_ml_strategy = false,
                          .ml_model_path = NULL,
                          .max_agents = 10,
                          .dag_max_parallel = 4,
                          .dag_batch_size = 4};
    sched_service_t *svc = NULL;
    if (sched_service_create(&cfg, &svc) != 0)
        return NULL;

    for (int i = 0; i < 3; i++) {
        char id[32], name[64];
        snprintf(id, sizeof(id), "agent_%d", i);
        snprintf(name, sizeof(name), "Agent %d", i);
        agent_info_t agent = {.agent_id = id,
                              .agent_name = name,
                              .load_factor = 0.2,
                              .success_rate = 0.98,
                              .avg_response_time_ms = 200,
                              .is_available = true,
                              .weight = 1.0};
        sched_service_register_agent(svc, &agent);
    }
    sched_service_set_executor(svc, fake_executor);
    sched_service_start_workers(svc);
    return svc;
}

int wait_dag_terminal(sched_service_t *svc, const char *dag_id, int timeout_ms)
{
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        char *json = NULL;
        if (sched_service_get_dag(svc, dag_id, &json) == AIRY_SUCCESS && json) {
            int terminal = (strstr(json, "\"status\":\"active\"") == NULL);
            AIRY_FREE(json);
            if (terminal)
                return 0;
        } else if (json) {
            AIRY_FREE(json);
        }
        TEST_SLEEP_MS(50);
        elapsed += 50;
    }
    return -1;
}

int get_dag_status_str(sched_service_t *svc, const char *dag_id, char *out, size_t cap)
{
    char *json = NULL;
    if (sched_service_get_dag(svc, dag_id, &json) != AIRY_SUCCESS || !json)
        return -1;
    const char *p = strstr(json, "\"status\":\"");
    if (!p) {
        AIRY_FREE(json);
        return -1;
    }
    p += strlen("\"status\":\"");
    const char *end = strchr(p, '"');
    if (!end) {
        AIRY_FREE(json);
        return -1;
    }
    size_t len = (size_t)(end - p);
    if (len >= cap)
        len = cap - 1;
    AIRY_MEMCPY(out, p, len);
    out[len] = '\0';
    AIRY_FREE(json);
    return 0;
}

/* ---- Case 7: parallel delegation mode (dag_max_parallel>0, mac_framework
 * wiring) ----
 * Diamond DAG: A -> B/C (parallel layer) -> D. Verifies:
 *  1) the parallel path completes correctly (topological order preserved)
 *  2) concurrency really happens: the executor records max concurrent >= 2
 *     (B/C are same-layer, dependency-free; after batch collection they run
 *     concurrently via the thread pool)
 */
int parallel_executor(const char *agent_id, const char *task_description,
                      const char *workspace_dir, const char *request_id, uint32_t timeout_ms,
                      char **out_output)
{
    (void)workspace_dir;
    (void)request_id;
    (void)timeout_ms;
    exec_log_push(agent_id ? agent_id : "?", task_description ? task_description : "");
    int now = ++g_concurrent_now;
    if (now > g_concurrent_max)
        g_concurrent_max = now;
    /* 并行层会合窗：同层 B/C 由线程池并发分发，但在高负载（并行 ctest
     * 抢 CPU）下两个 worker 可能被错峰调度，30ms 重叠窗口太小导致
     * g_concurrent_max==1 抖动失败（build-test 实证偶发）。等待最多 2s
     * 直到出现第二个并发执行者，再保持窗口，证明真实并发成立；
     * 池规模>1 时必有 peer 到达，不会死锁。 */
    int waited = 0;
    while (g_concurrent_now < 2 && waited < 2000) {
        TEST_SLEEP_MS(10);
        waited += 10;
    }
    TEST_SLEEP_MS(30);
    --g_concurrent_now;
    char buf[128];
    snprintf(buf, sizeof(buf), "p[%s:%s]", agent_id ? agent_id : "?",
             task_description ? task_description : "");
    *out_output = AIRY_STRDUP(buf);
    return AIRY_SUCCESS;
}

int main(void)
{
    int failed = 0;
    failed += test_dag_topological_order();
    failed += test_dag_cycle_detection();
    failed += test_dag_failure_cascade();
    failed += test_dag_cancel();
    failed += test_dag_invalid_node_ids();
    failed += test_priority_queue_order();
    failed += test_dag_input_fallback();
    failed += test_dag_upstream_inject();
    failed += test_dag_list();
    failed += test_dag_parallel_delegation();
    failed += test_dag_upstream_inject_par();
    failed += test_dag_group_consensus_collab();

    failed += test_dag_normal_failure_no_cascade();
    failed += test_dag_fatal_cascade_whole();
    failed += test_dag_transient_retry();
    failed += test_dag_transient_retry_exhausted();
    failed += test_dag_semantic_failed();
    failed += test_dag_timeout();
    failed += test_dag_stats();
    failed += test_dag_recycle_and_namespace();

    if (failed) {
        printf("\nDAG tests: %d FAILED\n", failed);
        return 1;
    }
    printf("\nDAG tests: ALL PASSED\n");
    return 0;
}
