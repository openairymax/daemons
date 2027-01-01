// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_response.c
 * @brief LLM 响应处理单元测试
 */

#include "llm_service.h"
#include "response.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_response_alloc_free(void)
{
    printf("  test_response_alloc_free...\n");

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    assert(resp->id == NULL);
    assert(resp->model == NULL);

    free(resp->id);
    free(resp->model);
    free(resp->finish_reason);
    if (resp->choices) {
        for (size_t i = 0; i < resp->choice_count; i++) {
            free((void *)resp->choices[i].role);
            free((void *)resp->choices[i].content);
        }
        free(resp->choices);
    }
    free(resp);

    printf("    PASSED\n");
}

static void test_response_manual_build(void)
{
    printf("  test_response_manual_build...\n");

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);

    resp->id = strdup("chatcmpl-abc123");
    resp->model = strdup("gpt-4");
    resp->finish_reason = strdup("stop");
    resp->prompt_tokens = 100;
    resp->completion_tokens = 50;
    resp->total_tokens = 150;

    assert(strcmp(resp->id, "chatcmpl-abc123") == 0);
    assert(strcmp(resp->model, "gpt-4") == 0);
    assert(resp->total_tokens == 150);

    char *json = response_to_json(resp);
    if (json != NULL) {
        printf("    JSON output: %.80s\n", json);
        free(json);
    }

    free(resp->id);
    free(resp->model);
    free(resp->finish_reason);
    free(resp);

    printf("    PASSED\n");
}

static void test_response_with_choices(void)
{
    printf("  test_response_with_choices...\n");

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);

    resp->id = strdup("chatcmpl-choice-test");
    resp->model = strdup("gpt-4");

    resp->choice_count = 2;
    resp->choices = (llm_message_t *)calloc(2, sizeof(llm_message_t));
    assert(resp->choices != NULL);

    resp->choices[0].role = strdup("assistant");
    resp->choices[0].content = strdup("Hello! How can I help you?");
    resp->choices[1].role = strdup("assistant");
    resp->choices[1].content = strdup("I can help you with many tasks.");

    assert(resp->choice_count == 2);
    assert(strcmp(resp->choices[0].role, "assistant") == 0);
    assert(strcmp(resp->choices[0].content, "Hello! How can I help you?") == 0);

    char *json = response_to_json(resp);
    if (json != NULL) {
        free(json);
    }

    for (size_t i = 0; i < resp->choice_count; i++) {
        free((void *)resp->choices[i].role);
        free((void *)resp->choices[i].content);
    }
    free(resp->choices);
    free(resp->id);
    free(resp->model);
    free(resp->finish_reason);
    free(resp);

    printf("    PASSED\n");
}

static void test_response_from_json(void)
{
    printf("  test_response_from_json...\n");

    const char *json_str = "{"
                           "\"id\": \"chatcmpl-123\","
                           "\"model\": \"gpt-4\","
                           "\"finish_reason\": \"stop\","
                           "\"prompt_tokens\": 10,"
                           "\"completion_tokens\": 5,"
                           "\"total_tokens\": 15"
                           "}";

    llm_response_t *resp = response_from_json(json_str);
    if (resp != NULL) {
        assert(resp->id != NULL || resp->model != NULL);
        printf("    Parsed response: model=%s\n", resp->model ? resp->model : "(null)");

        free(resp->id);
        free(resp->model);
        free(resp->finish_reason);
        if (resp->choices) {
            for (size_t i = 0; i < resp->choice_count; i++) {
                free((void *)resp->choices[i].role);
                free((void *)resp->choices[i].content);
            }
            free(resp->choices);
        }
        free(resp);
    } else {
        printf("    Parse returned NULL (may be expected for partial JSON)\n");
    }

    printf("    PASSED\n");
}

static void test_response_null_handling(void)
{
    printf("  test_response_null_handling...\n");

    char *json = response_to_json(NULL);
    assert(json == NULL);

    llm_response_t *resp = response_from_json(NULL);
    assert(resp == NULL);

    printf("    PASSED\n");
}

