// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_think_gccp_twopass.c
 * @brief 集成测试：GCCP 两段式交互闭环（P-A, 2026-08-23）。
 *
 * 无外部 LLM（测试环境不启动 llm_d）：GCCP probe 走启发式降级，
 * need_interaction 恒为 1，第一段必然挂起并返回问题集，链路可确定性验证。
 *
 * 验证链路：
 *   1. 第一段（gccp_answers=NULL）：返回 0，结果 JSON 含
 *      gccp_need_interaction=1 与 gccp_questions 数组（非空），且不含
 *      plan（挂起，不进入后续 Phase，避免在降级目标上浪费 token）。
 *   2. 第二段（携带 gccp_answers 重发）：返回 0，结果 JSON 含 plan 对象，
 *      feedback 中 intent_confirmed 事件 data 含 "interacted":1（答案已
 *      由交互回调消费并完成目标确认）。
 *   3. 答案单次有效：第二段结束后服务端暂存答案被清理——第三次调用
 *      （不带答案）重新进入第一段语义（再次挂起），答案不泄漏到下一轮。
 *   4. 预确认轮（L-8, 0.1.21）：gccp_confirmed=1 且不带答案的调用不再挂起，
 *      交互回调以 probe 的 prefill 合成答案直达 confirm，本轮产出 plan。
 *
 * @note 不依赖 llm_d 守护进程（LLM 不可用走启发式/降级路径）。策略
 * 挂载面（are_ops_set_tc/mc/gccp）由本 harness 以 think_d svc_prepare
 * 同构方式安装（M5-4 后 GCCP 编排与 TC/MC 双思考载荷居
 * products/cognition，由 daemon 注入；机制核不再自带策略实现）。策略
 * 库缺席（BUILD_COGNITION_STRATEGY=OFF）时本测试不注册——两段式
 * 语义不成立。
 */

#include "service/think_service.h"
#include "airy_orch_ops.h"
#include "airy_memory.h"
#include "daemon_ipc_ops_bootstrap.h"

#ifdef AIRY_HAS_COGNITION_STRATEGY
#include "gccp.h"
#include "gccp_strategy.h"
#include "payload_registry.h"
#endif

#include <stdio.h>
#include <string.h>

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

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

/* 在 feedback 数组中查找指定 event，并把 data 字符串拷出（无则返回 0）。 */
static int find_feedback_data(cJSON *feedback, const char *event, char *out, size_t cap)
{
    if (!feedback || !event || !out || cap == 0)
        return 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, feedback) {
        cJSON *ev = cJSON_GetObjectItem(item, "event");
        if (!cJSON_IsString(ev) || !ev->valuestring || strcmp(ev->valuestring, event) != 0)
            continue;
        cJSON *data = cJSON_GetObjectItem(item, "data");
        if (cJSON_IsString(data) && data->valuestring) {
            snprintf(out, cap, "%s", data->valuestring);
            return 1;
        }
    }
    return 0;
}

/* 第一段断言：挂起且返回问题集，不得提前产出 plan。 */
static void pass1_check(const char *json)
{
#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_Parse(json);
    cJSON *need = root ? cJSON_GetObjectItem(root, "gccp_need_interaction") : NULL;
    cJSON *qarr;
    cJSON *plan;

    CHECK(need && cJSON_IsTrue(need), "pass1: gccp_need_interaction=1",
          "need_interaction not set");
    qarr = root ? cJSON_GetObjectItem(root, "gccp_questions") : NULL;
    if (!qarr) {
        TEST_FAIL("pass1: gccp_questions", "questions field missing");
    } else if (!cJSON_IsString(qarr) || !qarr->valuestring) {
        TEST_FAIL("pass1: gccp_questions", "questions not a JSON string");
    } else {
        cJSON *parsed = cJSON_Parse(qarr->valuestring);

        CHECK(parsed && cJSON_IsArray(parsed) && cJSON_GetArraySize(parsed) >= 1,
              "pass1: questions array non-empty", "questions empty/invalid");
        if (parsed)
            cJSON_Delete(parsed);
    }
    plan = root ? cJSON_GetObjectItem(root, "plan") : NULL;
    CHECK(!plan, "pass1: no plan (suspended before later phases)",
          "plan present on pending pass");
    if (root)
        cJSON_Delete(root);
#else
    CHECK(strstr(json, "\"gccp_need_interaction\":1") != NULL,
          "pass1: gccp_need_interaction=1", "field missing");
    CHECK(strstr(json, "\"gccp_questions\"") != NULL,
          "pass1: gccp_questions present", "field missing");
    CHECK(strstr(json, "\"plan\"") == NULL, "pass1: no plan", "plan present");
#endif
}

