/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cache_get.c
 * @brief 语义缓存查询路径：L0 精确命中、L1 语义命中、命中记账与结果回填。
 */

#include "cache_int.h"
#include "airy_memory.h"
#include "error.h"
#include "platform.h"

#include <string.h>

/* get 的四路输出参数：集中装载后整体传递，避免每个子件重复展开。 */
typedef struct {
    int *hit;
    double *score;
    char **cache_id;
    char **response;
} cache_out_t;

static void cache_out(cache_out_t *out, int hit, double score, const cache_entry_t *e)
{
    if (out->hit)
        *out->hit = hit;
    if (out->score)
        *out->score = score;
    if (out->cache_id)
        *out->cache_id = e ? AIRY_STRDUP(e->cache_id) : NULL;
    if (out->response)
        *out->response = e ? AIRY_STRDUP(e->response) : NULL;
}

/* 命中记账 + 结果回填：精确层与语义层共用，防止两处计数漂移。 */
static void cache_hit(mem_cache_t *cache, cache_entry_t *e, double score,
                      uint64_t now, cache_out_t *out)
{
    e->access_count++;
    e->last_access = now;
    cache->hits++;
    cache_out(out, 1, score, e);
}

enum { CACHE_MISS, CACHE_STALE, CACHE_FOUND };

/* 精确层：未命中给 CACHE_MISS；命中但过期则就地摘链给 CACHE_STALE。 */
static int cache_l0(mem_cache_t *cache, const char *key, uint64_t now,
                    cache_entry_t **out)
{
    cache_entry_t *e = entry_find_exact(cache, key);

    if (!e)
        return CACHE_MISS;
    if (entry_expired(e, now)) {
        cache->evictions++;
        cache_unlink(cache, e);
        return CACHE_STALE;
    }
    *out = e;
    return CACHE_FOUND;
}

/* 语义层：只在同作用域、同模型、未过期条目里取最高分；他作用域条目整体
 * 不可见（旧条目只对缺省作用域的请求可见），避免换版后旧结果被语义命中
 * （N-6）。过期条目留给 cache_evict 统一清理，不在此摘链。 */
static cache_entry_t *cache_l1(mem_cache_t *cache, const char *text,
                               const char *model_id, const char *cache_ns,
                               uint64_t now, double thr, double *out_score)
{
    const char *ns = (cache_ns && cache_ns[0]) ? cache_ns : "";
    cache_entry_t *best_e = NULL;
    double best = 0.0;

    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        for (cache_entry_t *cur = cache->buckets[i]; cur; cur = cur->next) {
            double s;

            if (strcmp(cur->model_id, model_id) != 0 || strcmp(cur->cache_ns, ns) != 0 ||
                entry_expired(cur, now))
                continue;
            s = cache_sem_score(text, cur->text);
            if (s > best) {
                best = s;
                best_e = cur;
            }
        }
    }
    if (!best_e || best < thr)
        return NULL;
    *out_score = best;
    return best_e;
}

/* 查询唯一实现：L0 精确键与 L1 语义层均按同一作用域判定（N-6）。 */
static int cache_get_impl(mem_cache_t *cache, const char *text, const char *model_id,
                          const char *cache_ns, double threshold, int *out_hit,
                          double *out_score, char **out_cache_id, char **out_response)
{
    cache_out_t out = {out_hit, out_score, out_cache_id, out_response};
    char exact_key[SHA256_HEX + 1];
    cache_entry_t *e = NULL;
    uint64_t now;
    double thr;
    double score = 0.0;
    int state;

    cache_out(&out, 0, 0.0, NULL);
    if (!cache || !text || !model_id) {
        if (cache)
            cache->misses++;
        return AIRY_ERR_INVALID_PARAM;
    }

    now = airy_time_ns();
    thr = threshold > 0.0 && threshold <= 1.0 ? threshold : cache->semantic_threshold;

    if (cache_key_build(text, model_id, cache_ns, exact_key) != AIRY_SUCCESS)
        return AIRY_ERR_OUT_OF_MEMORY;

    state = cache_l0(cache, exact_key, now, &e);
    if (state == CACHE_FOUND) {
        cache_hit(cache, e, 1.0, now, &out);
        return AIRY_SUCCESS;
    }
    if (state == CACHE_STALE) {
        cache->misses++;
        return AIRY_SUCCESS;
    }

    e = cache_l1(cache, text, model_id, cache_ns, now, thr, &score);
    if (!e) {
        cache->misses++;
        return AIRY_SUCCESS;
    }
    cache_hit(cache, e, score, now, &out);
    return AIRY_SUCCESS;
}

int mem_cache_get(mem_cache_t *cache, const char *text, const char *model_id,
                  double threshold, int *out_hit, double *out_score,
                  char **out_cache_id, char **out_response)
{
    return cache_get_impl(cache, text, model_id, NULL, threshold, out_hit, out_score,
                          out_cache_id, out_response);
}

int mem_cache_getns(mem_cache_t *cache, const char *text, const char *model_id,
                    const char *cache_ns, double threshold, int *out_hit,
                    double *out_score, char **out_cache_id, char **out_response)
{
    return cache_get_impl(cache, text, model_id, cache_ns, threshold, out_hit, out_score,
                          out_cache_id, out_response);
}
