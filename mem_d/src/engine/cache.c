/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cache.c
 * @brief 语义缓存核心：条目表、生命周期、淘汰、键派生、写入与删除。
 *
 * 存储：自包含哈希表（exact_key 链地址法），无外部存储依赖，
 * 与 mem_d records 引擎解耦（缓存为易失层，重启可重建）。
 * 淘汰：TTL 过期优先，其次按 access_count 升序 / last_access 最旧（LRU）。
 * 查询、摘要、相似度与准入分别见 cache_get.c / cache_sha.c / cache_sem.c /
 * cache_admit.c。
 */

#include "cache_int.h"
#include "airy_memory.h"
#include "error.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t cache_hash64(const char *s)
{
    uint64_t h = 1469598103934665603ULL; /* FNV-1a */
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

cache_entry_t *entry_find_exact(mem_cache_t *cache, const char *exact_key)
{
    uint64_t h = cache_hash64(exact_key) % CACHE_HASH_BUCKETS;
    for (cache_entry_t *e = cache->buckets[h]; e; e = e->next) {
        if (strcmp(e->exact_key, exact_key) == 0)
            return e;
    }
    return NULL;
}

/* ─── 生命周期 ─────────────────────────────────────────────────────────── */

mem_cache_t *mem_cache_create(size_t max_entries, size_t max_bytes,
                              uint64_t default_ttl_ms, double semantic_threshold)
{
    mem_cache_t *cache = AIRY_CALLOC(1, sizeof(mem_cache_t));
    if (!cache)
        return NULL;
    cache->max_entries = max_entries > 0 ? max_entries : DEFAULT_MAX_ENTRIES;
    cache->max_bytes = max_bytes > 0 ? max_bytes : DEFAULT_MAX_BYTES;
    cache->default_ttl_ms = default_ttl_ms;
    cache->semantic_threshold = semantic_threshold > 0.0 && semantic_threshold <= 1.0
                                    ? semantic_threshold
                                    : DEFAULT_THRESHOLD;
    cache->seq = 0;
    /* 一次性播种 rand()（cache_id_gen 使用），避免进程内全部 cache_id 可预测 */
    {
        static int seeded;
        if (!seeded) {
            srand((unsigned int)(airy_time_ns() ^ (uint64_t)(uintptr_t)cache));
            seeded = 1;
        }
    }
    return cache;
}

void mem_cache_destroy(mem_cache_t *cache)
{
    if (!cache)
        return;
    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        cache_entry_t *e = cache->buckets[i];
        while (e) {
            cache_entry_t *next = e->next;
            AIRY_FREE(e->text);
            AIRY_FREE(e->response);
            AIRY_FREE(e->model_id);
            AIRY_FREE(e->cache_ns);
            AIRY_FREE(e);
            e = next;
        }
    }
    AIRY_FREE(cache);
}

void entry_unlink(mem_cache_t *cache, cache_entry_t *prev, cache_entry_t *e)
{
    uint64_t h = cache_hash64(e->exact_key) % CACHE_HASH_BUCKETS;
    if (prev)
        prev->next = e->next;
    else
        cache->buckets[h] = e->next;
    cache->bytes -= e->bytes;
    cache->count--;
    AIRY_FREE(e->text);
    AIRY_FREE(e->response);
    AIRY_FREE(e->model_id);
    AIRY_FREE(e->cache_ns);
    AIRY_FREE(e);
}

/* 过期判断：ttl_ms 转 ns 时防 uint64 溢出（饱和为 UINT64_MAX） */
int entry_expired(const cache_entry_t *e, uint64_t now)
{
    uint64_t ttl_ns;

    if (e->ttl_ms == 0)
        return 0;
    if (e->ttl_ms > (UINT64_MAX / 1000000ULL))
        ttl_ns = UINT64_MAX;
    else
        ttl_ns = e->ttl_ms * 1000000ULL;
    return now - e->created_at >= ttl_ns;
}

