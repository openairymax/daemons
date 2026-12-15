/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file builtin_net_search.c
 * @brief Built-in tool web_search: configurable JSON provider first,
 *        Bing / DuckDuckGo HTML scraping only as a fallback.
 *
 *        params: query (required), max_results (optional, capped at 8)
 *        output: title / URL / summary groups, line-separated
 *
 *        Provider configuration (environment, read per call):
 *          AIRY_WEB_SEARCH_ENDPOINT  JSON API URL template containing %s for
 *                                    the URL-encoded query; without %s the
 *                                    query is appended as ?q=/&q=
 *          AIRY_WEB_SEARCH_KEY       optional credential
 *          AIRY_WEB_SEARCH_AUTH      how the key is sent: bearer (default),
 *                                    x-api-key, both, or none; any other
 *                                    value is rejected (fail-closed)
 *
 *        When a provider is configured but unreachable and the SERP
 *        fallback also fails, the tool returns an explicit offline error
 *        instead of a generic soft empty result.
 *
 *        纯文本/JSON 解析与中文查询改写域拆至 builtin_net_parse.c，本单元
 *        保留 provider 配置校验、网络请求与搜索编排。
 */

#include "builtin/builtin_net_internal.h"

#include "airy_prov/provider_transport.h"

#define BUILTIN_WEBSEARCH_MAX 8

/* 搜索后端描述表：URL 模板 + 请求预算 + 结果/摘要正则。两家 SERP 的
 * 差异全部收敛在此，抓取与解析骨架只有一份。
 *
 * Bing 排首位：多数网络下响应快。--max-time 12s（shell 15s）是为串联
 * 预算服务——Bing 失败后还要试 DDG，两段必须压在 30s RPC 内（原
 * 20s+8s 会超）。
 *
 * POSIX ERE（glibc regcomp REG_EXTENDED）不支持非贪婪 `.*?`——它会被解析
 * 为贪婪 `.*` 加可选字面 `?`，一次匹配就吞掉整页所有结果（实测 Bing
 * SERP 10 条被压成 1 条巨型 blob）。标题/摘要文本用
 * `[^<]*(<(/?(strong|b|em))[^>]*>[^<]*)*` 跨强调标签提取（关键词包在
 * <strong> 中），标签迭代仅限强调标签，不会吞掉下一结果的
 * `<h2>/<a>/</a>`，从而逐条干净截断。 */
#define WEB_SEARCH_UA "Mozilla/5.0 (compatible; AirymaxRT/0.1.2 web_search)"
#define WEB_SEARCH_TXT "[^<]*(<(/?(strong|b|em))[^>]*>[^<]*)*"

typedef struct {
    const char *url_fmt;
    int shell_ms;
    const char *res_re;
    const char *snip_re;
} web_src_t;

static const web_src_t WEB_SRC_BING = {
    "https://www.bing.com/search?q=%s",
    15000,
    "<h2[^>]*><a[^>]*href=\"([^\"]+)\"[^>]*>(" WEB_SEARCH_TXT ")</a></h2>",
    "class=\"b_lineclamp[^\"]*\"[^>]*>(" WEB_SEARCH_TXT ")</p>",
};

static const web_src_t WEB_SRC_DDG = {
    "https://html.duckduckgo.com/html/?q=%s",
    10000,
    "class=\"result__a\" href=\"([^\"]+)\"[^>]*>(" WEB_SEARCH_TXT ")</a>",
    "class=\"result__snippet\"[^>]*>(" WEB_SEARCH_TXT ")</a>",
};

/* ---------------------------------------------------------------------------
 * 可配置 JSON provider（S-P1-06）
 * ------------------------------------------------------------------------- */

/* endpoint 只允许 http(s) 且不得含易混字符（配置卫生）。 */
static int ep_check(const char *ep)
{
    if (!ep || !ep[0])
        return -1;
    if (strpbrk(ep, "'\"`$\\") != NULL)
        return -1;
    return (strncmp(ep, "http://", 7) == 0 || strncmp(ep, "https://", 8) == 0) ? 0 : -1;
}

/* key 只允许 token 安全字符，避免写入请求头时形成注入面。 */
static int key_check(const char *k)
{
    for (const unsigned char *p = (const unsigned char *)k; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))
            continue;
        if (strchr("._~+/=-", *p) != NULL)
            continue;
        return -1;
    }
    return 0;
}

static int search_cfg_bad(const char *ep, const char *key)
{
    return (ep_check(ep) != 0 || (key[0] && key_check(key) != 0)) ? 1 : 0;
}

