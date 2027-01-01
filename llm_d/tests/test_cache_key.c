// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_cache_key.c
 * @brief B7-07：llm_d 缓存键覆盖全部影响输出的字段且随实际模型变化。
 */

#include "cache_common.h"
#include "service_cache.h"
#include "airy_memory.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void base_req(llm_request_config_t *cfg, llm_message_t msgs[2])
{
    memset(cfg, 0, sizeof(*cfg));
    memset(msgs, 0, sizeof(llm_message_t) * 2);
    msgs[0].role = "system";
    msgs[0].content = "be concise";
    msgs[1].role = "user";
    msgs[1].content = "hello";
    cfg->model = "logical-model";
    cfg->messages = msgs;
    cfg->message_count = 2;
    cfg->max_tokens = 128;
    cfg->temperature = 0.7f;
    cfg->temperature_set = true;
    cfg->top_p = 0.9f;
    cfg->tools_json = "[{\"name\":\"read\"}]";
    cfg->seed = 7;
}

static void test_text_covers_fields(void)
{
    printf("  test_text_covers_fields...\n");
    llm_request_config_t a, b;
    llm_message_t am[2], bm[2];
    base_req(&a, am);
    base_req(&b, bm);
    char *ta = svc_cache_text(&a);
    char *tb = svc_cache_text(&b);
    assert(ta && tb && strcmp(ta, tb) == 0);

    b.tools_json = "[{\"name\":\"write\"}]";
    char *t1 = svc_cache_text(&b);
    assert(t1 && strcmp(ta, t1) != 0);
    AIRY_FREE(t1);
    b.tools_json = "[{\"name\":\"read\"}]";

    b.seed = 8;
    t1 = svc_cache_text(&b);
    assert(t1 && strcmp(ta, t1) != 0);
    AIRY_FREE(t1);
    b.seed = 7;

    b.max_tokens = 256;
    t1 = svc_cache_text(&b);
    assert(t1 && strcmp(ta, t1) != 0);
    AIRY_FREE(t1);
    b.max_tokens = 128;

    b.temperature = 0.8f;
    t1 = svc_cache_text(&b);
    assert(t1 && strcmp(ta, t1) != 0);
    AIRY_FREE(t1);
    b.temperature = 0.7f;

    bm[1].tool_calls_json = "[{\"id\":\"c1\"}]";
    t1 = svc_cache_text(&b);
    assert(t1 && strcmp(ta, t1) != 0);
    AIRY_FREE(t1);
    bm[1].tool_calls_json = NULL;

    const char *stops[1] = {"END"};
    b.stop = stops;
    b.stop_count = 1;
    t1 = svc_cache_text(&b);
    assert(t1 && strcmp(ta, t1) != 0);
    AIRY_FREE(t1);
    b.stop = NULL;
    b.stop_count = 0;

    b.grammar = "root ::= \"x\"";
    t1 = svc_cache_text(&b);
    assert(t1 && strcmp(ta, t1) != 0);
    AIRY_FREE(t1);

    AIRY_FREE(ta);
    AIRY_FREE(tb);
    printf("    PASSED\n");
}

static void test_key_model_and_scope(void)
{
    printf("  test_key_model_and_scope...\n");
    llm_request_config_t cfg;
    llm_message_t msgs[2];
    base_req(&cfg, msgs);
    char *text = svc_cache_text(&cfg);
    assert(text != NULL);
    char *k1 = svc_cache_key("primary", "t=700;p=900", text);
    char *k2 = svc_cache_key("fallback", "t=700;p=900", text);
    char *k3 = svc_cache_key("primary", "t=1000;p=900", text);
    assert(k1 && k2 && k3);
    assert(strcmp(k1, k2) != 0);
    assert(strcmp(k1, k3) != 0);
    assert(svc_cache_key(NULL, "ns", text) == NULL);
    assert(svc_cache_key("m", "ns", NULL) == NULL);

    cache_t cache = cache_create_string_cache(16, 60);
    assert(cache != NULL);
    char *out = NULL;
    cache_put_string(cache, k1, "{\"ok\":1}");
    assert(cache_get_string(cache, k2, &out) == 0);
    assert(out == NULL);
    assert(cache_get_string(cache, k1, &out) == 1);
    assert(out && strcmp(out, "{\"ok\":1}") == 0);
    AIRY_FREE(out);
    cache_destroy(cache);
    AIRY_FREE(k1);
    AIRY_FREE(k2);
    AIRY_FREE(k3);
    AIRY_FREE(text);
    printf("    PASSED\n");
}

static void test_missing_fields_rejected(void)
{
    printf("  test_missing_fields_rejected...\n");
    assert(svc_cache_text(NULL) == NULL);
    llm_request_config_t cfg;
    llm_message_t msgs[2];
    base_req(&cfg, msgs);
    cfg.messages = NULL;
    assert(svc_cache_text(&cfg) == NULL);
    base_req(&cfg, msgs);
    cfg.stop_count = 1;
    cfg.stop = NULL;
    assert(svc_cache_text(&cfg) == NULL);
    printf("    PASSED\n");
}

int main(void)
{
    printf("=== LLM cache key tests ===\n");
    test_text_covers_fields();
    test_key_model_and_scope();
    test_missing_fields_rejected();
    printf("ALL PASSED\n");
    return 0;
}
