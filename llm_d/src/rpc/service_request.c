// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_request.c
 * @brief LLM 服务请求生命周期：准入、输入窗口裁剪、完整/流式/向量入口。
 *
 * 拆分说明（G24 单文件行数收敛）：两级缓存键与读写移至 service_cache.c，
 * provider 选路与归因移至 service_pick.c，单次调用适配与记账移至
 * service_call.c，生成参数解析移至 gen_params.c。本件只保留"一次请求从
 * 取号到归还"的顺序：准入 → 缓存查询 → 选路 → 裁剪 → 链式调用 → 归还。
 */

#include "service.h"

#include "airy_memory.h"
#include "daemon_platform_ext.h"
#include "error.h"
#include "input_trim.h"
#include "service_cache.h"
#include "service_call.h"
#include "service_pick.h"
#include "svc_logger.h"

#include <stdio.h>

#include "airy_time.h"
#include "airy_prov/provider_http.h"
#include "airy_prov/secrets.h"
#include "router/core/llm_rtr_ep.h"

/* 漂移探针：请求侧廉价检测（0.1.20 D2-7）。
 * 只检测与上报，不重载——应用唯一入口是 SIGHUP，避免请求线程排空自身
 * （排空要等在途请求归还，本请求取号前发起排空就会把自己等成超时）。
 * 元数据未变时单次 stat 返回，热路径开销可忽略。 */
static void cfg_probe(llm_service_t *svc)
{
    (void)svc_mw_check(&svc->mw);
    (void)svc_mw_check(&svc->mw_usr);
}

/* 取号：排空窗口内的新请求直接判忙，由调用方稍后重试。 */
static int req_enter(llm_service_t *svc, uint32_t *gen, const char *fn)
{
    int rc = svc_swap_enter(&svc->swap, gen);
    if (rc != 0)
        SVC_LOG_WARN("C-L02: SVC: %s rejected — config hot swap in progress, STACK: %s", fn, fn);
    return rc;
}

/* 归还并裁决世代：世代已推进说明本次结果基于旧装载，不得回流给调用方。 */
static int req_leave(llm_service_t *svc, uint32_t gen, llm_response_t **out)
{
    if (svc_swap_leave(&svc->swap, gen))
        return 0;
    if (out && *out) {
        llm_response_free(*out);
        *out = NULL;
    }
    SVC_LOG_WARN("C-L02: SVC: response dropped — model generation advanced mid-request");
    return 1;
}

/* Shared entry guard: parameter shape and explicit model. */
static int req_guard(llm_service_t *svc, const llm_request_config_t *manager, int sink_ok,
                     const char *tag, const char *fn)
{
    if (!svc || !manager || !sink_ok) {
        SVC_LOG_ERROR("C-L02: SVC: %s-FAIL invalid arguments, STACK: %s", tag, fn);
        return AIRY_ERR_INVALID_PARAM;
    }
    if (!manager->model) {
        SVC_LOG_ERROR("C-L02: SVC: %s-FAIL model=NULL, STACK: %s", tag, fn);
        return AIRY_ERR_INVALID_PARAM;
    }
    return AIRY_OK;
}

/* D-7（Q19）：受理即计数，ok/fail/timeout 三者互斥；超时按错误码单列，
 * 不再从 error_count 反推。 */
static void count_outcome(llm_service_t *svc, int rc, const llm_request_config_t *manager)
{
    struct llm_service *s = (struct llm_service *)svc;
    airy_mtx_lock(&s->lock);
    s->req_total++;
    if (rc == 0) {
        s->req_ok++;
    } else {
        if (rc == AIRY_ERR_TIMEOUT)
            s->req_timeout++;
        else
            s->req_fail++;
        /* D-1：保留最近失败上下文（含模型名），供自托管面板与日志对读。 */
        s->last_err_rc = rc;
        s->last_err_ms = airy_time_ms();
        snprintf(s->last_err_model, sizeof(s->last_err_model), "%s",
                 (manager && manager->model) ? manager->model : "");
    }
    airy_mtx_unlock(&s->lock);
}

/* 丢弃项析构：消息字符串归请求上下文所有，裁剪后必须就地释放并清零，
 * 否则 ctx 析构会二次释放；清零后的尾槽由 llm_trim_messages 维护。 */
static void trim_release_msg(llm_message_t *m)
{
    if (!m)
        return;
    AIRY_FREE((void *)m->role);
    AIRY_FREE((void *)m->content);
    AIRY_FREE((void *)m->reasoning_content);
    AIRY_FREE((void *)m->tool_call_id);
    AIRY_FREE((void *)m->tool_calls_json);
    AIRY_MEMSET(m, 0, sizeof(*m));
}
/* P0-2：按 provider 窗口裁剪输入上下文。窗口未知（0）时不动原请求；
 * 返回丢弃条数，调用方据此重建选路请求并在响应里留痕。 */
