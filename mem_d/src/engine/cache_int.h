/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cache_int.h
 * @brief 语义缓存跨翻译单元内部契约：表/条目结构、哈希、摘要、键派生与相似度入口。
 */

#ifndef MEM_D_CACHE_INT_H
#define MEM_D_CACHE_INT_H

#include "cache.h"

#include <stddef.h>
#include <stdint.h>

#define CACHE_HASH_BUCKETS 512
#define CACHE_ID_HEX 32
#define SHA256_HEX 64
#define DEFAULT_MAX_ENTRIES 4096UL
#define DEFAULT_MAX_BYTES (64UL * 1024UL * 1024UL)
#define DEFAULT_TTL_MS 3600000ULL
#define DEFAULT_THRESHOLD 0.85

typedef struct cache_entry {
    char cache_id[CACHE_ID_HEX + 1];
    char exact_key[SHA256_HEX + 1];
    char *text;
    char *response;
    char *model_id;
    char *cache_ns;        /* N-6 作用域；旧条目为空串 */
    uint64_t created_at;   /* monotonic ns */
    uint64_t ttl_ms;       /* 0 = 不过期 */
    uint64_t last_access;  /* monotonic ns */
    size_t access_count;
    size_t bytes;
    struct cache_entry *next; /* 链地址法 */
} cache_entry_t;

struct mem_cache {
    cache_entry_t *buckets[CACHE_HASH_BUCKETS];
    size_t count;
    size_t max_entries;
    size_t max_bytes;
    size_t bytes;
    uint64_t default_ttl_ms;
    double semantic_threshold;
    size_t hits;
    size_t misses;
    size_t evictions;
    uint64_t monotonic_seed;
    unsigned long seq;
};

uint64_t cache_hash64(const char *s);
cache_entry_t *entry_find_exact(mem_cache_t *cache, const char *exact_key);
void entry_unlink(mem_cache_t *cache, cache_entry_t *prev, cache_entry_t *e);
int entry_expired(const cache_entry_t *e, uint64_t now);
void cache_unlink(mem_cache_t *cache, cache_entry_t *e);
int cache_key_build(const char *text, const char *model_id, const char *cache_ns,
                    char out[SHA256_HEX + 1]);
void cache_sha_hex(const char *input, char out[SHA256_HEX + 1]);
double cache_sem_score(const char *a, const char *b);

#endif /* MEM_D_CACHE_INT_H */