/* 淘汰：先过期，再按 access_count 升序 + last_access 最旧（LRU） */
static void cache_evict(mem_cache_t *cache)
{
    uint64_t now = airy_time_ns();

    /* 1) TTL 过期 */
    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        cache_entry_t *prev = NULL;
        cache_entry_t *e = cache->buckets[i];
        while (e) {
            if (entry_expired(e, now)) {
                cache_entry_t *victim = e;
                e = e->next;
                cache->evictions++;
                entry_unlink(cache, prev, victim);
                continue;
            }
            prev = e;
            e = e->next;
        }
    }

    /* 2) 容量超限 → LRU（access_count 最小 + last_access 最旧）。
     *    用「>」而非「>=」：put 后 count 至多 max_entries+1，淘汰恰好
     *    降到上限即可；若用 >=，count==上限时（不满但等于）也会触发并
     *    继续超量淘汰（count=上限+1 时一次淘汰多个）。 */
    while (cache->count > cache->max_entries ||
           (cache->max_bytes > 0 && cache->bytes > cache->max_bytes)) {
        cache_entry_t *victim = NULL, *vprev = NULL;
        for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
            cache_entry_t *prev = NULL; /* 每 bucket 重置：victim 前驱只在同链内有效 */
            cache_entry_t *e = cache->buckets[i];
            while (e) {
                if (!victim || e->access_count < victim->access_count ||
                    (e->access_count == victim->access_count && e->last_access < victim->last_access)) {
                    victim = e;
                    vprev = prev;
                }
                prev = e;
                e = e->next;
            }
        }
        if (!victim)
            break;
        cache->evictions++;
        entry_unlink(cache, vprev, victim);
    }
}

static void cache_id_gen(mem_cache_t *cache, char out[CACHE_ID_HEX + 1])
{
    uint64_t now = airy_time_ns();
    uint64_t r = (uint64_t)rand() ^ (uint64_t)(uintptr_t)cache;
    snprintf(out, CACHE_ID_HEX + 1, "%08x%08x%08x%08x",
             (uint32_t)(now & 0xFFFFFFFFUL), (uint32_t)((now >> 32) & 0xFFFFFFFFUL),
             (uint32_t)(r & 0xFFFFFFFFUL), (uint32_t)((unsigned long)++cache->seq & 0xFFFFFFFFUL));
}

/* 精确键派生唯一来源：SHA-256("text|model_id[|cache_ns]")，put/get 共用。
 * cache_ns 为空时输入与旧键逐字节一致，老缓存条目不失效（N-6）。 */
int cache_key_build(const char *text, const char *model_id, const char *cache_ns,
                    char out[SHA256_HEX + 1])
{
    size_t tl = strlen(text), ml = strlen(model_id);
    size_t nl = (cache_ns && cache_ns[0]) ? strlen(cache_ns) : 0;
    size_t len = tl + ml + 2 + (nl ? nl + 1 : 0);
    char *key_src = AIRY_MALLOC(len);
    if (!key_src)
        return AIRY_ERR_OUT_OF_MEMORY;
    AIRY_MEMCPY(key_src, text, tl);
    key_src[tl] = '|';
    AIRY_MEMCPY(key_src + tl + 1, model_id, ml);
    if (nl) {
        key_src[tl + ml + 1] = '|';
        AIRY_MEMCPY(key_src + tl + ml + 2, cache_ns, nl + 1);
    } else {
        key_src[tl + ml + 1] = '\0';
    }
    cache_sha_hex(key_src, out);
    AIRY_FREE(key_src);
    return AIRY_SUCCESS;
}

/* 按条目自身键定位同桶前驱并摘链：同键覆盖与过期清理共用。 */
void cache_unlink(mem_cache_t *cache, cache_entry_t *e)
{
    uint64_t h = cache_hash64(e->exact_key) % CACHE_HASH_BUCKETS;
    cache_entry_t *prev = NULL;
    cache_entry_t *cur = cache->buckets[h];

    while (cur && cur != e) {
        prev = cur;
        cur = cur->next;
    }
    entry_unlink(cache, prev, e);
}

/* 写入唯一实现：cache_ns 参与精确键派生并随条目存储，供 L1 作用域过滤
 * 使用；ns 为空即旧键（N-6）。 */