static size_t trim_input_window(llm_request_config_t *eff, const provider_t *prov)
{
    if (!eff || !eff->messages || eff->message_count == 0)
        return 0;
    uint32_t window = (prov && prov->hw.max_context > 0) ? prov->hw.max_context : 0;
    uint32_t budget = llm_budget_tokens(eff, window);
    if (budget == 0)
        return 0;
    size_t dropped = llm_trim_messages((llm_message_t *)eff->messages, eff->message_count, budget,
                                       llm_keep_messages(), trim_release_msg);
    if (dropped > 0) {
        eff->message_count -= dropped;
        SVC_LOG_WARN("C-L02: SVC: input over budget (budget=%u tokens) — dropped %zu oldest "
                     "messages, kept %zu",
                     budget, dropped, eff->message_count);
    }
    return dropped;
}
static int cache_lookup(llm_service_t *svc, const llm_request_config_t *manager, const char *ns,
                        char **text, char **key, llm_response_t **hit)
{
    AIRY_FREE(*text);
    AIRY_FREE(*key);
    *hit = NULL;
    *text = svc_cache_text(manager);
    *key = *text ? svc_cache_key(manager->model, ns, *text) : NULL;
    if (!*text || !*key)
        return -1;
    int r = svc_cache_get(svc->cache, *key, *text, manager->model, ns, manager->cacheable, hit);
    return r > 0 && *hit ? 1 : 0;
}
static void cache_store_hit(llm_service_t *svc, const char *ns,
                            const llm_request_config_t *reqm, const char *text,
                            const char *key, const char *hit_model, llm_response_t *resp)
{
    const char *m = hit_model[0] ? hit_model : reqm->model;
    if (!key || !text) {
        SVC_LOG_WARN("C-L02: SVC: cache store skipped (fingerprint alloc failed, model=%s)",
                     reqm->model ? reqm->model : "?");
        return;
    }
    char *wkey = svc_cache_key(m, ns, text);
    if (wkey) {
        svc_cache_put(svc->cache, wkey, text, m, ns, resp, reqm->cacheable);
        AIRY_FREE(wkey);
        return;
    }
    SVC_LOG_WARN("C-L02: SVC: cache store skipped (key alloc failed, model=%s)",
                 m ? m : "?");
}
static int complete_impl(llm_service_t *svc, const llm_request_config_t *manager,
                         llm_response_t **out_response)
{
    int grc = req_guard(svc, manager, out_response != NULL, "COMPLETE", "llm_service_complete");
    if (grc != AIRY_OK)
        return grc;
    char ns_hint[SVC_CACHE_HINT_MAX];
    svc_cache_hint(manager, ns_hint, sizeof(ns_hint));
    char *cache_text = NULL;
    char *cache_key = NULL;
    llm_response_t *cached_resp = NULL;
    /* 进程内 L0 与跨进程 L1 必须同作用域，否则换采样参数后仍会命中
     * 旧请求的结果。 */
    int crc = cache_lookup(svc, manager, ns_hint, &cache_text, &cache_key, &cached_resp);
    if (crc < 0) {
        SVC_LOG_ERROR("C-L02: SVC: COMPLETE-FAIL cache key alloc, STACK: llm_service_complete");
        AIRY_FREE(cache_text);
        AIRY_FREE(cache_key);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    if (crc > 0) {
        /* 缓存命中未访问上游：不重复计费，也不把旧响应的 token 累加进路由统计。 */
        AIRY_FREE(cache_text);
        AIRY_FREE(cache_key);
        *out_response = cached_resp;
        return AIRY_OK;
    }

    llm_route_request_t req;
    svc_route_req(svc, manager, false, &req);

    int perr = AIRY_ERR_LLM_INVALID_MODEL;
    const provider_t *prov = svc_pick(svc, manager, &req, "llm_service_complete", false, &perr);
    if (!prov) {
        AIRY_FREE(cache_text);
        AIRY_FREE(cache_key);
        return perr;
    }

    /* P0-2：选路后已知 provider 窗口，按预算裁剪最旧历史并按裁剪结果重建
     * 选路请求（prompt 引用消息数组，必须同步）。缓存键也改用裁剪后文本，
     * 避免“用截断上下文生成的答案”回填到完整请求的键上。 */
    llm_request_config_t eff = *manager;
    size_t dropped = trim_input_window(&eff, prov);
    if (dropped > 0) {
        svc_route_req(svc, &eff, false, &req);
        llm_response_t *trimmed_hit = NULL;
        crc = cache_lookup(svc, &eff, ns_hint, &cache_text, &cache_key, &trimmed_hit);
        if (crc < 0) {
            AIRY_FREE(cache_text);
            AIRY_FREE(cache_key);
            return AIRY_ERR_OUT_OF_MEMORY;
        }
        /* 裁剪后的键与写入键同源；命中则同样不再访问上游、不再计费。 */
        if (crc > 0) {
            AIRY_FREE(cache_text);
            AIRY_FREE(cache_key);
            *out_response = trimmed_hit;
            return AIRY_OK;
        }
    }
    const llm_request_config_t *reqm = &eff;

    log_routing_prelude(reqm, "user_specified");

    svc_hit_t hit;
    __builtin_memset(&hit, 0, sizeof(hit));
    llm_response_t *resp = NULL;
    int ret = svc_chain_run(svc, reqm, &req, prov, complete_attempt, NULL, NULL, &resp, &hit);
    if (ret != AIRY_OK) {
        SVC_LOG_ERROR("C-L02: SVC: COMPLETE-FAIL model=%s, error=%d, STACK: llm_service_complete",
                      reqm->model, ret);
        AIRY_FREE(cache_text);
        AIRY_FREE(cache_key);
        return ret;
    }

    note_truncation(resp, hit.model, hit.max_tokens, reqm->max_tokens);
    if (resp && dropped > 0) {
        resp->input_truncated = true;
        resp->input_dropped_messages = (uint32_t)dropped;
    }
    svc_attest(svc, reqm->model, hit.model);
    update_cost_tracking(svc->cost, llm_usage_state_path(), hit.model, resp);

    cache_store_hit(svc, ns_hint, reqm, cache_text, cache_key, hit.model, resp);

    *out_response = resp;
    AIRY_FREE(cache_text);
    AIRY_FREE(cache_key);
    return AIRY_OK;
}

int llm_service_complete(llm_service_t *svc, const llm_request_config_t *manager,
                         llm_response_t **out_response)
{
    if (!svc)
        return AIRY_ERR_INVALID_PARAM;

    cfg_probe(svc);

    uint32_t gen = 0;
    int erc = req_enter(svc, &gen, "llm_service_complete");
    if (erc != 0)
        return erc;

    int rc = complete_impl(svc, manager, out_response);
    if (req_leave(svc, gen, out_response) && rc == AIRY_OK)
        rc = AIRY_ERR_BUSY;
    count_outcome(svc, rc, manager);
    return rc;
}

static int stream_impl(llm_service_t *svc, const llm_request_config_t *manager,
                       llm_stream_callback_t callback, void *callback_data,
                       llm_response_t **out_response)
{
    int grc = req_guard(svc, manager, callback != NULL, "STREAM", "llm_service_complete_stream");
    if (grc != AIRY_OK)
        return grc;

    llm_route_request_t req;
    svc_route_req(svc, manager, true, &req);

    int perr = AIRY_ERR_LLM_INVALID_MODEL;
    const provider_t *prov =
        svc_pick(svc, manager, &req, "llm_service_complete_stream", true, &perr);
    if (!prov)
        return perr;

    /* P0-2：与 complete 同口径裁剪；流式没有缓存键，只需重建选路请求。 */
    llm_request_config_t eff = *manager;
    size_t dropped = trim_input_window(&eff, prov);
    if (dropped > 0)
        svc_route_req(svc, &eff, true, &req);
    const llm_request_config_t *reqm = &eff;

    log_routing_prelude(reqm, "stream_user_specified");

    stream_ctx_t sc = {.cb = callback, .ud = callback_data, .sent = 0};
    svc_hit_t hit;
    __builtin_memset(&hit, 0, sizeof(hit));
    llm_response_t *resp = NULL;

    int ret = svc_chain_run(svc, reqm, &req, prov, stream_attempt, &sc, stream_sent, &resp, &hit);
    if (ret != AIRY_OK)
        return ret;

    if (resp) {
        note_truncation(resp, hit.model, hit.max_tokens, reqm->max_tokens);
        if (dropped > 0) {
            resp->input_truncated = true;
            resp->input_dropped_messages = (uint32_t)dropped;
        }
        svc_attest(svc, reqm->model, hit.model);
        update_cost_tracking(svc->cost, llm_usage_state_path(), hit.model, resp);
    }

    if (out_response)
        *out_response = resp;
    else
        llm_response_free(resp);
    return AIRY_OK;
}

int llm_service_complete_stream(llm_service_t *svc, const llm_request_config_t *manager,
                                llm_stream_callback_t callback, void *callback_data,
                                llm_response_t **out_response)
{
    if (!svc)
        return AIRY_ERR_INVALID_PARAM;

    cfg_probe(svc);

    uint32_t gen = 0;
    int erc = req_enter(svc, &gen, "llm_service_complete_stream");
    if (erc != 0)
        return erc;

    int rc = stream_impl(svc, manager, callback, callback_data, out_response);
    if (req_leave(svc, gen, out_response) && rc == AIRY_OK) {
        /* 已下发的分片无法追回，但聚合结果同样不得回流。 */
        rc = AIRY_ERR_BUSY;
    }
    count_outcome(svc, rc, manager);
    return rc;
}

/* OpenAI 兼容：仅 Bearer 鉴权，Content-Type 由 core 统一附加。 */
static const provider_header_spec_t EMBEDDINGS_HEADERS = {.auth = PROVIDER_AUTH_BEARER};

/* 端点解析：显式模型优先，缺省回落服务默认模型；找不到即无可用端点。 */
static const provider_t *emb_prov(llm_service_t *svc, const char *model)
{
    const char *m = (model && model[0]) ? model : svc->default_model;
    const provider_t *prov = svc_find_prov(svc, m ? m : "");

    if (!prov || !prov->ctx)
        SVC_LOG_ERROR("embeddings: no provider for model=%s", m ? m : "(default)");
    return (prov && prov->ctx) ? prov : NULL;
}

/* 出网与回读：非 2xx 与传输失败都收敛为 AIRY_ERR_IO，响应体一次性转存，
 * 让调用方拿到与 HTTP 层解耦的 JSON 字符串。 */
static int emb_post(provider_base_ctx_t *base, const char *body, char **out_json)
{
    /* B16-S6：出网收敛到 providers/core 唯一入口，URL 拼装、头链、超时与
     * 重试全归 core，service 层不出现 curl_*。 */
    provider_request_t req = {
        .base = base,
        .path = "/embeddings",
        .headers = &EMBEDDINGS_HEADERS,
        .body = body,
    };
    provider_http_resp_t *resp = NULL;
    long http_code = 0;
    int rc = provider_http_exec(&req, &resp, &http_code);

    if (rc != AIRY_OK || !resp || http_code >= 400) {
        if (rc == AIRY_OK && resp)
            SVC_LOG_WARN("embeddings: upstream HTTP %ld api_base=%s", http_code, base->api_base);
        else
            SVC_LOG_ERROR("embeddings: HTTP request failed api_base=%s rc=%d", base->api_base, rc);
        provider_http_resp_free(resp);
        return AIRY_ERR_IO;
    }

    *out_json = AIRY_STRDUP(resp->data ? resp->data : "{}");
    provider_http_resp_free(resp);
    return *out_json ? AIRY_SUCCESS : AIRY_ERR_OUT_OF_MEMORY;
}

static int emb_impl(llm_service_t *svc, const char *model, const char *request_body, char **out_json)
{
    if (!svc || !request_body || !request_body[0] || !out_json)
        return AIRY_ERR_INVALID_PARAM;
    *out_json = NULL;

    const provider_t *prov = emb_prov(svc, model);
    if (!prov) {
        int rc = svc_pick_error(svc);
        SVC_LOG_ERROR("C-L02: SVC: EMBEDDINGS-FAIL model=%s, error=%s, STACK: emb_impl",
                      model ? model : "(null)",
                      rc == AIRY_ERR_LLM_NO_PROVIDER ? "NO_PROVIDER" : "INVALID_MODEL");
        return rc;
    }

    provider_base_ctx_t *base = provider_base_ctx(prov->ctx);
    provider_refresh_api_key(base);

    if (!base->api_base[0]) {
        SVC_LOG_ERROR("embeddings: empty api_base for provider=%s", prov->name ? prov->name : "?");
        return AIRY_ERR_INVALID_PARAM;
    }
    return emb_post(base, request_body, out_json);
}

int llm_service_embeddings(llm_service_t *svc, const char *model, const char *request_body,
                           char **out_json)
{
    if (!svc)
        return AIRY_ERR_INVALID_PARAM;

    cfg_probe(svc);

    uint32_t gen = 0;
    int erc = req_enter(svc, &gen, "llm_service_embeddings");
    if (erc != 0)
        return erc;

    int rc = emb_impl(svc, model, request_body, out_json);
    if (!svc_swap_leave(&svc->swap, gen)) {
        if (out_json && *out_json) {
            AIRY_FREE(*out_json);
            *out_json = NULL;
        }
        SVC_LOG_WARN("C-L02: SVC: embeddings dropped — model generation advanced mid-request");
        if (rc == AIRY_SUCCESS)
            rc = AIRY_ERR_BUSY;
    }
    return rc;
}
