/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc.c
 * @brief mem_d 机制层-策略层适配（gen5 装配的策略挂点）。
 *
 * 记忆服务单例（service/cache/ledger）+ 生命周期五钩子 + RPC 蹦床。
 * 可配置户：端点基线取自生成头常量（MEM_D_SOCKET_UNIX/WIN、
 * MEM_D_TCP_PORT），端点族委托 daemon_cfg_file 机制件
 * （daemon_ep_load/free/apply）；策略键经 cfg_keys 从 config 根对象
 * 自持提取——daemon 段 max_records、"compress" 段 B5 门禁、"token"
 * 段计数模型；环境变量覆盖先于 JSON（daemon_ep_load 内文件覆盖式
 * 解析）。声明式策略缺省 fail-closed，改动不触发重编译。业务逻辑
 * 在 handlers 四域。
 *
 * 蹦床仅做 user_data → airy_sock_t 的适配，无业务逻辑。
 */

#include "platform.h"
#include "svc_logger.h"
#include "svc_mem_d.h"

#include "core/mem_service.h"
#include "engine/cache.h"
#include "engine/ledger.h"
#include "core/mem_daemon_ctx.h"
#include "handlers/mem_handlers.h"
#include "handlers/kb_handlers.h"
#include "handlers/cache_handlers.h"
#include "handlers/ledger_handlers.h"

#include "airy_memory.h"
#include "daemon_cfg_file.h"
#include "error.h"

#include <stdlib.h>

/* ── 单例（handler 四域经 mem_daemon_ctx.h 共享） ────────────────────────── */

mem_service_t *g_service = NULL;
mem_cache_t *g_cache = NULL;
mem_ledger_t *g_ledger = NULL;

mem_daemon_config_t g_config = {0};

/* g_config 只留业务策略键；端点配置由 daemon_cfg_file 机制槽唯一持有 */

/* ── RPC 蹦床（m_<method> ↔ .manifest rpc.methods） ─────────────────────── */

DAEMON_RPC_SHELL(write, handle_write)
DAEMON_RPC_SHELL(search, handle_search)
DAEMON_RPC_SHELL(get, handle_get)
DAEMON_RPC_SHELL(delete, handle_delete)
DAEMON_RPC_SHELL0(count, handle_count)
DAEMON_RPC_SHELL(recent, handle_recent)
DAEMON_RPC_SHELL(evolve, handle_evolve)
DAEMON_RPC_SHELL0(health_check, handle_health_check)
DAEMON_RPC_SHELL0(get_stats, handle_get_stats)
DAEMON_RPC_SHELL(kb_ingest, handle_kb_ingest)
DAEMON_RPC_SHELL(kb_search, handle_kb_search)
DAEMON_RPC_SHELL(kb_delete, handle_kb_delete)
DAEMON_RPC_SHELL(kb_list, handle_kb_list)
DAEMON_RPC_SHELL(cache_put, handle_cache_put)
DAEMON_RPC_SHELL(cache_get, handle_cache_get)
DAEMON_RPC_SHELL(cache_del, handle_cache_del)
DAEMON_RPC_SHELL0(cache_stats, handle_cache_stats)
DAEMON_RPC_SHELL(ledger_append, handle_ledger_append)
DAEMON_RPC_SHELL(ledger_window, handle_ledger_window)
DAEMON_RPC_SHELL(ledger_budget, handle_ledger_budget)
DAEMON_RPC_SHELL(ledger_mark, handle_ledger_mark)
DAEMON_RPC_SHELL(ledger_history, handle_ledger_history)
DAEMON_RPC_SHELL0(ledger_stats, handle_ledger_stats)
DAEMON_RPC_SHELL(compress, handle_compress)

/* ── 配置装载（声明式策略注入） ─────────────────────────────────────────── */

/* 策略键派发（daemon_ep_load 回调）：端点三元组由机制件收整；
 * max_records 与 B5 门禁/模型从根对象自持提取，缺省字段保持
 * fail-closed 初值。 */

/* "cache" 段（13-semantic-cache-context-ledger.md §5）：越界值保持默认，
 * 避免非法声明把缓存容量/阈值打坏。 */
