// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_checkpoint.c
 * @brief 集成测试：think_d 生产装配路径的检查点使能 + 读回恢复
 *        （O-48/O-49，0.1.21 P1）。
 *
 * 真实生产链路（think_eng_bind）：config.checkpoint_enabled=1 →
 * airy_checkpoint_init(<data>/checkpoints) → 引擎阶段检查点使能
 * （session=think_d）→ airy_cognition_restore_checkpoint 读回最近快照。
 *
 * 三段式断言：
 *   1. 服务 A（checkpoint_enabled=1）process 一轮：阶段检查点落盘，
 *      <data>/checkpoints/checkpoint_{task}_{seq}.json 至少一个文件，
 *      记录最大序号 sA（task 为请求级 plan id，如 reactive_1）。
 *   2. 服务 B（同配置，模拟进程重启）：process 后最大序号 sB > sA——
 *      B 的引擎 checkpoint_last_seq 从磁盘读回续接，而非从 0 重计；
 *      读回未消费时 B 必然重写 seq 0 起，sB 不可能大于 sA。
 *   3. 对照组服务 C（checkpoint_enabled=0）：process 后文件数与最大
 *      序号均不变——目录变化只能来自 checkpoint_enabled 路径（反向
 *      证伪，防止"文件恰好存在"的假阳性）。
 *
 * 无外部 LLM：GRAD 在启用且无 LLM 时 fail-closed（C-19），故用例显式关闭
 * GRAD 走启发式规划；阶段检查点打点（engine_process.c C-L07）与 GRAD 无关，
 * 路径确定性（与 gccp_twopass harness 一致）。
 *
 * @note 与 gccp_twopass 同构：harness 扮演 daemon 挂载 TC/MC/plan 策略
 * 注表面（engine create 按契约 fail-fast 要求 TC/MC 在场，plan 缺席则
 * BAN-257 告警）；策略库缺席时不注册。AIRY_HOME 指向 mkdtemp 临时根，
 * 检查点落盘与既有安装态完全隔离。
 */

#include "service/think_service.h"
#include "airy_memory.h"
#include "daemon_ipc_ops_bootstrap.h"

#ifdef AIRY_HAS_COGNITION_STRATEGY
#include "gccp.h"
#include "gccp_strategy.h"
#include "payload_registry.h"
#endif

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int tests_run = 0;
static int tests_passed = 0;

#define TEST_PASS(name)                \
    do {                               \
        printf("  [PASS] %s\n", name); \
        tests_run++;                   \
        tests_passed++;                \
    } while (0)

#define TEST_FAIL(name, msg)                    \
    do {                                        \
        printf("  [FAIL] %s: %s\n", name, msg); \
        tests_run++;                            \
    } while (0)

#define CHECK(cond, name, msg)    \
    do {                          \
        if (cond) {               \
            TEST_PASS(name);      \
        } else {                  \
            TEST_FAIL(name, msg); \
        }                         \
    } while (0)

/* 扫描 <home>/data/checkpoints 下 checkpoint_*.json：返回文件数，
 * *out_max_seq 为最大序号。文件名约定 checkpoint_{task}_{seq}.json，
 * task 为请求级 plan id（reactive_1 等），序号取末段 '_' 之后。 */
static int scan_checkpoints(const char *home, int *out_max_seq)
{
    char dir[512];
    DIR *d;
    struct dirent *ent;
    int count = 0;
    int max_seq = -1;
    static const char prefix[] = "checkpoint_";

    *out_max_seq = -1;
    snprintf(dir, sizeof(dir), "%s/data/checkpoints", home);
    d = opendir(dir);
    if (!d)
        return 0;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        const char *last_us;
        size_t plen = sizeof(prefix) - 1;
        size_t nlen;

        if (strncmp(name, prefix, plen) != 0)
            continue;
        nlen = strlen(name);
        if (nlen <= plen + 5 || strcmp(name + nlen - 5, ".json") != 0)
            continue;
        last_us = strrchr(name + plen, '_');
        if (!last_us)
            continue;
        count++;
        {
            int seq = atoi(last_us + 1);
            if (seq > max_seq)
                max_seq = seq;
        }
    }
    closedir(d);
    *out_max_seq = max_seq;
    return count;
}