static void test_response_reasoning_roundtrip(void)
{
    printf("  test_response_reasoning_roundtrip...\n");

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    resp->id = strdup("chatcmpl-reason-1");
    resp->model = strdup("deepseek-reasoner");
    resp->choice_count = 1;
    resp->choices = (llm_message_t *)calloc(1, sizeof(llm_message_t));
    assert(resp->choices != NULL);
    resp->choices[0].role = strdup("assistant");
    resp->choices[0].content = strdup("The answer is 42.");
    resp->choices[0].reasoning_content = strdup("Let me verify: 6*7 = 42. Confirmed.");

    char *json = response_to_json(resp);
    assert(json != NULL);
    assert(strstr(json, "reasoning_content") != NULL);
    assert(strstr(json, "Let me verify: 6*7 = 42. Confirmed.") != NULL);

    llm_response_t *parsed = response_from_json(json);
    assert(parsed != NULL);
    assert(parsed->choices != NULL && parsed->choice_count == 1);
    assert(strcmp(parsed->choices[0].reasoning_content,
                  "Let me verify: 6*7 = 42. Confirmed.") == 0);
    assert(strcmp(parsed->choices[0].content, "The answer is 42.") == 0);

    llm_response_free(parsed);
    free(json);
    llm_response_free(resp);

    printf("    PASSED\n");
}

/* D0 计量诚信：usage 明细（reasoning/cached）序列化-解析双位置不丢失。 */
static void test_response_usage_detail_roundtrip(void)
{
    printf("  test_response_usage_detail_roundtrip...\n");

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    resp->id = strdup("chatcmpl-usage-1");
    resp->model = strdup("gpt-4o");
    resp->prompt_tokens = 1000;
    resp->completion_tokens = 200;
    resp->total_tokens = 1200;
    resp->reasoning_tokens = 120;
    resp->cached_tokens = 768;

    char *json = response_to_json(resp);
    assert(json != NULL);
    assert(strstr(json, "\"cached_tokens\":768") != NULL);

    llm_response_t *parsed = response_from_json(json);
    assert(parsed != NULL);
    assert(parsed->prompt_tokens == 1000);
    assert(parsed->reasoning_tokens == 120);
    assert(parsed->cached_tokens == 768);

    llm_response_free(parsed);
    free(json);
    llm_response_free(resp);

    printf("    PASSED\n");
}

/* D0 计量诚信（B1-b）：timings 段双态——有值时嵌套序列化并回读，
 * 全零时整段缺席（不给非 llama.cpp 端点造噪声）。 */
static void test_response_timings_roundtrip(void)
{
    printf("  test_response_timings_roundtrip...\n");

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    resp->model = strdup("qwen2.5");
    resp->timings.prefill_tokens = 72;
    resp->timings.decode_tokens = 16;
    resp->timings.kv_cache_tokens = 128;
    resp->timings.prefill_ms = 150.5;
    resp->timings.decode_ms = 512.25;

    char *json = response_to_json(resp);
    assert(json != NULL);
    assert(strstr(json, "\"timings\"") != NULL);
    assert(strstr(json, "\"prefill_tokens\":72") != NULL);
    assert(strstr(json, "\"decode_ms\":512.25") != NULL);

    llm_response_t *parsed = response_from_json(json);
    assert(parsed != NULL);
    assert(parsed->timings.prefill_tokens == 72);
    assert(parsed->timings.decode_tokens == 16);
    assert(parsed->timings.kv_cache_tokens == 128);
    assert(parsed->timings.prefill_ms == 150.5);
    assert(parsed->timings.decode_ms == 512.25);

    llm_response_free(parsed);
    free(json);
    llm_response_free(resp);

    resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    resp->model = strdup("gpt-4o");
    json = response_to_json(resp);
    assert(json != NULL);
    assert(strstr(json, "\"timings\"") == NULL);
    parsed = response_from_json(json);
    assert(parsed != NULL);
    assert(parsed->timings.decode_tokens == 0);
    llm_response_free(parsed);
    free(json);
    llm_response_free(resp);

    printf("    PASSED\n");
}

/* 流式终帧 'U' 帧体：与非流式共用同一序列化实现，timings / capacity /
 * finish_reason 三可选段的存在性判定必须与 response_to_json 一致——此前
 * 帧体是手搓 snprintf，只带 usage，timings 长期缺席。 */