static void cfg_cache(const cJSON *root)
{
    cJSON *c = cJSON_GetObjectItem(root, "cache");
    if (!cJSON_IsObject(c))
        return;
    cJSON *v = cJSON_GetObjectItem(c, "enabled");
    if (cJSON_IsBool(v))
        g_config.cache_enabled = cJSON_IsTrue(v) ? 1 : 0;
    v = cJSON_GetObjectItem(c, "semantic_threshold");
    if (cJSON_IsNumber(v) && v->valuedouble > 0.0 && v->valuedouble <= 1.0)
        g_config.cache_threshold = v->valuedouble;
    v = cJSON_GetObjectItem(c, "max_entries");
    if (cJSON_IsNumber(v) && v->valuedouble >= 1.0)
        g_config.cache_max_entries = (size_t)v->valuedouble;
    v = cJSON_GetObjectItem(c, "max_bytes");
    if (cJSON_IsNumber(v) && v->valuedouble >= 1024.0)
        g_config.cache_max_bytes = (size_t)v->valuedouble;
    v = cJSON_GetObjectItem(c, "default_ttl_ms");
    if (cJSON_IsNumber(v) && v->valuedouble >= 0.0)
        g_config.cache_ttl_ms = (uint64_t)v->valuedouble;
    /* 方法模式表：缺省保持默认；显式数组整表替换（空数组=拒绝全部）。 */
    cJSON *mask = cJSON_GetObjectItem(c, "cacheable_mask");
    if (cJSON_IsArray(mask)) {
        g_config.cacheable_mask_count = 0;
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, mask) {
            if (g_config.cacheable_mask_count >= MEM_CACHE_PATTERN_MAX)
                break;
            if (!cJSON_IsString(it) || !it->valuestring || !it->valuestring[0] ||
                strlen(it->valuestring) >= MEM_CACHE_PATTERN_LEN)
                continue;
            AIRY_STRNCPY_TERM(
                g_config.cacheable_mask[g_config.cacheable_mask_count],
                it->valuestring, MEM_CACHE_PATTERN_LEN);
            g_config.cacheable_mask_count++;
        }
    }
    cJSON *excl = cJSON_GetObjectItem(c, "cacheable_exclude");
    if (cJSON_IsArray(excl)) {
        g_config.cacheable_exclude_count = 0;
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, excl) {
            if (g_config.cacheable_exclude_count >= MEM_CACHE_PATTERN_MAX)
                break;
            if (!cJSON_IsString(it) || !it->valuestring || !it->valuestring[0] ||
                strlen(it->valuestring) >= MEM_CACHE_PATTERN_LEN)
                continue;
            AIRY_STRNCPY_TERM(
                g_config.cacheable_exclude[g_config.cacheable_exclude_count],
                it->valuestring, MEM_CACHE_PATTERN_LEN);
            g_config.cacheable_exclude_count++;
        }
    }
}

/* "ledger" 段（同上 §5）：预算与告警比例越界保持默认。 */
static void cfg_ledger(const cJSON *root)
{
    cJSON *l = cJSON_GetObjectItem(root, "ledger");
    if (!cJSON_IsObject(l))
        return;
    cJSON *v = cJSON_GetObjectItem(l, "enabled");
    if (cJSON_IsBool(v))
        g_config.ledger_enabled = cJSON_IsTrue(v) ? 1 : 0;
    v = cJSON_GetObjectItem(l, "default_budget");
    if (cJSON_IsNumber(v) && v->valuedouble >= 1.0)
        g_config.ledger_budget = (size_t)v->valuedouble;
    v = cJSON_GetObjectItem(l, "warn_ratio");
    if (cJSON_IsNumber(v) && v->valuedouble > 0.0 && v->valuedouble <= 1.0)
        g_config.ledger_warn_ratio = v->valuedouble;
}

