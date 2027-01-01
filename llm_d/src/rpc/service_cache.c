// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_cache.c
 * @brief llm_d rpc 域·两级响应缓存的键构造与读写实现。
 *
 * 拆分自 service_request.c（G24 单文件行数收敛）：请求编排只保留"先查后
 * 写"的顺序，键格式、作用域指纹与命中回填全部收在本件，避免同一约束在
 * 同步/流式两条路径上各写一遍。
 */

#include "service_cache.h"

#include "airy_memory.h"
#include "response.h"
#include "semantic_cache.h"
#include "svc_logger.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} strbuf_t;

static int sb_need(strbuf_t *b, size_t n)
{
    if (b->len + n + 1 <= b->cap) {
        return 0;
    }
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + n + 1) {
        cap *= 2;
    }
    char *nb = (char *)AIRY_REALLOC(b->buf, cap);
    if (!nb) {
        return -1;
    }
    b->buf = nb;
    b->cap = cap;
    return 0;
}

static int sb_str(strbuf_t *b, const char *s)
{
    if (!s) {
        s = "-";
    }
    size_t n = strlen(s);
    if (sb_need(b, n + 32) != 0) {
        return -1;
    }
    int w = snprintf(b->buf + b->len, b->cap - b->len, "%zu:%s|", n, s);
    if (w < 0) {
        return -1;
    }
    b->len += (size_t)w;
    return 0;
}

static int sb_key(strbuf_t *b, const char *k, long long v)
{
    char tmp[96];
    int n = snprintf(tmp, sizeof(tmp), "%s=%lld|", k, v);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return -1;
    }
    return sb_str(b, tmp);
}

static int sb_flt(strbuf_t *b, const char *k, float f)
{
    union {
        float f;
        uint32_t u;
    } u = {f};
    return sb_key(b, k, (long long)u.u);
}

static int sb_dbl(strbuf_t *b, const char *k, double d)
{
    union {
        double d;
        uint64_t u;
    } u = {d};
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%s=%016llx|", k, (unsigned long long)u.u);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return -1;
    }
    return sb_str(b, tmp);
}

static int sb_msg(strbuf_t *b, const llm_message_t *m)
{
    if (sb_str(b, m->role) != 0 || sb_str(b, m->content) != 0 ||
        sb_str(b, m->reasoning_content) != 0 || sb_str(b, m->tool_call_id) != 0 ||
        sb_str(b, m->tool_calls_json) != 0) {
        return -1;
    }
    return 0;
}