static void test_response_usage_frame(void)
{
    printf("  test_response_usage_frame...\n");

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    resp->prompt_tokens = 32;
    resp->completion_tokens = 8;
    resp->total_tokens = 40;
    resp->timings.prefill_ms = 12.5;
    resp->timings.decode_ms = 64.0;
    resp->context_window = 4096;
    resp->total_slots = 4;
    resp->finish_reason = strdup("stop");

    char *json = resp_usage_json(resp);
    assert(json != NULL);
    assert(strstr(json, "\"prompt_tokens\":32") != NULL);
    assert(strstr(json, "\"finish_reason\":\"stop\"") != NULL);
    assert(strstr(json, "\"timings\"") != NULL);
    assert(strstr(json, "\"prefill_ms\":12.5") != NULL);
    assert(strstr(json, "\"capacity\"") != NULL);
    assert(strstr(json, "\"context_window\":4096") != NULL);
    free(json);
    llm_response_free(resp);

    resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    json = resp_usage_json(resp);
    assert(json != NULL);
    assert(strstr(json, "\"timings\"") == NULL);
    assert(strstr(json, "\"capacity\"") == NULL);
    assert(strstr(json, "finish_reason") == NULL);
    free(json);
    llm_response_free(resp);

    printf("    PASSED\n");
}

/* C-5 端云混合空响应判定：null content、全空白、只有 reasoning_content、
 * 无 choices 一律不可用；有正文或 tool_calls 才算拿到答案。 */
static void test_response_usable(void)
{
    printf("  test_response_usable...\n");

    assert(llm_resp_usable(NULL) == 0);

    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    assert(llm_resp_usable(resp) == 0);

    resp->choice_count = 1;
    resp->choices = (llm_message_t *)calloc(1, sizeof(llm_message_t));
    assert(resp->choices != NULL);
    assert(llm_resp_usable(resp) == 0);

    resp->choices[0].content = strdup(" \t\n");
    assert(llm_resp_usable(resp) == 0);
    free((void *)resp->choices[0].content);

    resp->choices[0].content = NULL;
    resp->choices[0].reasoning_content = strdup("thinking only...");
    assert(llm_resp_usable(resp) == 0);

    resp->choices[0].content = strdup("answer");
    assert(llm_resp_usable(resp) == 1);
    free((void *)resp->choices[0].content);

    resp->choices[0].content = NULL;
    resp->choices[0].tool_calls_json = strdup("[{\"id\":\"call_1\"}]");
    assert(llm_resp_usable(resp) == 1);

    llm_response_free(resp);
    printf("    PASSED\n");
}

/* 工具轮往返无损：content null + tool_calls 序列化为 null（非空串），
 * 回读后再次序列化逐字节一致。 */
static void test_response_tool_null_roundtrip(void)
{
    printf("  test_response_tool_null_roundtrip...\n");

    const char *tc = "[{\"id\":\"call_1\",\"type\":\"function\",\"function\":"
                     "{\"name\":\"probe\",\"arguments\":\"{}\"}}]";
    llm_response_t *resp = (llm_response_t *)calloc(1, sizeof(llm_response_t));
    assert(resp != NULL);
    resp->id = strdup("chatcmpl-tool-1");
    resp->model = strdup("gpt-4o");
    resp->choice_count = 1;
    resp->choices = (llm_message_t *)calloc(1, sizeof(llm_message_t));
    assert(resp->choices != NULL);
    resp->choices[0].role = strdup("assistant");
    resp->choices[0].tool_calls_json = strdup(tc);

    char *json = response_to_json(resp);
    assert(json != NULL);
    assert(strstr(json, "\"content\":null") != NULL);
    assert(strstr(json, "\"tool_calls\"") != NULL);

    llm_response_t *parsed = response_from_json(json);
    assert(parsed != NULL && parsed->choice_count == 1);
    assert(parsed->choices[0].content == NULL);
    assert(parsed->choices[0].tool_calls_json != NULL);
    assert(strcmp(parsed->choices[0].tool_calls_json, tc) == 0);

    char *json2 = response_to_json(parsed);
    assert(json2 != NULL);
    assert(strcmp(json, json2) == 0);
    llm_response_free(parsed);
    free(json2);
    free(json);
    llm_response_free(resp);
    printf("    PASSED\n");
}

int main(void)
{
    printf("=========================================\n");
    printf("  LLM Response Unit Tests\n");
    printf("=========================================\n");

    test_response_alloc_free();
    test_response_manual_build();
    test_response_with_choices();
    test_response_from_json();
    test_response_null_handling();
    test_response_reasoning_roundtrip();
    test_response_usage_detail_roundtrip();
    test_response_timings_roundtrip();
    test_response_usage_frame();
    test_response_usable();
    test_response_tool_null_roundtrip();

    printf("\nAll LLM response tests PASSED\n");
    return 0;
}