static int provider_url(const char *ep, const char *enc, char *url, size_t cap)
{
    int w;
    if (strstr(ep, "%s") != NULL)
        w = snprintf(url, cap, ep, enc);
    else
        w = snprintf(url, cap, "%s%sq=%s", ep, strchr(ep, '?') ? "&" : "?", enc);
    return (w > 0 && (size_t)w < cap) ? 0 : -1;
}

/* 只发配置指定的那一种鉴权头；both 是显式的兼容开关，none 允许
 * 依赖 endpoint 内的令牌（如 ?key=）。空 key 不追加任何鉴权头。 */
static struct curl_slist *provider_auth_hdr(struct curl_slist *hdr, const char *key,
                                                const char *scheme)
{
    char line[640];
    if (!key[0] || strcmp(scheme, "none") == 0)
        return hdr;
    if (strcmp(scheme, "bearer") == 0 || strcmp(scheme, "both") == 0) {
        snprintf(line, sizeof(line), "Authorization: Bearer %s", key);
        hdr = curl_slist_append(hdr, line);
    }
    if (strcmp(scheme, "x-api-key") == 0 || strcmp(scheme, "both") == 0) {
        snprintf(line, sizeof(line), "X-API-Key: %s", key);
        hdr = curl_slist_append(hdr, line);
    }
    return hdr;
}

/* 返回 0=拿到结果，-1=网络/解析失败（调用方转入 SERP 兜底）。 */
static int provider_run(const char *query, int max, char *buf, size_t *len, int *count)
{
    char ep[2048], key[512], enc[2048], url[4096];
    char scheme[16];

    if (!net_cfg_provider(ep, sizeof(ep), key, sizeof(key)))
        return -1;
    if (search_cfg_bad(ep, key))
        return -1;
    if (net_cfg_auth(scheme, sizeof(scheme)) != 0)
        return -1;
    builtin_url_encode(query, enc, sizeof(enc));
    if (provider_url(ep, enc, url, sizeof(url)) != 0)
        return -1;

    struct curl_slist *hdr = curl_slist_append(NULL, "User-Agent: " WEB_SEARCH_UA);
    hdr = curl_slist_append(hdr, "Accept: application/json");
    hdr = provider_auth_hdr(hdr, key, scheme);

    net_http_req_t req;
    req.url = url;
    req.headers = hdr;
    req.timeout_ms = 18000;
    net_http_resp_t rsp = {0};
    int rc = net_http_get(&req, &rsp);
    if (hdr)
        curl_slist_free_all(hdr);
    if (rc != 0 || rsp.exit_code != 0 || !rsp.body) {
        AIRY_FREE(rsp.body);
        return -1;
    }
    int got = net_search_json(rsp.body, max, buf, BUILTIN_OUTPUT_CAP, len);
    AIRY_FREE(rsp.body);
    *count = got;
    return (got > 0) ? 0 : -1;
}

static int web_search_via(const web_src_t *src, const char *query, int max_results, char *buf,
                          size_t buf_cap, size_t *buf_len, int *count)
{
    char enc[2048], url[4096];
    builtin_url_encode(query, enc, sizeof(enc));
    snprintf(url, sizeof(url), src->url_fmt, enc);
    struct curl_slist *hdr = curl_slist_append(NULL, "User-Agent: " WEB_SEARCH_UA);

    net_http_req_t req;
    req.url = url;
    req.headers = hdr;
    req.timeout_ms = (uint32_t)src->shell_ms;
    net_http_resp_t rsp = {0};
    int rc = net_http_get(&req, &rsp);
    if (hdr)
        curl_slist_free_all(hdr);
    if (rc != 0 || rsp.exit_code != 0 || !rsp.body) {
        AIRY_FREE(rsp.body);
        return -1;
    }
    int rc2 = web_search_extract(rsp.body, src->res_re, src->snip_re, max_results, buf, buf_cap,
                                 buf_len, count);
    AIRY_FREE(rsp.body);
    return rc2;
}

/* 搜索编排：可配置 provider → Bing → DuckDuckGo → 退化查询改写重试；
 * SERP 仅作为 provider 未配置或失败时的兜底。返回最终条目数。 */