static int sb_messages(strbuf_t *b, const llm_request_config_t *m)
{
    for (size_t i = 0; i < m->message_count; ++i) {
        if (sb_msg(b, &m->messages[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

static int sb_core_params(strbuf_t *b, const llm_request_config_t *m)
{
    if (sb_str(b, m->tools_json) != 0 || sb_key(b, "max", m->max_tokens) != 0 ||
        sb_key(b, "tset", m->temperature_set ? 1 : 0) != 0 ||
        sb_flt(b, "temp", m->temperature) != 0 ||
        sb_flt(b, "top_p", m->top_p) != 0) {
        return -1;
    }
    return 0;
}

static int sb_ext_params(strbuf_t *b, const llm_request_config_t *m)
{
    if (sb_dbl(b, "pp", m->presence_penalty) != 0 ||
        sb_dbl(b, "fp", m->frequency_penalty) != 0 ||
        sb_key(b, "seed", m->seed) != 0 ||
        sb_key(b, "rf", m->response_format) != 0 ||
        sb_key(b, "ctx", m->num_ctx) != 0 || sb_str(b, m->grammar) != 0) {
        return -1;
    }
    return 0;
}

static int sb_think_params(strbuf_t *b, const llm_request_config_t *m)
{
    if (sb_key(b, "thset", m->thinking_set ? 1 : 0) != 0 ||
        sb_key(b, "think", m->enable_thinking ? 1 : 0) != 0 ||
        sb_key(b, "thbud", m->thinking_budget) != 0 ||
        sb_key(b, "stream", m->stream) != 0 ||
        sb_key(b, "cache", m->cacheable) != 0 ||
        sb_key(b, "stops", (long long)m->stop_count) != 0) {
        return -1;
    }
    return 0;
}

static int sb_stop_list(strbuf_t *b, const llm_request_config_t *m)
{
    for (size_t i = 0; i < m->stop_count; ++i) {
        if (sb_str(b, m->stop[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

char *svc_cache_text(const llm_request_config_t *manager)
{
    if (!manager || (manager->message_count > 0 && !manager->messages) ||
        (manager->stop_count > 0 && !manager->stop)) {
        return NULL;
    }
    strbuf_t b = {0};
    if (sb_str(&b, "v2") != 0 || sb_key(&b, "n", (long long)manager->message_count) != 0) {
        goto fail;
    }
    if (sb_messages(&b, manager) != 0 || sb_core_params(&b, manager) != 0 ||
        sb_ext_params(&b, manager) != 0 || sb_think_params(&b, manager) != 0 ||
        sb_stop_list(&b, manager) != 0) {
        goto fail;
    }
    return b.buf;
fail:
    AIRY_FREE(b.buf);
    return NULL;
}

char *svc_cache_key(const char *model, const char *ns, const char *text)
{
    if (!model || !text) {
        return NULL;
    }

    const char *scope = (ns && ns[0]) ? ns : "";
    size_t len = strlen(model) + 1 + strlen(scope) + 1 + strlen(text) + 1;
    char *key = (char *)AIRY_MALLOC(len);
    if (!key) {
        return NULL;
    }

    snprintf(key, len, "%s|%s|%s", model, scope, text);
    return key;
}

/* 语义缓存作用域指纹（N-6）：请求级采样参数的唯一格式化点，读写两侧同源。
 * 未声明的项记 -1000（千分位），与显式 0 区分（沿用 temperature_set /
 * top_p>0 语义）。按千分位整数格式化：不依赖 LC_NUMERIC 小数点，且长度
 * 有界，不会把不同参数截断成同一指纹。
 * 模型级默认采样参数不在此列，其变更须 bump 契约版本或靠 TTL 收敛。 */
void svc_cache_hint(const llm_request_config_t *manager, char *buf, size_t size)
{
    long temp = (manager && manager->temperature_set) ? (long)(manager->temperature * 1000.0f)
                                                     : -1000L;
    long top_p = (manager && manager->top_p > 0.0f) ? (long)(manager->top_p * 1000.0f) : -1000L;
    snprintf(buf, size, "t=%ld;p=%ld", temp, top_p);
}

int svc_cache_get(cache_t *cache, const char *key, const char *text, const char *model,
                  const char *ns_hint, int cacheable, llm_response_t **out_response)
{
    if (!cache || !key || !text || !model || !out_response) {
        SVC_LOG_ERROR("svc_cache_get: NULL parameter (cache=%p, key=%p, text=%p, model=%p, out=%p)",
                      (const void *)cache, (const void *)key, (const void *)text,
                      (const void *)model, (const void *)out_response);
        return 0;
    }

    if (!cacheable) {
        return 0;
    }

    char *cached_json = NULL;
    if (cache_get_string(cache, key, &cached_json) == 1 && cached_json) {
        llm_response_t *local_resp = response_from_json(cached_json);
        if (local_resp) {
            AIRY_FREE(cached_json);
            *out_response = local_resp;
            SVC_LOG_DEBUG("L0 cache hit");
            return 1;
        }
        SVC_LOG_WARN("L0 cached response unparsable, falling back to semantic cache");
    }
    AIRY_FREE(cached_json);

    char *sem_json = NULL;
    if (llm_semantic_cache_fetch(text, model, ns_hint, &sem_json) != 1 || !sem_json) {
        AIRY_FREE(sem_json);
        return 0;
    }

    llm_response_t *sem_resp = response_from_json(sem_json);
    if (sem_resp) {
        cache_put_string(cache, key, sem_json);
        *out_response = sem_resp;
        SVC_LOG_DEBUG("L1 semantic cache hit (promoted to L0)");
    }
    AIRY_FREE(sem_json);
    return sem_resp ? 1 : 0;
}

void svc_cache_put(cache_t *cache, const char *key, const char *text, const char *model,
                   const char *ns_hint, llm_response_t *resp, int cacheable)
{
    if (!cache || !key || !text || !model || !resp) {
        return;
    }
    if (!cacheable) {
        return;
    }

    char *resp_json = response_to_json(resp);
    if (!resp_json) {
        return;
    }

    cache_put_string(cache, key, resp_json);
    llm_semantic_cache_save(text, model, ns_hint, resp_json);
    AIRY_FREE(resp_json);
}
