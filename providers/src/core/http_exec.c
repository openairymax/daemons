// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file http_exec.c
 * @brief Provider HTTP 请求装配与出网分发域：头链装配、预算推导与形态分派
 *
 * 自 http.c 拆分（0.1.21 G24）：HTTP 传输原语、单发与重试执行保留在
 * http.c；本件承接头链装配、端点附加头、未配置密钥告警与出网形态分派。
 */

#include "airy_memory.h"
#include "error.h"
#include "airy_prov/rate_limit.h" /* provider_http_exec 的限流分支（provider_request_t.rl） */
#include "airy_prov/secrets.h" /* explicit_bzero SSoT shim：macOS/Windows 无系统声明 */
#include "airy_prov/provider_http.h"
#include "airy_prov/provider_retry.h"
#include "airy_prov/prov_stat.h"
#include "svc_logger.h"
#include "sync.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/* 端点附加头：配置注入的 "Name: value" 列表（';' 或换行分隔），逐条裁剪
 * 空白后并入头链；不含冒号或为空的行丢弃，避免把坏配置变成坏请求。 */
static struct curl_slist *headers_add_extra(struct curl_slist *headers, const char *raw)
{
    char buf[512];
    if (!raw || !raw[0])
        return headers;
    AIRY_STRNCPY_TERM(buf, raw, sizeof(buf));

    for (char *p = buf, *sep; p && *p; p = sep ? sep + 1 : NULL) {
        sep = strpbrk(p, ";\n");
        if (sep)
            *sep = '\0';
        while (*p == ' ' || *p == '\t')
            ++p;
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r'))
            p[--n] = '\0';
        if (*p && strchr(p, ':'))
            headers = curl_slist_append(headers, p);
    }
    return headers;
}

/* R-1：未配置密钥的正常形态（本地无鉴权端点走 PROVIDER_AUTH_NONE，但云
 * 端点漏配 api_key 时每次请求都会走到这里）。逐请求重复告警只会淹没日志、
 * 失去诊断价值，故同一端点进程内只记一次；首次记录保留完整 api_base 与
 * 处置提示，后续请求静默。CAS 闩无锁，不与任何既有锁构成反序。 */
static void note_no_key(provider_base_ctx_t *base)
{
    if (!sync_atomic_cas(&base->unauth_logged, 0, 1))
        return;
    SVC_LOG_INFO("C-L02: PROVIDER: no API key configured for api_base=%s — sending "
                 "unauthenticated requests (reported once per endpoint)",
                 base->api_base);
}

/* 头链装配 SSoT（B16-S3.1）：鉴权样式 + Content-Type + 端点附加头。适配层
 * 只声明 provider_header_spec_t，拼装、鉴权缓冲擦除与头链释放全部由本件兜住
 * （provider_http_exec 出口统一 free），故适配层不出现任何 curl_* 调用。 */
static struct curl_slist *provider_headers_build(const provider_base_ctx_t *base,
                                                 const provider_header_spec_t *spec)
{
    struct curl_slist *headers = NULL;

    if (spec && spec->auth != PROVIDER_AUTH_NONE) {
        if (base->api_key[0]) {
            char auth_header[1024];
            snprintf(auth_header, sizeof(auth_header),
                     spec->auth == PROVIDER_AUTH_X_API_KEY ? "x-api-key: %s"
                                                           : "Authorization: Bearer %s",
                     base->api_key);
            headers = curl_slist_append(headers, auth_header);
            explicit_bzero(auth_header, sizeof(auth_header));
        } else {
            /* R-1：未配置密钥时不拼空凭据——部分网关会因空 Bearer 返回难以定位
             * 的 400/401。无鉴权的本地端点用 PROVIDER_AUTH_NONE，不进本分支，
             * 因此不会产生本告警噪音。去重闩是端点侧的可变簿记（与 inflight
             * 同类），故此处去 const 后置位。 */
            note_no_key((provider_base_ctx_t *)base);
        }
    }

    headers = curl_slist_append(headers, "Content-Type: application/json");

    if (spec) {
        for (size_t i = 0; i < spec->extra_count; ++i)
            headers = curl_slist_append(headers, spec->extra[i]);
    }

    headers = headers_add_extra(headers, base->extra_headers);

    return headers;
}