static int search_run(const char *query, int max_results, uint64_t deadline, char *buf,
                      size_t *buf_len, int *count)
{
    if (net_cfg_provider(NULL, 0, NULL, 0)) {
        if (provider_run(query, max_results, buf, buf_len, count) == 0 && *count > 0)
            return *count;
        *buf_len = 0; /* provider 失败/无结果：清空后走 SERP 兜底 */
        *count = 0;
        if (builtin_deadline_hit(deadline))
            return 0;
    }

    int got = (web_search_via(&WEB_SRC_BING, query, max_results, buf, BUILTIN_OUTPUT_CAP, buf_len,
                              count) == 0 &&
               *count > 0);
    if (!got) {
        if (!builtin_deadline_hit(deadline))
            web_search_via(&WEB_SRC_DDG, query, max_results, buf, BUILTIN_OUTPUT_CAP, buf_len,
                           count);
        return *count;
    }
    if (!web_search_results_degraded(buf) || builtin_deadline_hit(deadline))
        return *count;

    /* Bing 命中但结果是汉字字典/词条（中文长查询分词退化）：改写查询后
     * 重试；改写仍退化/失败则清空走 DDG 兜底（2026-08-20）。 */
    char rq[2048];
    int rewrote = web_search_rewrite_query(query, rq, sizeof(rq));
    *buf_len = 0;
    *count = 0;
    if (rewrote && web_search_via(&WEB_SRC_BING, rq, max_results, buf, BUILTIN_OUTPUT_CAP,
                                  buf_len, count) == 0 &&
        *count > 0 && !web_search_results_degraded(buf))
        return *count;
    *buf_len = 0;
    *count = 0;
    web_search_via(&WEB_SRC_DDG, query, max_results, buf, BUILTIN_OUTPUT_CAP, buf_len, count);
    return *count;
}

int web_search_tool(const char *params_json, uint32_t timeout_ms, tool_result_t *res)
{
    CJSON_PARSE_GUARD(root, params_json, {
        return btool_fail(res, AIRY_ERR_PARSE_ERROR, "Invalid params JSON");
    });
    cJSON *q = cJSON_GetObjectItem(root, "query");
    if (!cJSON_IsString(q) || !q->valuestring || !q->valuestring[0])
        return btool_fail(res, AIRY_ERR_INVALID_PARAM, "Missing string parameter: query");
    cJSON *mr = cJSON_GetObjectItem(root, "max_results");
    int max_results =
        (cJSON_IsNumber(mr) && mr->valueint > 0) ? mr->valueint : BUILTIN_WEBSEARCH_MAX;
    if (max_results > BUILTIN_WEBSEARCH_MAX)
        max_results = BUILTIN_WEBSEARCH_MAX;

    char ep[2048], key[512];
    char auth_scheme[16];
    int has_provider = net_cfg_provider(ep, sizeof(ep), key, sizeof(key));
    if (has_provider && search_cfg_bad(ep, key))
        return btool_fail(res, AIRY_ERR_INVALID_PARAM,
                          "Invalid AIRY_WEB_SEARCH_ENDPOINT/KEY (endpoint must be http(s) "
                          "without quotes; key must be token-safe)");
    if (has_provider && net_cfg_auth(auth_scheme, sizeof(auth_scheme)) != 0)
        return btool_fail(res, AIRY_ERR_INVALID_PARAM,
                          "Invalid AIRY_WEB_SEARCH_AUTH (allowed: bearer, x-api-key, both, none)");

    char *buf = (char *)AIRY_CALLOC(BUILTIN_OUTPUT_CAP, 1);
    if (!buf) return btool_fail(res, AIRY_ERR_OUT_OF_MEMORY, "Out of memory");
    size_t buf_len = 0;
    int count = 0;

    /* Primary path: the configured provider (when present). SERP scraping is
     * only a fallback for networks where the provider is blocked or absent.
     * Each endpoint is given a tight --max-time so an unreachable search
     * provider cannot stall the IPC round trip beyond the agent's 30s
     * timeout. The stage budget (timeout_ms) gates the fallbacks so the sum
     * of retries stays within the executor's per-tool budget. */
    (void)search_run(q->valuestring, max_results, builtin_deadline_ms(timeout_ms), buf, &buf_len,
                     &count);

    if (count == 0) {
        AIRY_FREE(buf);
        res->exit_code = 1;
        if (has_provider)
            return btool_fail(res, AIRY_ERR_IO,
                              "web_search offline: configured provider unreachable and SERP "
                              "fallback failed");
        return btool_fail(res, AIRY_ERR_IO,
                          "web_search offline: no provider configured (set "
                          "AIRY_WEB_SEARCH_ENDPOINT) and SERP fallback failed");
    }
    return btool_okout(res, buf);
}
