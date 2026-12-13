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

#include <stdio.h>
#include <string.h>

char *svc_cache_text(const llm_request_config_t *manager)
{
    if (!manager) {
        return NULL;
    }

    size_t len = 1;
    for (size_t i = 0; i < manager->message_count; ++i) {
        const char *role = manager->messages[i].role ? manager->messages[i].role : "";
        const char *content = manager->messages[i].content ? manager->messages[i].content : "";
        const char *reasoning =
            manager->messages[i].reasoning_content ? manager->messages[i].reasoning_content : "";
        len += strlen(role) + 1 + strlen(content) + 1 + strlen(reasoning) + 1;
    }

    char *text = (char *)AIRY_MALLOC(len);
    if (!text) {
        return NULL;
    }

    size_t pos = 0;
    for (size_t i = 0; i < manager->message_count; ++i) {
        const char *role = manager->messages[i].role ? manager->messages[i].role : "";
        const char *content = manager->messages[i].content ? manager->messages[i].content : "";
        const char *reasoning =
            manager->messages[i].reasoning_content ? manager->messages[i].reasoning_content : "";

        int written = snprintf(text + pos, len - pos, "%s:%s:%s|", role, content, reasoning);
        if (written < 0 || (size_t)written >= len - pos) {
            pos = len - 1;
            break;
        }
        pos += (size_t)written;
    }

    text[pos < len ? pos : len - 1] = '\0';
    return text;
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

int svc_cache_get(llm_service_t *svc, const char *key, const char *text, const char *model,
                  const char *ns_hint, int cacheable, llm_response_t **out_response)
{
    if (!svc || !key || !text || !model || !out_response) {
        SVC_LOG_ERROR("svc_cache_get: NULL parameter (svc=%p, key=%p, text=%p, model=%p, out=%p)",
                      (const void *)svc, (const void *)key, (const void *)text, (const void *)model,
                      (const void *)out_response);
        return 0;
    }

    if (!cacheable) {
        return 0;
    }

    char *cached_json = NULL;
    if (cache_get_string(svc->cache, key, &cached_json) == 1 && cached_json) {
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
        cache_put_string(svc->cache, key, sem_json);
        *out_response = sem_resp;
        SVC_LOG_DEBUG("L1 semantic cache hit (promoted to L0)");
    }
    AIRY_FREE(sem_json);
    return sem_resp ? 1 : 0;
}

void svc_cache_put(llm_service_t *svc, const char *key, const char *text, const char *model,
                   const char *ns_hint, llm_response_t *resp, int cacheable)
{
    if (!svc || !key || !text || !model || !resp) {
        return;
    }
    if (!cacheable) {
        return;
    }

    char *resp_json = response_to_json(resp);
    if (!resp_json) {
        return;
    }

    cache_put_string(svc->cache, key, resp_json);
    llm_semantic_cache_save(text, model, ns_hint, resp_json);
    AIRY_FREE(resp_json);
}