static void cfg_keys(const cJSON *root, void *ud)
{
    (void)ud;
    cJSON *item = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "daemon"),
                                      "max_records");
    if (cJSON_IsNumber(item))
        g_config.max_records = (size_t)item->valuedouble;
    /* B5：压缩门禁策略声明（缺省字段保持 fail-closed 初值） */
    cJSON *ccfg = cJSON_GetObjectItem(root, "compress");
    if (ccfg) {
        cJSON *l1 = cJSON_GetObjectItem(ccfg, "l1_enabled");
        if (cJSON_IsBool(l1))
            g_config.compress_l1_enabled = cJSON_IsTrue(l1) ? 1 : 0;
        cJSON *l2 = cJSON_GetObjectItem(ccfg, "l2_enabled");
        if (cJSON_IsBool(l2))
            g_config.compress_l2_enabled = cJSON_IsTrue(l2) ? 1 : 0;
        cJSON *l3 = cJSON_GetObjectItem(ccfg, "l3_enabled");
        if (cJSON_IsBool(l3))
            g_config.compress_l3_enabled = cJSON_IsTrue(l3) ? 1 : 0;
        cJSON *gate = cJSON_GetObjectItem(ccfg, "gate");
        if (gate) {
            cJSON *gs = cJSON_GetObjectItem(gate, "grayscale");
            if (cJSON_IsBool(gs))
                g_config.compress_gate_grayscale = cJSON_IsTrue(gs) ? 1 : 0;
            cJSON *acr = cJSON_GetObjectItem(gate, "acr");
            if (cJSON_IsNumber(acr))
                g_config.compress_gate_acr = acr->valuedouble;
            cJSON *ttft = cJSON_GetObjectItem(gate, "ttft_ms");
            if (cJSON_IsNumber(ttft))
                g_config.compress_gate_ttft_ms = ttft->valuedouble;
        }
    }
    /* B5：台账计数分词族声明（缺省 → 默认族，不得硬编码） */
    cJSON *tcfg = cJSON_GetObjectItem(root, "token");
    if (tcfg) {
        cJSON *family = cJSON_GetObjectItem(tcfg, "family");
        if (cJSON_IsString(family) && family->valuestring[0])
            AIRY_STRNCPY_TERM(g_config.token_family, family->valuestring,
                              sizeof(g_config.token_family));
    }
    cfg_cache(root);
    cfg_ledger(root);
}

static void load_daemon_config(const char *config_path)
{
    g_config.max_records = MEM_DEFAULT_MAX_RECORDS;
    /* B5：L2/L3 压缩门禁默认 fail-closed（L2/L3 关、灰度关、acr/ttft 不可用） */
    g_config.compress_l1_enabled = 1;
    g_config.compress_l2_enabled = 0;
    g_config.compress_l3_enabled = 0;
    g_config.compress_gate_grayscale = 0;
    g_config.compress_gate_acr = -1.0;
    g_config.compress_gate_ttft_ms = -1.0;
    /* B5：语义缓存 / 上下文台账默认开启，容量与阈值取文档 §5 缺省值 */
    g_config.cache_enabled = 1;
    g_config.cache_threshold = 0.85;
    g_config.cache_max_entries = 4096;
    g_config.cache_max_bytes = 64UL * 1024 * 1024;
    g_config.cache_ttl_ms = 3600000ULL;
    /* 方法模式默认值对齐文档 §5 示例：允许全部显式 cacheable 调用，
     * 排除名含 secret 的方法。 */
    g_config.cacheable_mask_count = 1;
    AIRY_STRNCPY_TERM(g_config.cacheable_mask[0], "*", MEM_CACHE_PATTERN_LEN);
    g_config.cacheable_exclude_count = 1;
    AIRY_STRNCPY_TERM(g_config.cacheable_exclude[0], "*secret*", MEM_CACHE_PATTERN_LEN);
    g_config.ledger_enabled = 1;
    g_config.ledger_budget = 32768;
    g_config.ledger_warn_ratio = 0.8;
    /* B5：台账计数分词族默认空（由 token_standard 默认族兜底） */
    g_config.token_family[0] = '\0';

    const char *env = getenv("AIRY_MEM_MAX_RECORDS");
    if (env) {
        unsigned long v = strtoul(env, NULL, 10);
        if (v > 0 && v < 65536)
            g_config.max_records = (size_t)v;
    }

    /* B5：压缩门禁策略可用环境变量翻转（策略值改动不触发重编译） */
    const char *env_l2 = getenv("AIRY_MEM_COMPRESS_L2");
    if (env_l2)
        g_config.compress_l2_enabled = strtoul(env_l2, NULL, 10) != 0 ? 1 : 0;
    const char *env_l3 = getenv("AIRY_MEM_COMPRESS_L3_ENABLED");
    if (env_l3)
        g_config.compress_l3_enabled = strtoul(env_l3, NULL, 10) != 0 ? 1 : 0;
    const char *env_gs = getenv("AIRY_MEM_COMPRESS_GATE_GRAYSCALE");
    if (env_gs)
        g_config.compress_gate_grayscale = strtoul(env_gs, NULL, 10) != 0 ? 1 : 0;
    const char *env_acr = getenv("AIRY_MEM_COMPRESS_GATE_ACR");
    if (env_acr) {
        char *end = NULL;
        double v = strtod(env_acr, &end);
        if (end != env_acr)
            g_config.compress_gate_acr = v;
    }
    const char *env_ttft = getenv("AIRY_MEM_COMPRESS_GATE_TTFT_MS");
    if (env_ttft) {
        char *end = NULL;
        double v = strtod(env_ttft, &end);
        if (end != env_ttft)
            g_config.compress_gate_ttft_ms = v;
    }

    /* B5：台账计数模型（按实际模型取，缺省回退默认模型） */
    const char *env_family = getenv("AIRY_MEM_TOKEN_FAMILY");
    if (env_family && env_family[0])
        AIRY_STRNCPY_TERM(g_config.token_family, env_family, sizeof(g_config.token_family));

    daemon_ep_load(daemon_ep_slot(), config_path, MEM_D_SOCKET_UNIX,
                   MEM_D_SOCKET_WIN, MEM_D_TCP_PORT, cfg_keys, NULL);
}