/* 建一个服务并 process 一轮（启发式降级路径），返回 rc。 */
static int service_process_once(const char *sess, const char *prompt)
{
    think_service_config_t cfg;
    think_service_t *svc;
    think_process_result_t r = {0};
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    /* 无外部 LLM；GRAD 在启用且无 LLM 时 fail-closed（C-19），显式关闭以
     * 单独验证检查点落盘/恢复路径。 */
    cfg.enabled = 0;
    cfg.process_timeout_ms = 30000;
    cfg.max_feedback_events = 64;
    cfg.checkpoint_enabled = 1;

    svc = think_service_create(&cfg);
    if (!svc) {
        TEST_FAIL("checkpoint service create", "think_service_create failed");
        return -1;
    }
    if (!think_service_ready(svc)) {
        TEST_FAIL("checkpoint service ready", "service not ready");
        think_service_destroy(svc);
        return -1;
    }
    rc = think_service_process(svc, sess, prompt, NULL, 0, &r);
    if (rc == 0 && r.json)
        think_result_free(&r);
    else
        TEST_FAIL("checkpoint process", "process failed");
    think_service_destroy(svc);
    return rc;
}

/* 对照组：checkpoint_enabled=0 的服务也走一轮 process，不应产生落盘。 */
static int control_process_once(const char *sess, const char *prompt)
{
    think_service_config_t cfg;
    think_service_t *svc;
    think_process_result_t r = {0};
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = 0;
    cfg.process_timeout_ms = 30000;
    cfg.max_feedback_events = 64;
    cfg.checkpoint_enabled = 0;

    svc = think_service_create(&cfg);
    if (!svc) {
        TEST_FAIL("control service create", "think_service_create failed");
        return -1;
    }
    rc = think_service_process(svc, sess, prompt, NULL, 0, &r);
    if (rc == 0 && r.json)
        think_result_free(&r);
    think_service_destroy(svc);
    return rc;
}

static void test_checkpoint_roundtrip(void)
{
    const char *home = getenv("AIRY_HOME");
    int count_a = 0, seq_a = -1;
    int count_b = 0, seq_b = -1;
    int count_c = 0, seq_c = -1;

    if (!home) {
        TEST_FAIL("checkpoint roundtrip", "AIRY_HOME not set");
        return;
    }

    /* 服务 A：一轮 process，落盘阶段检查点。 */
    if (service_process_once("chk-session-a",
                             "规划一个最小可运行的服务骨架") != 0)
        return;
    count_a = scan_checkpoints(home, &seq_a);
    CHECK(count_a >= 1 && seq_a >= 0, "A: phase checkpoints persisted",
          "no checkpoint_think_d_*.json written");

    /* 服务 B：模拟重启，读回续接。 */
    if (service_process_once("chk-session-b",
                             "规划一个带日志与配置的最小守护") != 0)
        return;
    count_b = scan_checkpoints(home, &seq_b);
    CHECK(count_b > count_a && seq_b > seq_a,
          "B: seq continued after restore (sB>sA)",
          "restore not consumed: seq restarted or no new files");

    /* 对照组 C：关闭 checkpoint，目录不得变化。 */
    (void)control_process_once("chk-session-c", "规划一个纯对照轮次");
    count_c = scan_checkpoints(home, &seq_c);
    CHECK(count_c == count_b && seq_c == seq_b,
          "C: checkpoint_enabled=0 writes nothing",
          "control run mutated checkpoint store");
}

/* 策略挂载（M5-4，与 think_d svc_prepare 同构）：engine create 按契约
 * fail-fast 要求 TC/MC 载荷在场，plan 缺席则 BAN-257 告警。 */
#ifdef AIRY_HAS_COGNITION_STRATEGY
static const airy_gccp_ops_t g_test_gccp_ops = {
    .probe = gccp_probe,
    .confirm = gccp_confirm,
    .step = gccp_step,
};

int main(void)
{
    char tmpl[] = "/tmp/airy_chk_XXXXXX";
    char *home;
    char cmd[600];

    printf("[SUITE] test_think_checkpoint\n");

    home = mkdtemp(tmpl);
    if (!home) {
        printf("  [FAIL] mkdtemp\n");
        return 1;
    }
    setenv("AIRY_HOME", home, 1);

    /* IPC 面先装（内部可能首次解析路径），AIRY_HOME 已先就位。 */
    (void)daemon_ipc_ops_init("test_think_checkpoint");
    are_ops_set_tc(cog_payload_tc());
    are_ops_set_mc(cog_payload_mc());
    are_ops_set_plan(cog_payload_plan());
    are_ops_set_gccp(&g_test_gccp_ops);

    test_checkpoint_roundtrip();

    are_ops_set_tc(NULL);
    are_ops_set_mc(NULL);
    are_ops_set_plan(NULL);
    are_ops_set_gccp(NULL);
    daemon_ipc_ops_cleanup();

    snprintf(cmd, sizeof(cmd), "rm -rf %s", home);
    (void)system(cmd);

    printf("\n[RESULT] %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
#endif /* AIRY_HAS_COGNITION_STRATEGY */
