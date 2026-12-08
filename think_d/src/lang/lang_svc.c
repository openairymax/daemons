// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file lang_svc.c
 * @brief think.* 命名空间推理语言策略服务面（M1-1c）。
 *
 * CLI 原进程内直连 coreloopthree language-policy（输入标准化/输出后处理，
 * 0.1.9 方案 §2.3 判定为"策略直连"）。本模块把 language-policy 能力收拢到
 * think_d 服务面，CLI 经 gateway 调用 think.lang_process /
 * think.lang_postprocess / think.lang_stats，满足"认知引擎只对 daemon
 * 服务面暴露；CLI 是引擎壳"的目标态。
 *
 * language-policy 库本体（策略载荷：画像/路由/校准）已于 M5-2 迁出机制核至
 * 生态层 products/language-policy；本模块链接产品库并注入 ops 表，同时承载
 * 其生命周期（懒创建 + 线程安全）。
 *
 * 构建形态守卫：BUILD_LANGUAGE_POLICY=OFF 时产品库不挂载，本模块经
 * AIRY_HAS_LANGUAGE_POLICY（think_d CMake 按 TARGET 存在性注入）切入降级
 * 域——服务面保持可链接，think.lang_* RPC 显式报错（fail-open）。
 */

#include "airy_language_policy_ops.h"
#include "airy_memory.h"
#include "daemon_platform_ext.h"
#include "jsonrpc_helpers.h"
#ifdef AIRY_HAS_LANGUAGE_POLICY
#include "language_policy.h"
#endif
#include "platform.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#ifdef AIRY_HAS_LANGUAGE_POLICY

/* ===== 库挂载域：直连 products/language-policy 策略载荷 ===== */

/* language-policy 懒创建后全局持有；airy_mtx 保护并发访问
 * （daemon 事件驱动 concurrent_clients=true，多连接可同时调用） */
static airy_language_policy_t *g_language_policy = NULL;
static airy_mtx_t g_lang_mtx;

/* 生态层策略 ops provider 注表（M5-2 C2）：只读转发库 API，与契约签名
 * 1:1；句柄所有权仍在本模块（懒创建 + g_lang_mtx 锁纪律不变）。注入后
 * atoms 消费面经 are_ops_get_language_policy() 分发，未注入（NULL）时旁路。 */
static const airy_language_policy_ops_t g_language_policy_ops = {
    .create = airy_language_policy_create,
    .destroy = airy_language_policy_destroy,
    .process = airy_language_policy_process,
    .free_canonical = airy_language_policy_free_canonical,
    .post_process = airy_language_policy_post_process,
    .tick = airy_language_policy_tick,
    .stats = airy_language_policy_stats,
};

int lang_svc_init(void)
{
    if (airy_mtx_init(&g_lang_mtx) != 0)
        return -1;
    are_ops_set_language_policy(&g_language_policy_ops);
    return 0;
}

void lang_svc_cleanup(void)
{
    are_ops_set_language_policy(NULL);
    airy_mtx_lock(&g_lang_mtx);
    if (g_language_policy) {
        airy_language_policy_destroy(g_language_policy);
        g_language_policy = NULL;
    }
    airy_mtx_unlock(&g_lang_mtx);
    airy_mtx_destroy(&g_lang_mtx);
}

/* 懒创建：首次调用时创建一次，并发由 g_lang_mtx 串行化。 */
static airy_language_policy_t *language_policy_get(void)
{
    if (g_language_policy)
        return g_language_policy;
    airy_language_policy_config_t cfg;
    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.auto_calibrate_on_create = 1;
    airy_language_policy_t *lp = NULL;
    if (airy_language_policy_create(&cfg, &lp) == AIRY_EOK && lp) {
        g_language_policy = lp;
        return lp;
    }
    return NULL;
}

/* think.lang_process：输入标准化（Phase 1+2）。
 * params: {text, model_id?, history_tokens?}
 * result: {raw_input, system_prompt, transformed_input,
 *          reasoning_lang, output_lang, decision_reason, decision_chain} */
