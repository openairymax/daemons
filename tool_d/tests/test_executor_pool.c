// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_executor_pool.c
 * @brief R1-a (0.1.17): 执行面隔离池验收测试。
 *
 * 覆盖四类验收（0.1.17 §3.1）：
 *   1. 并发两会话互不影响：一个会话注入超预算工具（CANCELED 兜底），
 *      另一会话的快速工具正常完成且先于超时返回；
 *   2. 取消返回明确错误码 AIRY_ERR_CANCELED + 合成 NORMAL_FAIL 结果；
 *   3. 队列满背压快失败 AIRY_ERR_BUSY；destroy 对 detach 在途 job 的
 *      drain 语义（不悬挂、不 UAF）；
 *   4. per-tool 预算是唯一 deadline：meta 预算小于 executor 默认值时，
 *      进程按 meta 被真正终止（不是被池误判为 detach 取消，也不等默认值）。
 */

#include "airy_memory.h"
#include "daemon_security.h"
#include "error.h"
#include "platform.h"
#include "core/executor.h"
#include "core/executor_gate.h"
#include "core/executor_pool.h"
#include "core/approval_gate.h"
#include "approval/tool_approval.h"
#include "tool_service.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static long long now_ms(void)
{
    return (long long)airy_time_ms();
}

/* 数据目录隔离：工具完成后 best-effort 写 hall 事件，其根目录取自
 * airy_data_dir()。不隔离则落到 $HOME/.airymaxrt 并随开发机长期累积，
 * 使本测试依赖宿主机状态（事件树越深、首个写者初始化越慢）。AIRY_HOME
 * 必须在任何 airy_data_dir() 调用前设置，故在 main 入口处调用。 */
static char g_home[256];

static void isolate_data_dir(void)
{
    snprintf(g_home, sizeof(g_home), "/tmp/airymaxrt-exec-pool-%ld", (long)getpid());
    setenv("AIRY_HOME", g_home, 1);
    setenv("AIRY_DATA_DIR", "", 1);
}

/* 放行审批（同 test_executor.c：ACL + approval gate，executor 拥有 gate） */
static void setup_approval(tool_executor_t *exec, const char *tool_name)
{
    daemon_security_init(NULL, NULL);
    int ar = daemon_security_add_acl_rule("tool_d", tool_name, true);
    assert(ar == 0);

    tool_approval_config_t cfg;
    AIRY_MEMSET(&cfg, 0, sizeof(cfg));
    cfg.agent_id = "tool_d";
    cfg.enable_safety_guard_chain = false;
    cfg.enable_audit_logging = false;
    approval_gate_t *gate = gate_create(&cfg);
    assert(gate != NULL);
    exec_set_gate(exec, gate);
}

typedef struct {
    executor_pool_t *pool;
    tool_metadata_t meta;
    const char *params;
    tool_result_t *result;
    int ret;
    long long start_ms;
    long long end_ms;
} pool_thread_arg_t;

static void *pool_thread_fn(void *argp)
{
    pool_thread_arg_t *arg = (pool_thread_arg_t *)argp;
    arg->start_ms = now_ms();
    arg->result = NULL;
    arg->ret = executor_pool_run(arg->pool, &arg->meta, arg->params, "tool_d", &arg->result);
    arg->end_ms = now_ms();
    return NULL;
}

static void meta_fill(tool_metadata_t *meta, const char *id, const char *name,
                      const char *executable, int timeout_sec)
{
    AIRY_MEMSET(meta, 0, sizeof(*meta));
    meta->id = (char *)id;
    meta->name = (char *)name;
    meta->executable = (char *)executable;
    meta->timeout_sec = timeout_sec;
    meta->access = TOOL_ACCESS_READ;
}