/* ── 生命周期五钩子（实现 generated main.c 契约） ───────────────────────── */

int svc_prepare(const char *config_path)
{
    load_daemon_config(config_path);

    SVC_LOG_INFO("Memory service starting, manager=%s", config_path ? config_path : "default");
    SVC_LOG_INFO("compress policy: l1=%d l2=%d l3=%d gate{grayscale=%d acr=%.3f ttft=%.1fms}",
                 g_config.compress_l1_enabled, g_config.compress_l2_enabled,
                 g_config.compress_l3_enabled, g_config.compress_gate_grayscale,
                 g_config.compress_gate_acr, g_config.compress_gate_ttft_ms);

    g_service = mem_service_create(g_config.max_records);
    if (!g_service) {
        SVC_LOG_ERROR("Failed to create memory service");
        return -1;
    }

    /* 0.1.5：语义缓存 + 上下文台账（策略取自 config "cache"/"ledger" 段；
     * 禁用时明确不创建，创建失败仅告警以渐进降级，不阻断服务） */
    if (g_config.cache_enabled) {
        g_cache = mem_cache_create(g_config.cache_max_entries, g_config.cache_max_bytes,
                                   g_config.cache_ttl_ms, g_config.cache_threshold);
        if (!g_cache)
            SVC_LOG_WARN("Semantic cache init failed, caching disabled (degraded mode)");
        else
            SVC_LOG_INFO("cache enabled: entries=%zu bytes=%zu ttl_ms=%llu threshold=%.2f",
                         g_config.cache_max_entries, g_config.cache_max_bytes,
                         (unsigned long long)g_config.cache_ttl_ms, g_config.cache_threshold);
    } else {
        SVC_LOG_INFO("semantic cache disabled by config");
    }
    if (g_config.ledger_enabled) {
        g_ledger = mem_ledger_create(g_config.ledger_budget, g_config.ledger_warn_ratio);
        if (!g_ledger) {
            SVC_LOG_WARN("Context ledger init failed, ledger disabled (degraded mode)");
        } else {
            /* B5：按声明注入计数模型（空 → 默认模型），失败保留默认模型 */
            int family_ret = mem_ledger_set_tfam(g_ledger, g_config.token_family);
            if (family_ret != AIRY_SUCCESS)
                SVC_LOG_WARN("Token family '%s' rejected (%d), fallback kept: %s",
                             g_config.token_family[0] ? g_config.token_family : "(default)",
                             family_ret, mem_ledger_tfam(g_ledger));
            SVC_LOG_INFO("ledger enabled: budget=%zu warn_ratio=%.2f token family=%s",
                         g_config.ledger_budget, g_config.ledger_warn_ratio,
                         mem_ledger_tfam(g_ledger));
        }
    } else {
        SVC_LOG_INFO("context ledger disabled by config");
    }
    return 0;
}

void svc_destroy(void)
{
    if (g_service) {
        mem_service_destroy(g_service);
        g_service = NULL;
    }
    if (g_cache) {
        mem_cache_destroy(g_cache);
        g_cache = NULL;
    }
    if (g_ledger) {
        mem_ledger_destroy(g_ledger);
        g_ledger = NULL;
    }
    daemon_ep_free(daemon_ep_slot());
}
