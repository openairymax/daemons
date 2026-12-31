// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_dag_failure.c
 * @brief DAG 失败语义测试：失败级联 / 取消 / 分级失败 / 瞬时重试
 */

#include "test_dag_internal.h"
#include "service/sched_service_types.h"
#include <assert.h>

int test_dag_failure_cascade(void)
{
    printf("=== test_dag_failure_cascade ===\n");

    sched_service_t *svc = make_service();
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_fail_goal = NULL;
    g_block = 0;
    g_fail_goal = "boom-B";

    const char *dag_json = "{\"name\":\"fail\",\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"ok-A\",\"depends\":[]},"
                           "{\"id\":\"B\",\"goal\":\"boom-B\",\"depends\":[\"A\"]},"
                           "{\"id\":\"C\",\"goal\":\"never-C\",\"depends\":[\"B\"]}"
                           "]}";
    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        sched_service_destroy(svc);
        return 1;
    }

    if (wait_dag_terminal(svc, dag_id, 5000) != 0) {
        printf("  FAILED: dag timeout\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "failed") != 0) {
        printf("  FAILED: dag status=%s (expect failed)\n", st);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    for (size_t i = 0; i < g_exec_count; i++) {
        if (strstr(g_exec_log[i], "never-C")) {
            printf("  FAILED: node C executed after B failed\n");
            AIRY_FREE(dag_id);
            sched_service_destroy(svc);
            return 1;
        }
    }

    printf("  PASSED (fail-fast: B failed, C canceled; exec=%zu)\n\n", g_exec_count);
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    return 0;
}

static int cancel_probe_ok(void)
{
    return g_cancel_count == 2 && strstr(g_cancel_ids[0], "/A") != NULL &&
           strstr(g_cancel_ids[1], "/B") != NULL;
}

static int cancel_nodes_ok(const char *json)
{
    const char *a = strstr(json, "\"goal\":\"block-A\"");
    const char *b = strstr(json, "\"goal\":\"block-B\"");
    return a != NULL && strstr(a, "\"status\":\"canceled\"") != NULL && b != NULL &&
           strstr(b, "\"status\":\"canceled\"") != NULL;
}

int test_dag_cancel(void)
{
    printf("=== test_dag_cancel ===\n");

    sched_service_t *svc = make_service_graded(true, 2);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_cancel_count = 0;
    g_fail_goal = NULL;
    g_block = 1;
    sched_cancel_cb(svc, test_cancel_hook);

    const char *dag_json = "{\"name\":\"cancel\",\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"block-A\",\"depends\":[]},"
                           "{\"id\":\"B\",\"goal\":\"block-B\",\"depends\":[]}"
                           "]}";
    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        g_block = 0;
        sched_service_destroy(svc);
        return 1;
    }

    /* Both dependency-free nodes must be RUNNING before cancel so the test
     * covers propagation to in-flight agents (B6-08), not just pending ones. */
    int waited = 0;
    while (g_exec_count < 2 && waited < 2000) {
        TEST_SLEEP_MS(20);
        waited += 20;
    }
    if (g_exec_count < 2) {
        printf("  FAILED: only %zu nodes started (expect 2 RUNNING)\n", g_exec_count);
        g_block = 0;
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    ret = sched_service_cancel_dag(svc, dag_id);
    if (ret != AIRY_SUCCESS) {
        printf("  FAILED: cancel_dag rc=%d\n", ret);
        g_block = 0;
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    if (!cancel_probe_ok()) {
        printf("  FAILED: cancel probe count=%d ids=[%s][%s] (expect 2: /A,/B)\n",
               (int)g_cancel_count, g_cancel_ids[0], g_cancel_ids[1]);
        g_block = 0;
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    g_block = 0;

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "canceled") != 0) {
        printf("  FAILED: dag status=%s (expect canceled)\n", st);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    /* P0-1 verification: when canceling, a RUNNING node (A) must normalize to
     * canceled after completion, and its output must be discarded (the header
     * promises "no more on-screen output"). */
    char *json = NULL;
    if (sched_service_get_dag(svc, dag_id, &json) != AIRY_SUCCESS || !json) {
        printf("  FAILED: get_dag after cancel\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    if (!cancel_nodes_ok(json)) {
        printf("  FAILED: running nodes A/B not normalized to canceled\n");
        AIRY_FREE(json);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    if (strstr(json, "done[block-") != NULL) {
        printf("  FAILED: canceled node output not discarded\n");
        AIRY_FREE(json);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    AIRY_FREE(json);

    printf("  PASSED (dag canceled with 2 RUNNING nodes; both canceled, cancel probes sent)\n\n");
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    return 0;
}

/* ---- Case 9: ordinary failure does not cascade the whole graph
 * (improvement 3, dag_fatal_cascade=true production default) ----
 * B fails ordinarily -> only its unreachable downstream C is canceled; the
 * independent branch A completes normally; the graph finally converges to
 * FAILED truthfully (partial failure). */
int test_dag_normal_failure_no_cascade(void)
{
    printf("=== test_dag_normal_failure_no_cascade ===\n");

    sched_service_t *svc = make_service_graded(true, 0);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_fail_goal = "boom-B";
    g_fatal_goal = NULL;
    g_flaky_goal = NULL;
    g_flaky_left = 0;
    g_block = 0;

    const char *dag_json = "{\"name\":\"graded\",\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"ok-A\",\"depends\":[]},"
                           "{\"id\":\"B\",\"goal\":\"boom-B\",\"depends\":[\"A\"]},"
                           "{\"id\":\"C\",\"goal\":\"never-C\",\"depends\":[\"B\"]}"
                           "]}";
    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        sched_service_destroy(svc);
        return 1;
    }
    if (wait_dag_terminal(svc, dag_id, 5000) != 0) {
        printf("  FAILED: dag timeout\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "failed") != 0) {
        printf("  FAILED: dag status=%s (expect failed)\n", st);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    if (g_exec_count != 2) {
        printf("  FAILED: executor called %zu times (expect 2: A+B)\n", g_exec_count);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    int a_ran = 0, c_ran = 0;
    for (size_t i = 0; i < g_exec_count; i++) {
        if (strstr(g_exec_log[i], "ok-A"))
            a_ran = 1;
        if (strstr(g_exec_log[i], "never-C"))
            c_ran = 1;
    }
    if (!a_ran) {
        printf("  FAILED: independent branch A did not run after B failure\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    if (c_ran) {
        printf("  FAILED: node C (dep of failed B) executed\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    printf("  PASSED (B failed, A continued, C unreachable canceled; exec=%zu)\n\n", g_exec_count);
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    return 0;
}

/* ---- Case 10: FATAL failure cascades whole-graph cancellation
 * (improvement 3, fail-closed) ----
 * In the parallel batch, B triggers FATAL (OOM) -> the whole graph FAILED,
 * unfinished nodes all canceled, and the independent branch A's result is
 * also discarded (the graph has converged). */
int test_dag_fatal_cascade_whole(void)
{
    printf("=== test_dag_fatal_cascade_whole ===\n");

    sched_service_t *svc = make_service_graded(true, 2);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_fail_goal = NULL;
    g_fatal_goal = "fatal-B";
    g_flaky_goal = NULL;
    g_flaky_left = 0;
    g_block = 0;

    const char *dag_json = "{\"name\":\"fatal\",\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"ok-A\",\"depends\":[]},"
                           "{\"id\":\"B\",\"goal\":\"fatal-B\",\"depends\":[]},"
                           "{\"id\":\"C\",\"goal\":\"never-C\",\"depends\":[\"A\",\"B\"]}"
                           "]}";
    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        sched_service_destroy(svc);
        return 1;
    }
    if (wait_dag_terminal(svc, dag_id, 5000) != 0) {
        printf("  FAILED: dag timeout\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "failed") != 0) {
        printf("  FAILED: dag status=%s (expect failed)\n", st);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    /* A 与 B 为两个无依赖的并行节点：B 触发 FATAL 时 A 可能在运行中被
     * 级联取消（exec=1），也可能已执行完（exec=2）——两种都是正确行为
     * （pending/未决节点在 FATAL 后统一 cancel）。只断言 C 永不执行、
     * 图终态为 failed，不把 A 的执行次序当硬性约定（#46 Linux/macOS
     * 时序竞态实证：B 先于 A 派发时 exec 恰为 1）。 */
    if (g_exec_count != 1 && g_exec_count != 2) {
        printf("  FAILED: executor called %zu times (expect 1 or 2: A±B ran, C must be canceled)\n",
               g_exec_count);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    for (size_t i = 0; i < g_exec_count; i++) {
        if (strstr(g_exec_log[i], "never-C")) {
            printf("  FAILED: node C executed after FATAL\n");
            AIRY_FREE(dag_id);
            sched_service_destroy(svc);
            return 1;
        }
    }

    printf("  PASSED (FATAL aborted whole graph, C canceled; exec=%zu)\n\n", g_exec_count);
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    return 0;
}

/* ---- Case 13: process-level success without an artifact is not a semantic
 * success ----
 * A exits 0 but produces only whitespace: it must be graded SEMANTIC_FAILED,
 * its dependent C canceled, the independent branch B still completed, and the
 * graph must converge to SEMANTIC_FAILED (never COMPLETED). */
int test_dag_semantic_failed(void)
{
    printf("=== test_dag_semantic_failed ===\n");

    sched_service_t *svc = make_service_graded(true, 0);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_fail_goal = NULL;
    g_fatal_goal = NULL;
    g_flaky_goal = NULL;
    g_flaky_left = 0;
    g_block = 0;
    g_empty_goal = "empty-A";

    const char *dag_json = "{\"name\":\"semantic\",\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"empty-A\",\"depends\":[]},"
                           "{\"id\":\"B\",\"goal\":\"ok-B\",\"depends\":[]},"
                           "{\"id\":\"C\",\"goal\":\"never-C\",\"depends\":[\"A\"]}"
                           "]}";
    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        g_empty_goal = NULL;
        sched_service_destroy(svc);
        return 1;
    }
    if (wait_dag_terminal(svc, dag_id, 5000) != 0) {
        printf("  FAILED: dag timeout\n");
        AIRY_FREE(dag_id);
        g_empty_goal = NULL;
        sched_service_destroy(svc);
        return 1;
    }

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "semantic_failed") != 0) {
        printf("  FAILED: dag status=%s (expect semantic_failed)\n", st);
        AIRY_FREE(dag_id);
        g_empty_goal = NULL;
        sched_service_destroy(svc);
        return 1;
    }

    /* Node-level grading plus downstream cancellation must both be visible in
     * the status payload. */
    char *json = NULL;
    if (sched_service_get_dag(svc, dag_id, &json) != AIRY_SUCCESS || !json) {
        printf("  FAILED: get_dag after semantic failure\n");
        AIRY_FREE(dag_id);
        g_empty_goal = NULL;
        sched_service_destroy(svc);
        return 1;
    }
    const char *node_a = strstr(json, "\"goal\":\"empty-A\"");
    if (!node_a || !strstr(node_a, "\"status\":\"semantic_failed\"")) {
        printf("  FAILED: node A not graded semantic_failed: %s\n", json);
        AIRY_FREE(json);
        AIRY_FREE(dag_id);
        g_empty_goal = NULL;
        sched_service_destroy(svc);
        return 1;
    }
    const char *node_c = strstr(json, "\"goal\":\"never-C\"");
    if (!node_c || !strstr(node_c, "\"status\":\"canceled\"")) {
        printf("  FAILED: dependent C not canceled: %s\n", json);
        AIRY_FREE(json);
        AIRY_FREE(dag_id);
        g_empty_goal = NULL;
        sched_service_destroy(svc);
        return 1;
    }
    AIRY_FREE(json);

    for (size_t i = 0; i < g_exec_count; i++) {
        if (strstr(g_exec_log[i], "never-C")) {
            printf("  FAILED: node C executed although A produced no artifact\n");
            AIRY_FREE(dag_id);
            g_empty_goal = NULL;
            sched_service_destroy(svc);
            return 1;
        }
    }
    int b_ran = 0;
    for (size_t i = 0; i < g_exec_count; i++) {
        if (strstr(g_exec_log[i], "ok-B"))
            b_ran = 1;
    }
    if (!b_ran) {
        printf("  FAILED: independent branch B did not run (semantic failure must not cascade)\n");
        AIRY_FREE(dag_id);
        g_empty_goal = NULL;
        sched_service_destroy(svc);
        return 1;
    }

    printf("  PASSED (empty artifact graded semantic_failed, B continued, C canceled; exec=%zu)\n\n",
           g_exec_count);
    AIRY_FREE(dag_id);
    g_empty_goal = NULL;
    sched_service_destroy(svc);
    return 0;
}

/* ---- Case 11: transient failure graded retry succeeds (improvement 4) ----
 * A fails transiently (timeout) the first 2 times -> exponential-backoff
 * retry -> succeeds on the 3rd; the graph is COMPLETED, node
 * retry_count==2. */
int test_dag_transient_retry(void)
{
    printf("=== test_dag_transient_retry ===\n");

    sched_service_t *svc = make_service_graded(true, 0);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_fail_goal = NULL;
    g_fatal_goal = NULL;
    g_flaky_goal = "flaky-A";
    g_flaky_left = 2;
    g_block = 0;

    const char *dag_json = "{\"name\":\"retry\",\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"flaky-A\",\"depends\":[],"
                           "\"max_retries\":2,\"retry_delay_ms\":30}"
                           "]}";
    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        sched_service_destroy(svc);
        return 1;
    }
    if (wait_dag_terminal(svc, dag_id, 5000) != 0) {
        printf("  FAILED: dag timeout\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "completed") != 0) {
        printf("  FAILED: dag status=%s (expect completed)\n", st);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    if (g_exec_count != 3) {
        printf("  FAILED: executor called %zu times (expect 3: 2 retries + success)\n",
               g_exec_count);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    char *json = NULL;
    if (sched_service_get_dag(svc, dag_id, &json) == AIRY_SUCCESS && json) {
        if (strstr(json, "\"retry_count\":2") == NULL ||
            strstr(json, "\"max_retries\":2") == NULL) {
            printf("  FAILED: retry metadata missing in dag status: %s\n", json);
            AIRY_FREE(json);
            AIRY_FREE(dag_id);
            sched_service_destroy(svc);
            return 1;
        }
        AIRY_FREE(json);
    }

    printf("  PASSED (transient retried 2x, then succeeded; exec=%zu)\n\n", g_exec_count);
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    return 0;
}

/* ---- Case 12: transient retries exhausted -> ordinary failure
 * (improvement 4) ----
 * A keeps failing transiently, max_retries=1 -> after 1 retry it FAILED and
 * the graph FAILED. */
int test_dag_transient_retry_exhausted(void)
{
    printf("=== test_dag_transient_retry_exhausted ===\n");

    sched_service_t *svc = make_service_graded(true, 0);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_fail_goal = NULL;
    g_fatal_goal = NULL;
    g_flaky_goal = "flaky-A";
    g_flaky_left = 100;
    g_block = 0;

    const char *dag_json = "{\"name\":\"retryx\",\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"flaky-A\",\"depends\":[],"
                           "\"max_retries\":1,\"retry_delay_ms\":30}"
                           "]}";
    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        sched_service_destroy(svc);
        return 1;
    }
    if (wait_dag_terminal(svc, dag_id, 5000) != 0) {
        printf("  FAILED: dag timeout\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "failed") != 0) {
        printf("  FAILED: dag status=%s (expect failed)\n", st);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    if (g_exec_count != 2) {
        printf("  FAILED: executor called %zu times (expect 2: 1 attempt + 1 retry)\n",
               g_exec_count);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    char *json = NULL;
    if (sched_service_get_dag(svc, dag_id, &json) == AIRY_SUCCESS && json) {
        if (strstr(json, "\"retry_count\":1") == NULL) {
            printf("  FAILED: retry_count not 1 in dag status: %s\n", json);
            AIRY_FREE(json);
            AIRY_FREE(dag_id);
            sched_service_destroy(svc);
            return 1;
        }
        AIRY_FREE(json);
    }

    printf("  PASSED (retries exhausted after 1, node failed; exec=%zu)\n\n", g_exec_count);
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    return 0;
}

/* ---- Case 14: execution budget (timeout_ms) reaches the executor ----
 * The graph-level timeout_ms is inherited by the node; the fake executor
 * consumes exactly the budget and returns AIRY_ERR_TIMEOUT (what the real
 * dispatcher does when its RPC deadline expires). The node must end in a
 * reported TIMEOUT terminal state, the graph FAILED, and the run must finish
 * far below the transport default (300 s) — proof the budget really reached
 * execution instead of being compared after the fact. A node-level timeout_ms
 * must override the graph-level one. */
static int run_timeout_case(const char *dag_json, unsigned expect_budget, uint64_t *elapsed_ms)
{
    sched_service_t *svc = make_service_graded(true, 0);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_last_timeout_ms = 0;
    uint64_t t0 = airy_time_wall_ms();

    char *dag_id = NULL;
    int ret = sched_service_submit_dag(svc, dag_json, &dag_id);
    if (ret != AIRY_SUCCESS || !dag_id) {
        printf("  FAILED: submit rc=%d\n", ret);
        sched_service_destroy(svc);
        return 1;
    }
    if (wait_dag_terminal(svc, dag_id, 5000) != 0) {
        printf("  FAILED: dag still not terminal (stuck node)\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    *elapsed_ms = airy_time_wall_ms() - t0;

    if ((unsigned)g_last_timeout_ms != expect_budget) {
        printf("  FAILED: executor budget=%u (expect %u)\n", (unsigned)g_last_timeout_ms,
               expect_budget);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    char st[32];
    get_dag_status_str(svc, dag_id, st, sizeof(st));
    if (strcmp(st, "failed") != 0) {
        printf("  FAILED: dag status=%s (expect failed)\n", st);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }

    char *json = NULL;
    if (sched_service_get_dag(svc, dag_id, &json) != AIRY_SUCCESS || !json) {
        printf("  FAILED: get_dag after timeout\n");
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    const char *node = strstr(json, "\"status\":\"timeout\"");
    if (node == NULL) {
        printf("  FAILED: node not graded timeout: %s\n", json);
        AIRY_FREE(json);
        AIRY_FREE(dag_id);
        sched_service_destroy(svc);
        return 1;
    }
    AIRY_FREE(json);
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    return 0;
}

int test_dag_timeout(void)
{
    printf("=== test_dag_timeout ===\n");

    g_fail_goal = NULL;
    g_fatal_goal = NULL;
    g_flaky_goal = NULL;
    g_empty_goal = NULL;
    g_block = 0;
    g_slow_goal = "slow-A";

    uint64_t elapsed = 0;
    const char *inherit = "{\"name\":\"tmo\",\"timeout_ms\":40,\"nodes\":["
                          "{\"id\":\"A\",\"goal\":\"slow-A\",\"depends\":[]}"
                          "]}";
    if (run_timeout_case(inherit, 40, &elapsed) != 0) {
        g_slow_goal = NULL;
        return 1;
    }
    if (elapsed >= 2000) {
        printf("  FAILED: node took %llu ms (budget not enforced)\n",
               (unsigned long long)elapsed);
        g_slow_goal = NULL;
        return 1;
    }

    const char *override = "{\"name\":\"tmo2\",\"timeout_ms\":40,\"nodes\":["
                           "{\"id\":\"A\",\"goal\":\"slow-A\",\"depends\":[],"
                           "\"timeout_ms\":70}"
                           "]}";
    if (run_timeout_case(override, 70, &elapsed) != 0) {
        g_slow_goal = NULL;
        return 1;
    }
    g_slow_goal = NULL;

    printf("  PASSED (graph budget inherited, node budget overrides; terminal timeout)\n\n");
    return 0;
}

int test_dag_stats(void)
{
    printf("=== test_dag_stats ===\n");
    sched_service_t *svc = make_service();
    assert(svc != NULL);
    exec_log_reset();
    g_fail_goal = NULL;
    g_block = 1;
    const char *json = "{\"name\":\"stats\",\"nodes\":["
                       "{\"id\":\"A\",\"goal\":\"s-A\",\"depends\":[]},"
                       "{\"id\":\"B\",\"goal\":\"s-B\",\"depends\":[\"A\"]}]}";
    char *dag_id = NULL;
    assert(sched_service_submit_dag(svc, json, &dag_id) == AIRY_SUCCESS);
    int waited = 0;
    while (g_exec_count < 1 && waited < 2000) {
        TEST_SLEEP_MS(20);
        waited += 20;
    }
    void *stats = NULL;
    int saw_running = 0;
    for (int i = 0; i < 100 && !saw_running; i++) {
        assert(sched_service_get_stats(svc, &stats) == AIRY_SUCCESS);
        saw_running = strstr((char *)stats, "\"running\":1") != NULL &&
                      strstr((char *)stats, "\"pending\":1") != NULL;
        AIRY_FREE(stats);
        stats = NULL;
        if (!saw_running)
            TEST_SLEEP_MS(10);
    }
    assert(saw_running);
    g_block = 0;
    assert(wait_dag_terminal(svc, dag_id, 5000) == 0);
    assert(sched_service_get_stats(svc, &stats) == AIRY_SUCCESS);
    assert(strstr((char *)stats, "\"total_tasks\":2") != NULL);
    assert(strstr((char *)stats, "\"success_rate\":\"1.00\"") != NULL);
    AIRY_FREE(stats);
    AIRY_FREE(dag_id);
    sched_service_destroy(svc);
    printf("  PASSED (DAG nodes included in stats)\n\n");
    return 0;
}

int test_dag_recycle_and_namespace(void)
{
    printf("=== test_dag_recycle_and_namespace ===\n");

    sched_service_t *svc = make_service_graded(true, 2);
    if (!svc) {
        printf("  FAILED: service create\n");
        return 1;
    }
    exec_log_reset();
    g_fail_goal = NULL;
    g_block = 0;

    const char *same = "{\"name\":\"ns\",\"nodes\":["
                       "{\"id\":\"A\",\"goal\":\"ns-goal\",\"depends\":[]}]}";
    char *d1 = NULL, *d2 = NULL;
    if (sched_service_submit_dag(svc, same, &d1) != AIRY_SUCCESS ||
        sched_service_submit_dag(svc, same, &d2) != AIRY_SUCCESS ||
        wait_dag_terminal(svc, d1, 5000) != 0 || wait_dag_terminal(svc, d2, 5000) != 0) {
        printf("  FAILED: two same-node-name dags did not finish\n");
        AIRY_FREE(d1);
        AIRY_FREE(d2);
        sched_service_destroy(svc);
        return 1;
    }
    char **results = NULL;
    size_t count = 0;
    int crc = mac_framework_collect_results(svc->mac, NULL, NULL, &results, &count);
    for (size_t i = 0; i < count; i++)
        AIRY_FREE(results[i]);
    AIRY_FREE(results);
    if (crc != AIRY_SUCCESS || count != 2) {
        printf("  FAILED: mac results=%zu (expect 2 namespaced tasks)\n", count);
        AIRY_FREE(d1);
        AIRY_FREE(d2);
        sched_service_destroy(svc);
        return 1;
    }
    AIRY_FREE(d1);
    AIRY_FREE(d2);

    /* More graphs than SCHED_DAG_MAX_DAGS: completed slots must recycle. */
    for (int i = 0; i < 100; i++) {
        char *id = NULL;
        if (sched_service_submit_dag(svc, same, &id) != AIRY_SUCCESS || !id) {
            printf("  FAILED: submit #%d failed (slots not recycled)\n", i);
            AIRY_FREE(id);
            sched_service_destroy(svc);
            return 1;
        }
        int wrc = wait_dag_terminal(svc, id, 5000);
        AIRY_FREE(id);
        if (wrc != 0) {
            printf("  FAILED: dag #%d did not reach terminal\n", i);
            sched_service_destroy(svc);
            return 1;
        }
    }
    sched_service_destroy(svc);
    printf("  PASSED (same node id across dags isolated; 100 dags recycled)\n\n");
    return 0;
}