static int cache_put_impl(mem_cache_t *cache, const char *text, const char *response,
                          const char *model_id, const char *cache_ns, uint64_t ttl_ms,
                          char **out_cache_id, char **out_exact_key)
{
    const char *ns = (cache_ns && cache_ns[0]) ? cache_ns : "";
    char exact_key[SHA256_HEX + 1];
    char cache_id[CACHE_ID_HEX + 1];
    cache_entry_t *e;
    uint64_t h;

    if (!cache || !text || !response || !model_id)
        return AIRY_ERR_INVALID_PARAM;

    if (cache_key_build(text, model_id, ns, exact_key) != AIRY_SUCCESS)
        return AIRY_ERR_OUT_OF_MEMORY;

    /* 同键覆盖：删除旧条目再插入（保持 LRU 语义） */
    if ((e = entry_find_exact(cache, exact_key)) != NULL)
        cache_unlink(cache, e);

    e = AIRY_CALLOC(1, sizeof(cache_entry_t));
    if (!e)
        return AIRY_ERR_OUT_OF_MEMORY;
    e->text = AIRY_STRDUP(text);
    e->response = AIRY_STRDUP(response);
    e->model_id = AIRY_STRDUP(model_id);
    e->cache_ns = AIRY_STRDUP(ns);
    if (!e->text || !e->response || !e->model_id || !e->cache_ns) {
        AIRY_FREE(e->text);
        AIRY_FREE(e->response);
        AIRY_FREE(e->model_id);
        AIRY_FREE(e->cache_ns);
        AIRY_FREE(e);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    AIRY_STRNCPY_TERM(e->exact_key, exact_key, SHA256_HEX + 1);
    cache_id_gen(cache, cache_id);
    AIRY_STRNCPY_TERM(e->cache_id, cache_id, sizeof(e->cache_id));
    e->created_at = airy_time_ns();
    e->last_access = e->created_at;
    e->access_count = 0;
    e->ttl_ms = ttl_ms > 0 ? ttl_ms : cache->default_ttl_ms;
    e->bytes = strlen(text) + strlen(response) + strlen(model_id) + strlen(ns);

    h = cache_hash64(exact_key) % CACHE_HASH_BUCKETS;
    e->next = cache->buckets[h];
    cache->buckets[h] = e;
    cache->count++;
    cache->bytes += e->bytes;

    /* cache_evict 可能把刚插入的 e（access_count=0、最旧）淘汰并释放，
     * 因此出参使用插入前保存的栈上副本，不能再解引用 e。 */
    cache_evict(cache);

    if (out_cache_id)
        *out_cache_id = AIRY_STRDUP(cache_id);
    if (out_exact_key)
        *out_exact_key = AIRY_STRDUP(exact_key);
    return AIRY_SUCCESS;
}

int mem_cache_put(mem_cache_t *cache, const char *text, const char *response,
                  const char *model_id, uint64_t ttl_ms,
                  char **out_cache_id, char **out_exact_key)
{
    return cache_put_impl(cache, text, response, model_id, NULL, ttl_ms, out_cache_id,
                          out_exact_key);
}

int mem_cache_putns(mem_cache_t *cache, const char *text, const char *response,
                    const char *model_id, const char *cache_ns, uint64_t ttl_ms,
                    char **out_cache_id, char **out_exact_key)
{
    return cache_put_impl(cache, text, response, model_id, cache_ns, ttl_ms, out_cache_id,
                          out_exact_key);
}

int mem_cache_del(mem_cache_t *cache, const char *cache_id, int *out_deleted)
{
    if (out_deleted) *out_deleted = 0;
    if (!cache || !cache_id)
        return AIRY_ERR_INVALID_PARAM;

    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        cache_entry_t *prev = NULL;
        cache_entry_t *e = cache->buckets[i];
        while (e) {
            if (strcmp(e->cache_id, cache_id) == 0) {
                cache_entry_t *victim = e;
                e = e->next;
                entry_unlink(cache, prev, victim);
                if (out_deleted) *out_deleted = 1;
                return AIRY_SUCCESS;
            }
            prev = e;
            e = e->next;
        }
    }
    return AIRY_SUCCESS;
}

void mem_cache_stats(mem_cache_t *cache, mem_cache_stats_t *out)
{
    size_t total = 0;
    if (!cache || !out)
        return;
    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        for (cache_entry_t *e = cache->buckets[i]; e; e = e->next)
            total += e->bytes;
    }
    out->entries = cache->count;
    out->hits = cache->hits;
    out->misses = cache->misses;
    out->hit_rate = (cache->hits + cache->misses) > 0
                        ? (double)cache->hits / (double)(cache->hits + cache->misses)
                        : -1.0; /* 无样本 → 不可用，不得伪零（§2.1-6） */
    out->evictions = cache->evictions;
    out->bytes = total;
}