/* 第二段断言：目标确认并生成 plan，interacted=1。 */
static void pass2_check(const char *json)
{
#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_Parse(json);
    cJSON *plan = root ? cJSON_GetObjectItem(root, "plan") : NULL;
    cJSON *fb;
    char data[512] = "";

    if (!plan || !cJSON_IsObject(plan)) {
        TEST_FAIL("pass2: plan generated", "plan missing");
    } else {
        cJSON *nodes = cJSON_GetObjectItem(plan, "nodes");

        CHECK(nodes && cJSON_IsArray(nodes) && cJSON_GetArraySize(nodes) >= 1,
              "pass2: plan nodes non-empty", "plan nodes empty");
    }
    fb = root ? cJSON_GetObjectItem(root, "feedback") : NULL;
    if (!fb || !find_feedback_data(fb, "intent_confirmed", data, sizeof(data))) {
        TEST_FAIL("pass2: intent_confirmed feedback", "event missing");
    } else {
        CHECK(strstr(data, "\"interacted\":1") != NULL,
              "pass2: intent_confirmed interacted=1", "interacted != 1");
    }
    if (root)
        cJSON_Delete(root);
#else
    CHECK(strstr(json, "\"plan\"") != NULL, "pass2: plan generated", "plan missing");
    CHECK(strstr(json, "\"intent_confirmed\"") != NULL,
          "pass2: intent_confirmed feedback", "event missing");
    CHECK(strstr(json, "\"interacted\":1") != NULL,
          "pass2: interacted=1", "interacted != 1");
#endif
}

/* 第三段断言：答案单次有效，再次不带答案必须重新挂起。 */
static void pass3_check(const char *json)
{
#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_Parse(json);
    cJSON *need = root ? cJSON_GetObjectItem(root, "gccp_need_interaction") : NULL;

    CHECK(need && cJSON_IsTrue(need), "pass3: re-pending (answers cleared)",
          "answers leaked into pass3");
    if (root)
        cJSON_Delete(root);
#else
    CHECK(strstr(json, "\"gccp_need_interaction\":1") != NULL,
          "pass3: re-pending (answers cleared)", "answers leaked");
#endif
}

/* 预确认轮断言（L-8, 0.1.21）：gccp_confirmed=1 且不带答案时不得再挂起——
 * 交互回调以 prefill 合成答案直达 confirm，本轮必须产出 plan。 */
static void pass4_check(const char *json)
{
#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_Parse(json);
    cJSON *need = root ? cJSON_GetObjectItem(root, "gccp_need_interaction") : NULL;
    cJSON *plan = root ? cJSON_GetObjectItem(root, "plan") : NULL;

    CHECK(!need || !cJSON_IsTrue(need), "pass4: no interaction pending (pre-confirmed)",
          "pre-confirmed round still pending");
    if (!plan || !cJSON_IsObject(plan)) {
        TEST_FAIL("pass4: plan generated (pre-confirmed)", "plan missing");
    } else {
        cJSON *nodes = cJSON_GetObjectItem(plan, "nodes");

        CHECK(nodes && cJSON_IsArray(nodes) && cJSON_GetArraySize(nodes) >= 1,
              "pass4: plan nodes non-empty", "plan nodes empty");
    }
    if (root)
        cJSON_Delete(root);
#else
    CHECK(strstr(json, "\"gccp_need_interaction\":1") == NULL,
          "pass4: no interaction pending (pre-confirmed)", "still pending");
    CHECK(strstr(json, "\"plan\"") != NULL, "pass4: plan generated (pre-confirmed)",
          "plan missing");
#endif
}

/* 跑一段：process → 断言 → 释放结果，返回 rc 供调用方判断是否继续。 */
static int pass_run(think_service_t *svc, const char *sess, const char *prompt,
                    const char *answers, int confirmed, const char *label,
                    void (*check)(const char *))
{
    think_process_result_t r = {0};
    int rc = think_service_process(svc, sess, prompt, answers, confirmed, &r);
    char name[64];

    snprintf(name, sizeof(name), "%s: rc==0", label);
    CHECK(rc == 0 && r.json, name, "process failed");
    if (rc == 0 && r.json)
        check(r.json);
    think_result_free(&r);
    return rc;
}

