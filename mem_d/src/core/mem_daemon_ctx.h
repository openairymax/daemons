// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file mem_daemon_ctx.h
 * @brief Shared daemon context: extern globals, config type, helpers.
 *
 * The mem_d handler modules (mem_handlers, kb_handlers, cache_handlers,
 * ledger_handlers) share access to the global service, cache, ledger
 * instances and the daemon configuration.  This header declares them.
 */

#ifndef MEM_DAEMON_CTX_H
#define MEM_DAEMON_CTX_H

#include "mem_service.h"
#include "engine/cache.h"
#include "engine/ledger.h"
#include "platform.h"

#include <cjson/cJSON.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Daemon configuration ─────────────────────────────────────────────── */

#define MEM_DEFAULT_MAX_RECORDS 1024
/* token 计数分词族名上限（含终止符）；空串 → 默认族 */
#define MEM_TOKEN_FAMILY_MAX 16
/* 可缓存方法模式表上限（cacheable_mask / cacheable_exclude，含终止符） */
#define MEM_CACHE_PATTERN_MAX 16
#define MEM_CACHE_PATTERN_LEN 64

/* 端点三元组与 max_clients 由 daemon_cfg_file 机制件与 svc.c 策略件
 * 内聚（0.1.19 t54）；此处只暴露 handler 四域跨文件消费的业务策略键。 */
typedef struct {
    size_t max_records;
    /* B5：L2 压缩 A/B 门禁策略（声明注入，默认 fail-closed 全关）。
     * 策略值来自 config 的 "compress" 段 / 环境变量，改动不触发重编译。 */
    int compress_l1_enabled;
    int compress_l2_enabled;
    int compress_l3_enabled;
    int compress_gate_grayscale;
    double compress_gate_acr;
    double compress_gate_ttft_ms;
    /* B5：台账计数分词族（声明注入）。取自 config 的 "token.family" 段 /
     * AIRY_MEM_TOKEN_FAMILY；空 → 默认族，不得硬编码厂商模型名。 */
    char token_family[MEM_TOKEN_FAMILY_MAX];
    /* 语义缓存策略（13-semantic-cache-context-ledger.md §5）：取自 config
     * "cache" 段；enabled=0 时不创建缓存实例，缓存 RPC 按未初始化拒绝。 */
    int cache_enabled;
    double cache_threshold;
    size_t cache_max_entries;
    size_t cache_max_bytes;
    uint64_t cache_ttl_ms;
    /* 可缓存方法模式（13-semantic-cache-context-ledger.md §5）：
     * mask 为白名单（任一命中才可缓存），exclude 为黑名单（任一命中即禁）。
     * 键缺省时沿用示例默认值 ["*"] / ["*secret*"]；显式 [] 表示拒全部。 */
    int cacheable_mask_count;
    char cacheable_mask[MEM_CACHE_PATTERN_MAX][MEM_CACHE_PATTERN_LEN];
    int cacheable_exclude_count;
    char cacheable_exclude[MEM_CACHE_PATTERN_MAX][MEM_CACHE_PATTERN_LEN];
    /* 上下文台账策略（同上 §5）：取自 config "ledger" 段。 */
    int ledger_enabled;
    size_t ledger_budget;
    double ledger_warn_ratio;
} mem_daemon_config_t;

/* ── Global service instances (defined in svc.c) ──────────────────────── */

extern mem_service_t  *g_service;
extern mem_cache_t    *g_cache;
extern mem_ledger_t   *g_ledger;
extern mem_daemon_config_t g_config;

/* ── Utility ──────────────────────────────────────────────────────────── */

/** Clamp a signed int64 to [0, max_v]; negative → def, > max_v → max_v. */
static inline uint32_t clamp_u32(int64_t v, uint32_t def, uint32_t max_v)
{
    if (v < 0)
        return def;
    if ((uint64_t)v > (uint64_t)max_v)
        return max_v;
    return (uint32_t)v;
}

/** Build a {"results":[{record_id,score}...],"total":N} object from search
 *  hits; the caller owns the returned object. */
static inline cJSON *search_hits_json(const mem_search_hit_t *hits, size_t count)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "record_id", hits[i].record_id);
        cJSON_AddNumberToObject(item, "score", hits[i].score);
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(result, "results", arr);
    cJSON_AddNumberToObject(result, "total", count);
    return result;
}

#ifdef __cplusplus
}
#endif

#endif /* MEM_DAEMON_CTX_H */
