// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_input_trim.c
 * @brief 0.1.21 P0-2：llm_d 输入侧上下文裁剪回归。
 *
 * 覆盖六条边界：
 *   1. 未超预算零改动（字节级不动）
 *   2. 超窗丢最旧，前缀 system 原样保留
 *   3. 裁剪点对齐完整轮次（不把 tool 结果与 tool_calls 拆开）
 *   4. 尾部最少保留量优先于预算
 *   5. 纯 system 请求与未知窗口（预算 0）不裁剪
 *   6. 丢弃项析构一次且尾槽清零；预算解析优先级与 env 覆盖
 */

#include "input_trim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_count = 0;
static int fail_count = 0;

static void check_int(const char *name, long got, long want)
{
    test_count++;
    if (got != want) {
        printf("    FAIL: %s: got %ld, want %ld\n", name, got, want);
        fail_count++;
    }
}

static void check_true(const char *name, int cond)
{
    test_count++;
    if (!cond) {
        printf("    FAIL: %s\n", name);
        fail_count++;
    }
}

static void set_msg(llm_message_t *m, const char *role, const char *content, const char *calls)
{
    memset(m, 0, sizeof(*m));
    m->role = role;
    m->content = content;
    m->tool_calls_json = calls;
}

static char BIG_A[201];
static char BIG_B[201];

static size_t count_released;
static void counting_release(llm_message_t *m)
{
    count_released++;
    m->role = NULL;
    m->content = NULL;
}

/* 五条消息的典型会话：system / user / assistant(tool_calls) / tool / user。 */
static void build_dialog(llm_message_t *m)
{
    set_msg(&m[0], "system", "sys", NULL);
    set_msg(&m[1], "user", "u0", NULL);
    set_msg(&m[2], "assistant", "a0", "{\"name\":\"x\"}");
    set_msg(&m[3], "tool", BIG_A, NULL);
    set_msg(&m[4], "user", "u1", NULL);
    set_msg(&m[5], "assistant", "a1", "{\"name\":\"y\"}");
    set_msg(&m[6], "tool", BIG_B, NULL);
    set_msg(&m[7], "user", "u2", NULL);
}

int main(void)
{
    memset(BIG_A, 'a', sizeof(BIG_A) - 1);
    memset(BIG_B, 'b', sizeof(BIG_B) - 1);
    BIG_A[sizeof(BIG_A) - 1] = '\0';
    BIG_B[sizeof(BIG_B) - 1] = '\0';

    /* 1. 未超预算：零丢弃、槽位内容不动。 */
    {
        /* build_dialog 固定写 8 条，数组必须按 8 条分配；本用例只看前 4 条。 */
        llm_message_t m[8];
        build_dialog(m);
        size_t dropped = llm_trim_messages(m, 4, 100000, 2, NULL);
        check_int("under_budget_dropped", (long)dropped, 0);
        check_true("under_budget_role_kept", m[0].role && strcmp(m[0].role, "system") == 0);
        check_true("under_budget_tail_kept", m[3].content && strcmp(m[3].content, BIG_A) == 0);
    }

    /* 2/3. 超窗：system 保留、裁剪点对齐到 user，tool 与其 call 同进同出。 */
    {
        llm_message_t m[8];
        build_dialog(m);
        size_t dropped = llm_trim_messages(m, 8, 80, 1, NULL);
        check_int("aligned_dropped", (long)dropped, 3);
        check_int("aligned_kept", (long)(8 - dropped), 5);
        check_true("aligned_system_kept", strcmp(m[0].role, "system") == 0);
        check_true("aligned_start_user", strcmp(m[1].role, "user") == 0);
        check_true("aligned_call_kept", strcmp(m[2].role, "assistant") == 0 &&
                                            m[2].tool_calls_json != NULL);
        check_true("aligned_tool_kept", strcmp(m[3].role, "tool") == 0);
        check_true("aligned_tail_user", strcmp(m[4].role, "user") == 0 &&
                                            strcmp(m[4].content, "u2") == 0);
        check_true("aligned_tail_zeroed", m[5].role == NULL && m[5].content == NULL);
    }

    /* 4. 尾部最少保留量优先于预算：预算 1 也至少留 min_keep 条。 */
    {
        llm_message_t m[8];
        build_dialog(m);
        size_t dropped = llm_trim_messages(m, 8, 1, 3, NULL);
        check_true("min_keep_at_least_three", (long)(8 - dropped) >= 3);
        check_true("min_keep_system_first", m[0].role && strcmp(m[0].role, "system") == 0);
        check_true("min_keep_last_is_newest", m[8 - dropped - 1].content &&
                                                   strcmp(m[8 - dropped - 1].content, "u2") == 0);
    }

    /* 5. 纯 system / 预算 0：不裁剪。 */
    {
        llm_message_t m[3];
        set_msg(&m[0], "system", "s0", NULL);
        set_msg(&m[1], "system", "s1", NULL);
        set_msg(&m[2], "system", "s2", NULL);
        check_int("system_only_dropped", (long)llm_trim_messages(m, 3, 1, 1, NULL), 0);

        /* 同上：build_dialog 写 8 条，这里只把前 3 条交给预算 0 分支。 */
        llm_message_t d[8];
        build_dialog(d);
        check_int("zero_budget_dropped", (long)llm_trim_messages(d, 3, 0, 1, NULL), 0);
    }

    /* 6. 析构恰好一次且尾槽清零。 */
    {
        llm_message_t m[8];
        build_dialog(m);
        count_released = 0;
        size_t dropped = llm_trim_messages(m, 8, 80, 1, counting_release);
        check_true("release_once_per_dropped", count_released == dropped);
        check_true("tail_slots_zeroed", m[8 - 1].role == NULL && m[8 - 1].content == NULL);
    }

    /* 7. 预算解析：显式 env 优先；否则窗口 - 输出预留 - 安全余量。 */
    {
        llm_request_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.num_ctx = 0;
        cfg.max_tokens = 0;
        check_int("budget_provider_window", (long)llm_budget_tokens(&cfg, 8192), 6912);
        cfg.num_ctx = 4096;
        cfg.max_tokens = 2048;
        check_int("budget_request_window", (long)llm_budget_tokens(&cfg, 8192), 1792);
        cfg.num_ctx = 0;
        cfg.max_tokens = 0;
        check_int("budget_tiny_window", (long)llm_budget_tokens(&cfg, 100), 50);
        check_int("budget_unknown_window", (long)llm_budget_tokens(&cfg, 0), 0);
    }

    /* 8. 中文按码点估算：22 个汉字 = 66 字节，字节/4 只算 16 token，
     *    会漏判超窗；按码点应算 22 token 并触发裁剪。 */
    {
        const char *cjk = "这是一个用于验证中文分词估算偏低的测试字符串";
        llm_message_t m[3];
        set_msg(&m[0], "system", "s", NULL);
        set_msg(&m[1], "user", cjk, NULL);
        set_msg(&m[2], "user", cjk, NULL);
        size_t dropped = llm_trim_messages(m, 3, 50, 1, NULL);
        check_int("cjk_dropped", (long)dropped, 1);
        check_true("cjk_system_kept", m[0].role && strcmp(m[0].role, "system") == 0);
        check_true("cjk_tail_kept", m[1].content && strcmp(m[1].content, cjk) == 0);
    }

    printf("test_input_trim: %d checks, %d failed\n", test_count, fail_count);
    return fail_count == 0 ? 0 : 1;
}