/* 用例 1+2：并发两会话互不影响 + CANCELED 明确错误码 */
static void test_pool_concurrent_isolation(void)
{
    printf("  test_pool_concurrent_isolation...\n");

    unsetenv("AIRY_TOOL_EXEC_WORKERS");
    setenv("AIRY_TOOL_WAIT_BUDGET_MS", "1500", 1);

    tool_executor_config_t cfg;
    AIRY_MEMSET(&cfg, 0, sizeof(cfg));
    cfg.timeout_sec = 30;
    tool_executor_t *exec = tool_executor_create_ex(&cfg);
    assert(exec != NULL);
    setup_approval(exec, "pool_sleep");
    daemon_security_add_acl_rule("tool_d", "pool_echo", true);

    executor_pool_t *pool = executor_pool_new(exec);
    assert(pool != NULL);

    pool_thread_arg_t slow;
    AIRY_MEMSET(&slow, 0, sizeof(slow));
    slow.pool = pool;
    slow.params = "3";
    meta_fill(&slow.meta, "pool_slow_session", "pool_sleep", "/bin/sleep", 30);

    pthread_t ta;
    int rc = pthread_create(&ta, NULL, pool_thread_fn, &slow);
    assert(rc == 0);

    /* 确保慢会话已入队并开跑，再注入快速会话 */
    airy_sleep_ms(200);

    pool_thread_arg_t fast;
    AIRY_MEMSET(&fast, 0, sizeof(fast));
    fast.pool = pool;
    fast.params = "pool_ok";
    meta_fill(&fast.meta, "pool_fast_session", "pool_echo", "/bin/echo", 30);

    long long fast_end_before_slow = 0;
    fast.start_ms = now_ms();
    fast.ret = executor_pool_run(pool, &fast.meta, fast.params, "tool_d", &fast.result);
    fast.end_ms = now_ms();
    fast_end_before_slow = fast.end_ms;

    assert(fast.ret == AIRY_OK);
    assert(fast.result != NULL);
    assert(fast.result->err_code == 0);
    assert(fast.result->output != NULL && strstr(fast.result->output, "pool_ok") != NULL);
    printf("    fast session ok in %lldms\n", fast.end_ms - fast.start_ms);

    rc = pthread_join(ta, NULL);
    assert(rc == 0);
    tool_result_free(fast.result);
    fast.result = NULL;

    /* 慢会话：预算（1500ms）耗尽 → 明确取消错误码 + 合成 NORMAL_FAIL 结果 */
    assert(slow.ret == AIRY_ERR_CANCELED);
    assert(slow.result != NULL);
    assert(slow.result->err_code != 0);
    assert(slow.result->error != NULL &&
           strstr(slow.result->error, "canceled") != NULL);
    assert(slow.result->failure_class == TOOL_RESULT_CLASS_NORMAL_FAIL);
    assert(slow.result->exit_code == -1);
    printf("    slow session canceled after %lldms (budget 1500ms)\n",
           slow.end_ms - slow.start_ms);
    tool_result_free(slow.result);
    slow.result = NULL;

    /* 互不影响判据：快速会话先于慢会话取消点完成 */
    assert(fast_end_before_slow < slow.end_ms);

    /* destroy drain：慢 job（sleep 3）仍在途，free 必须等待其落定 */
    long long t0 = now_ms();
    executor_pool_free(pool);
    printf("    destroy drained detached job in %lldms\n", now_ms() - t0);

    tool_executor_destroy(exec);
    unsetenv("AIRY_TOOL_WAIT_BUDGET_MS");
    printf("    PASSED\n");
}

/* 用例 5：per-tool 预算即唯一 deadline（执行面与池同源） */
static void test_pool_per_tool_budget(void)
{
    printf("  test_pool_per_tool_budget...\n");

    unsetenv("AIRY_TOOL_EXEC_WORKERS");
    unsetenv("AIRY_TOOL_WAIT_BUDGET_MS"); /* 走 executor_budget_ms 单点 */

    tool_executor_config_t cfg;
    AIRY_MEMSET(&cfg, 0, sizeof(cfg));
    cfg.timeout_sec = 30; /* 远大于 per-tool：暴露旧的双口径错配 */
    tool_executor_t *exec = tool_executor_create_ex(&cfg);
    assert(exec != NULL);
    setup_approval(exec, "pool_budget");

    executor_pool_t *pool = executor_pool_new(exec);
    assert(pool != NULL);

    tool_metadata_t meta;
    meta_fill(&meta, "pool_budget_tool", "pool_budget", "/bin/sleep", 1);
    tool_result_t *res = NULL;
    long long t0 = now_ms();
    int ret = executor_pool_run(pool, &meta, "5", "tool_d", &res);
    long long elapsed = now_ms() - t0;

    /* 1s 预算必须真终止：若仍按 manager 默认 30s 计时，sleep 5 会自然结束 */
    assert(ret == AIRY_OK);
    assert(res != NULL);
    assert(res->err_code != 0);
    assert(res->failure_class == TOOL_RESULT_CLASS_NORMAL_FAIL);
    assert(res->error != NULL && strstr(res->error, "timed out") != NULL);
    printf("    per-tool budget 1s terminated in %lldms\n", elapsed);
    assert(elapsed >= 900 && elapsed < 3000);
    tool_result_free(res);
    res = NULL;

    executor_pool_free(pool);
    tool_executor_destroy(exec);
    printf("    PASSED\n");
}

#define BUSY_SUBMITTERS 65

typedef struct {
    executor_pool_t *pool;
    tool_metadata_t meta;
    const char *params;
    int ret;
} busy_arg_t;

static void *busy_thread_fn(void *argp)
{
    busy_arg_t *arg = (busy_arg_t *)argp;
    tool_result_t *res = NULL;
    arg->ret = executor_pool_run(arg->pool, &arg->meta, arg->params, "tool_d", &res);
    if (res)
        tool_result_free(res);
    return NULL;
}