void lang_svc_process(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *text = cJSON_GetObjectItem(params, "text");
    JSONRPC_REQUIRE(cJSON_IsString(text) && text->valuestring && text->valuestring[0], client_fd,
                    "Missing text string", id);
    const char *model_id = NULL;
    cJSON *m = cJSON_GetObjectItem(params, "model_id");
    if (cJSON_IsString(m) && m->valuestring && m->valuestring[0])
        model_id = m->valuestring;
    uint32_t history_tokens = 0;
    cJSON *ht = cJSON_GetObjectItem(params, "history_tokens");
    if (cJSON_IsNumber(ht) && ht->valuedouble > 0)
        history_tokens = (uint32_t)ht->valuedouble;

    airy_mtx_lock(&g_lang_mtx);
    airy_language_policy_t *lp = language_policy_get();
    if (!lp) {
        airy_mtx_unlock(&g_lang_mtx);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "language policy unavailable", id);
        return;
    }
    airy_canonical_request_t *req = NULL;
    airy_err_t err = airy_language_policy_process(lp, text->valuestring, model_id,
                                                  history_tokens, &req);
    if (err == AIRY_EOK && req)
        airy_language_policy_tick(lp); /* 服务端管理校准周期 */
    airy_mtx_unlock(&g_lang_mtx);
    if (err != AIRY_EOK || !req) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "lang process failed", id);
        return;
    }

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        airy_language_policy_free_canonical(req);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddStringToObject(res, "raw_input", req->raw_input ? req->raw_input : "");
    cJSON_AddStringToObject(res, "system_prompt", req->system_prompt ? req->system_prompt : "");
    cJSON_AddStringToObject(res, "transformed_input",
                            req->transformed_input ? req->transformed_input : "");
    cJSON_AddNumberToObject(res, "reasoning_lang", (double)req->routing.reasoning_lang);
    cJSON_AddNumberToObject(res, "output_lang", (double)req->routing.output_lang);
    cJSON_AddStringToObject(res, "decision_reason",
                            req->routing.decision_reason ? req->routing.decision_reason : "");
    cJSON_AddStringToObject(res, "decision_chain",
                            req->routing.decision_chain ? req->routing.decision_chain : "[]");
    cJSON_AddStringToObject(res, "telemetry_json",
                            req->telemetry_json ? req->telemetry_json : "{}");
    airy_language_policy_free_canonical(req);
    JSONRPC_SEND_SUCCESS(client_fd, res, id);
}

/* think.lang_postprocess：输出后处理（Phase 3）。
 * params: {text, expected_lang?}
 * result: {text} */
void lang_svc_postprocess(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    cJSON *text = cJSON_GetObjectItem(params, "text");
    JSONRPC_REQUIRE(cJSON_IsString(text) && text->valuestring && text->valuestring[0], client_fd,
                    "Missing text string", id);
    airy_lang_t expected = AIRY_LANG_UNKNOWN;
    cJSON *el = cJSON_GetObjectItem(params, "expected_lang");
    if (cJSON_IsNumber(el))
        expected = (airy_lang_t)(int)el->valuedouble;

    airy_mtx_lock(&g_lang_mtx);
    airy_language_policy_t *lp = language_policy_get();
    if (!lp) {
        airy_mtx_unlock(&g_lang_mtx);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "language policy unavailable", id);
        return;
    }
    char *out = NULL;
    airy_err_t err = airy_language_policy_post_process(lp, text->valuestring, expected, &out);
    airy_mtx_unlock(&g_lang_mtx);
    if (err != AIRY_EOK || !out) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "lang postprocess failed", id);
        return;
    }
    cJSON *res = cJSON_CreateObject();
    if (!res) {
        AIRY_FREE(out);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddStringToObject(res, "text", out);
    AIRY_FREE(out);
    JSONRPC_SEND_SUCCESS(client_fd, res, id);
}

/* think.lang_stats：策略统计（可观测性）。
 * params: {}
 * result: 策略统计 JSON */
void lang_svc_stats(cJSON *params, int id, void *user_data)
{
    airy_sock_t client_fd = *(airy_sock_t *)user_data;
    airy_mtx_lock(&g_lang_mtx);
    airy_language_policy_t *lp = language_policy_get();
    char *json = NULL;
    if (lp)
        airy_language_policy_stats(lp, &json);
    airy_mtx_unlock(&g_lang_mtx);
    if (!json) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "lang stats unavailable", id);
        return;
    }
    cJSON *obj = cJSON_Parse(json);
    AIRY_FREE(json);
    if (!obj) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Invalid stats JSON", id);
        return;
    }
    JSONRPC_SEND_SUCCESS(client_fd, obj, id);
}

#else /* 库未挂载：服务面保持可链接，think.lang_* RPC 显式报错 */

int lang_svc_init(void)
{
    return 0;
}

void lang_svc_cleanup(void)
{
}

void lang_svc_process(cJSON *params, int id, void *user_data)
{
    (void)params;
    JSONRPC_SEND_ERROR(*(airy_sock_t *)user_data, JSONRPC_INTERNAL_ERROR,
                       "language policy unavailable", id);
}

void lang_svc_postprocess(cJSON *params, int id, void *user_data)
{
    (void)params;
    JSONRPC_SEND_ERROR(*(airy_sock_t *)user_data, JSONRPC_INTERNAL_ERROR,
                       "language policy unavailable", id);
}

void lang_svc_stats(cJSON *params, int id, void *user_data)
{
    (void)params;
    JSONRPC_SEND_ERROR(*(airy_sock_t *)user_data, JSONRPC_INTERNAL_ERROR,
                       "language policy unavailable", id);
}

#endif /* AIRY_HAS_LANGUAGE_POLICY */