double provider_budget_sec(const provider_base_ctx_t *base)
{
    if (!base)
        return PROVIDER_READ_IDLE_SEC;
    /* timeout_sec 为 0（自动预算端点）或 timeout_auto 置位时，均由实测
     * 时延 p99 推导；两者是同一条规则的两种表达，此处一并兜住。 */
    if (base->timeout_auto || base->timeout_sec <= 0.0)
        return prov_tmo_auto(base->name);
    return base->timeout_sec;
}

static int exec_args_ok(const provider_request_t *req, provider_http_resp_t *const *out_response,
                        const long *out_http_code, int streaming)
{
    if (!req || !req->base || !req->path || !req->body || !out_http_code)
        return 0;
    return streaming || out_response;
}

/* 出网形态四选一：SSE 流、裸流、带限流器的同步、普通同步。形态只由请求
 * 声明决定，与 URL/头/预算的装配无关，故独立于装配步骤。 */
static int exec_post(const provider_request_t *req, const char *url, struct curl_slist *headers,
                     double budget, provider_http_resp_t **out_response, long *out_http_code)
{
    if (req->on_event)
        return provider_http_post_stream_sse(url, headers, req->body, budget,
                                             req->base->max_retries, req->base->retry_class,
                                             req->idempotent, req->on_event, req->user_data,
                                             out_http_code);
    if (req->on_chunk)
        return provider_http_post_stream(url, headers, req->body, budget, req->base->max_retries,
                                         req->base->retry_class, req->idempotent, req->on_chunk,
                                         req->user_data, out_http_code);
    if (req->rl)
        return provider_http_request_with_retry(req->base, req->rl, url, headers, req->body, budget,
                                                req->idempotent, out_http_code, out_response);
    return provider_http_post(url, headers, req->body, budget, req->base->max_retries,
                              req->base->retry_class, req->idempotent, out_response, out_http_code);
}

int provider_http_exec(const provider_request_t *req, provider_http_resp_t **out_response,
                       long *out_http_code)
{
    int streaming = req && (req->on_event || req->on_chunk);
    if (!exec_args_ok(req, out_response, out_http_code, streaming)) {
        errno = EINVAL;
        return AIRY_ERR_INVALID_PARAM;
    }

    /* URL 拼装 SSoT（B16-S6）：api_base 尾部斜杠在此归一，调用方只声明
     * path（如 "/embeddings"），所有出网点共用 provider_url_join 一条规则。 */
    char url[1024];
    int join_rc = provider_url_join(req->base->api_base, req->path, url, sizeof(url));
    if (join_rc != AIRY_OK)
        return join_rc;

    struct curl_slist *headers = provider_headers_build(req->base, req->headers);

    /* 预算由请求侧决定（适配层按时延 p99 推导），未声明则回落 provider 预算。 */
    double budget = req->timeout_sec > 0.0 ? req->timeout_sec : provider_budget_sec(req->base);
    int rc = exec_post(req, url, headers, budget, out_response, out_http_code);

    if (headers)
        curl_slist_free_all(headers);
    return rc;
}

int prov_probe_get(const provider_base_ctx_t *base, const char *path,
                   const provider_header_spec_t *headers, double timeout_sec,
                   provider_http_resp_t **out_response, long *out_http_code)
{
    if (!base || !base->api_base[0] || !path || !out_http_code)
        return AIRY_ERR_INVALID_PARAM;

    char url[1024];
    int join_rc = provider_url_join(base->api_base, path, url, sizeof(url));
    if (join_rc != AIRY_OK)
        return join_rc;

    struct curl_slist *hdrs = provider_headers_build(base, headers);
    double budget = timeout_sec > 0.0 ? timeout_sec : PROVIDER_CONNECT_TIMEOUT_SEC;
    int rc = provider_http_get(url, hdrs, budget, out_response, out_http_code);
    if (hdrs)
        curl_slist_free_all(hdrs);
    return rc;
}