/* 用例 3：队列满背压快失败 BUSY */
static void test_pool_busy_backpressure(void)
{
    printf("  test_pool_busy_backpressure...\n");

    setenv("AIRY_TOOL_EXEC_WORKERS", "1", 1);
    unsetenv("AIRY_TOOL_WAIT_BUDGET_MS");

    tool_executor_config_t cfg;
    AIRY_MEMSET(&cfg, 0, sizeof(cfg));
    cfg.timeout_sec = 30;
    tool_executor_t *exec = tool_executor_create_ex(&cfg);
    assert(exec != NULL);
    setup_approval(exec, "pool_busy");

    executor_pool_t *pool = executor_pool_new(exec);
    assert(pool != NULL);

    /* 先占住唯一 worker（sleep 2 真实占道），再并发灌满 64 深队列，第 65 个 BUSY */
    tool_metadata_t slow_meta;
    meta_fill(&slow_meta, "pool_busy_slow", "pool_busy", "/bin/sleep", 30);
    busy_arg_t holder = {.pool = pool, .meta = slow_meta, .params = "2", .ret = -1000};
    pthread_t th;
    int rc = pthread_create(&th, NULL, busy_thread_fn, &holder);
    assert(rc == 0);

    airy_sleep_ms(200);

    tool_metadata_t fast_meta;
    meta_fill(&fast_meta, "pool_busy_fast", "pool_busy", "/bin/echo", 30);

    busy_arg_t args[BUSY_SUBMITTERS];
    pthread_t tids[BUSY_SUBMITTERS];
    for (int i = 0; i < BUSY_SUBMITTERS; ++i) {
        args[i].pool = pool;
        args[i].meta = fast_meta;
        args[i].params = "ok";
        args[i].ret = -1000;
        int c = pthread_create(&tids[i], NULL, busy_thread_fn, &args[i]);
        assert(c == 0);
    }
    for (int i = 0; i < BUSY_SUBMITTERS; ++i)
        pthread_join(tids[i], NULL);

    int busy_cnt = 0;
    int ok_cnt = 0;
    for (int i = 0; i < BUSY_SUBMITTERS; ++i) {
        if (args[i].ret == AIRY_ERR_BUSY)
            busy_cnt++;
        else if (args[i].ret == AIRY_OK)
            ok_cnt++;
    }
    printf("    submitted=%d ok=%d busy=%d (queue cap 64)\n", BUSY_SUBMITTERS, ok_cnt, busy_cnt);
    assert(busy_cnt >= 1);
    assert(ok_cnt + busy_cnt == BUSY_SUBMITTERS);

    pthread_join(th, NULL);
    assert(holder.ret == AIRY_OK);

    executor_pool_free(pool);
    tool_executor_destroy(exec);
    unsetenv("AIRY_TOOL_EXEC_WORKERS");
    printf("    PASSED\n");
}

/* 用例 4：destroy 对 detach 在途 job 的 drain（不悬挂、不 UAF） */
static void test_pool_destroy_drain(void)
{
    printf("  test_pool_destroy_drain...\n");

    unsetenv("AIRY_TOOL_EXEC_WORKERS");
    setenv("AIRY_TOOL_WAIT_BUDGET_MS", "500", 1);

    tool_executor_config_t cfg;
    AIRY_MEMSET(&cfg, 0, sizeof(cfg));
    cfg.timeout_sec = 30;
    tool_executor_t *exec = tool_executor_create_ex(&cfg);
    assert(exec != NULL);
    setup_approval(exec, "pool_drain");

    executor_pool_t *pool = executor_pool_new(exec);
    assert(pool != NULL);

    tool_metadata_t meta;
    meta_fill(&meta, "pool_drain_tool", "pool_drain", "/bin/sleep", 30);
    tool_result_t *res = NULL;
    long long t0 = now_ms();
    int ret = executor_pool_run(pool, &meta, "2", "tool_d", &res);
    long long waited = now_ms() - t0;

    assert(ret == AIRY_ERR_CANCELED);
    assert(waited >= 400 && waited < 2000);
    tool_result_free(res);
    res = NULL;

    /* job 已 detach 且仍在跑（sleep 2）：shutdown 停接新并等在途落定 */
    t0 = now_ms();
    assert(executor_pool_shutdown(pool, 3000) == AIRY_OK);
    tool_metadata_t fast_meta;
    meta_fill(&fast_meta, "pool_after_stop", "pool_stop", "/bin/echo", 30);
    tool_result_t *rejected = NULL;
    assert(executor_pool_run(pool, &fast_meta, "x", "tool_d", &rejected) ==
           AIRY_ERR_SVC_STOPPED);
    assert(rejected == NULL);
    executor_pool_free(pool);
    long long drained = now_ms() - t0;
    printf("    canceled after %lldms, destroy drained in %lldms\n", waited, drained);
    assert(drained >= 1000);

    tool_executor_destroy(exec);
    unsetenv("AIRY_TOOL_WAIT_BUDGET_MS");
    printf("    PASSED\n");
}

int main(void)
{
    isolate_data_dir();
    printf("test_executor_pool: AIRY_HOME=%s\n", g_home);
    test_pool_concurrent_isolation();
    test_pool_per_tool_budget();
    test_pool_busy_backpressure();
    test_pool_destroy_drain();
    printf("ALL PASSED\n");
    return 0;
}