static void test_gccp_twopass(void)
{
    think_service_config_t cfg;
    const char *prompt = "为项目实现一个带登录、检索与报表的完整系统，并保证生产级可用";
    const char *sess = "test-session-1";
    const char *answers = "{\"endpoint\":\"交付可运行的完整系统与测试报告\","
                          "\"start\":\"已有 agentrt 底座与 llm 服务\","
                          "\"bottleneck\":\"需补齐登录与报表模块并做生产加固\","
                          "\"audience\":\"平台运维团队按验收标准验收\"}";
    think_service_t *svc;

    memset(&cfg, 0, sizeof(cfg));
    /* 本用例验证 GCCP 两段式交互，无外部 LLM。0.1.21 起 GRAD 在启用且无
     * LLM 时 fail-closed（C-19），故显式关闭 GRAD，走确定性规划链路。 */
    cfg.enabled = 0;
    cfg.process_timeout_ms = 30000;
    cfg.max_feedback_events = 64;

    svc = think_service_create(&cfg);
    if (!svc) {
        TEST_FAIL("gccp_twopass", "think_service_create failed");
        return;
    }
    if (!think_service_ready(svc)) {
        TEST_FAIL("gccp_twopass", "service not ready");
        think_service_destroy(svc);
        return;
    }

    pass_run(svc, sess, prompt, NULL, 0, "pass1", pass1_check);
    pass_run(svc, sess, prompt, answers, 0, "pass2", pass2_check);
    pass_run(svc, sess, prompt, NULL, 0, "pass3", pass3_check);
    pass_run(svc, sess, prompt, NULL, 1, "pass4", pass4_check);
    think_service_destroy(svc);
}

static void test_orch_slots(void)
{
    think_service_config_t cfg = {.process_timeout_ms = 500, .max_feedback_events = 64};
    think_service_t *svc = think_service_create(&cfg);
    const airy_orch_ops_t *ops = are_ops_get_orch();
    if (!svc || !ops || !ops->schedule_task || !ops->wait) {
        TEST_FAIL("orch_slots", "service or ops unavailable");
        think_service_destroy(svc);
        return;
    }
    for (int i = 0; i < 20; i++) {
        int id = ops->schedule_task("slot lifecycle", 0), rc = 0;
        if (id <= 0) { TEST_FAIL("orch_slots", "schedule failed"); break; }
        ops->cancel_task(id);
        (void)ops->wait(id, 1000, &rc);
    }
    int id = ops->schedule_task("destroy race", 0); if (id > 0) ops->cancel_task(id);
    think_service_destroy(svc);
    TEST_PASS("orch_slots");
}

/* 策略挂载（M5-4，与 think_d svc_prepare 同构）：本测试扮演 daemon
 * 角色——daemon_ipc_ops_init 装 IPC 面，此处装 GCCP 与 TC/MC/plan
 * 策略注表面（engine create 按契约 fail-fast 要求 TC/MC 载荷在场，
 * plan 缺席则引擎裸启动并告警 BAN-257）。
 * 未挂载（策略库缺席）时机制核静默旁路 GCCP，两段式语义不成立。 */
#ifdef AIRY_HAS_COGNITION_STRATEGY
static const airy_gccp_ops_t g_gccp_ops = {
    .probe = gccp_probe,
    .confirm = gccp_confirm,
    .step = gccp_step,
};
#endif

int main(void)
{
    printf("[SUITE] test_think_gccp_twopass\n");

    /* The atoms LLM adapter used by think_service reaches
     * svc_common/llm_d through the injected IPC ops table instead of
     * linking daemon symbols directly. This harness plays the daemon
     * role and installs the real svc_common implementation before the
     * service is exercised (idempotent). The "no external LLM" test
     * semantics are preserved by llm_d not running, so RPC calls fail
     * and fall back to the heuristic path. */
    (void)daemon_ipc_ops_init("test_think_gccp_twopass");

#ifdef AIRY_HAS_COGNITION_STRATEGY
    are_ops_set_gccp(&g_gccp_ops);
    are_ops_set_tc(cog_payload_tc());
    are_ops_set_mc(cog_payload_mc());
    are_ops_set_plan(cog_payload_plan());
#endif

    test_gccp_twopass();
    test_orch_slots();

#ifdef AIRY_HAS_COGNITION_STRATEGY
    are_ops_set_gccp(NULL);
    are_ops_set_tc(NULL);
    are_ops_set_mc(NULL);
    are_ops_set_plan(NULL);
#endif

    daemon_ipc_ops_cleanup();

    printf("\n[RESULT] %d/%d passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
