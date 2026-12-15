// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file http.c
 * @brief Provider 公共 HTTP 传输层（非流式 POST）。
 *
 * 域拆分自 provider.c（2026-08-27）：HTTP 请求执行 / 超时 / 响应体累积与
 * 释放；重试循环壳于 c8 收敛到 retry.c。SSE 流式传输见 sse.c；请求装配
 * 与出网分发见 http_exec.c。
 */

#include "airy_memory.h"
#include "error.h"
#include "airy_prov/provider_http.h"
#include "airy_prov/provider_retry.h"
#include "platform_misc.h" /* airy_file_exists：CA 包位置探测（跨平台存在性判据） */
#include "svc_logger.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

void provider_http_resp_free(provider_http_resp_t *resp)
{
    if (resp) {
        AIRY_FREE(resp->data);
        AIRY_FREE(resp);
    }
}

static size_t http_write_callback(void *contents, size_t size, size_t nmemb, void *userp)
{
    size_t realsize = size * nmemb;
    provider_http_resp_t *mem = (provider_http_resp_t *)userp;

    size_t new_size = mem->size + realsize + 1;
    if (new_size > mem->capacity) {
        size_t new_cap = mem->capacity * 2;
        if (new_cap < new_size)
            new_cap = new_size;

        char *ptr = (char *)AIRY_REALLOC(mem->data, new_cap);
        if (!ptr)
            return 0;

        mem->data = ptr;
        mem->capacity = new_cap;
    }

    __builtin_memcpy(&(mem->data[mem->size]), contents, realsize);
    mem->size += realsize;
    mem->data[mem->size] = '\0';
    return realsize;
}

/* 连接阶段与读空闲的缺省值见 provider_transport.h。连接超时不设的后果是
 * "网络总接不通"：DNS 无应答或 TCP SYN 被丢弃时 libcurl 会一直等到总预算
 * 耗尽；流式读空闲不设的后果是"连接活着但上游不再产出"被当作成功回复——
 * 这是比超时更难发现的一类错误。两者都可按环境变量覆盖。 */
static const char *env_first_set(const char *const *names, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        const char *v = getenv(names[i]);
        if (v && v[0])
            return v;
    }
    return NULL;
}

/* 发行包自带 libcurl/libgnutls，其编译期默认 CA 路径取自构建机（Debian 系
 * /etc/ssl/certs/ca-certificates.crt）。RHEL 系（含 AirymaxOS）无此路径，
 * TLS 握手以 CACERT_BADFILE 失败，而同一凭据直连可得 200。故无环境覆盖时
 * 按标准位置探测，命中即以 CAINFO 显式指定，使二进制不依赖构建机布局。 */
static const char *ca_bundle_probe(void)
{
    static const char *const paths[] = {
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
        "/etc/ssl/cert.pem",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        if (airy_file_exists(paths[i]))
            return paths[i];
    }
    return NULL;
}

static long env_long(const char *name, long def)
{
    const char *v = getenv(name);
    if (!v || !v[0])
        return def;
    long parsed = strtol(v, NULL, 10);
    return parsed > 0 ? parsed : def;
}

void provider_http_setup(CURL *curl, double timeout_sec, double read_idle_sec)
{
    if (!curl)
        return;

    long total_sec = (long)timeout_sec;
    long connect_sec = env_long("AIRY_HTTP_CONNECT_TIMEOUT", (long)PROVIDER_CONNECT_TIMEOUT_SEC);

    if (total_sec > 0 && connect_sec >= total_sec)
        connect_sec = total_sec > 1 ? total_sec - 1 : 1;

    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, total_sec);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_sec);
    /* 读空闲判据只对流式成立：流式的产出节律就是上游是否活着，零字节
     * 持续即停摆。非流式请求整段生成期间响应体零字节是正常形态，此时
     * 判据只有反作用——健康的长生成被当作 STALL 提前判死，且读空闲被
     * 钳制为「严格小于总预算」，实际上限反落到总预算上。故调用方以
     * read_idle_sec <= 0 声明「本形态无产出节律」，此处关闭判据，由
     * CURLOPT_TIMEOUT 单独兜底。 */
    if (read_idle_sec <= 0.0) {
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 0L);
    } else {
        long idle_sec = env_long("AIRY_HTTP_READ_IDLE", (long)read_idle_sec);
        /* 读空闲须严格早于总预算，否则停滞永远由总预算先判定，STALL 计数失效。 */
        if (total_sec > 0 && idle_sec >= total_sec)
            idle_sec = total_sec > 1 ? total_sec - 1 : 1;
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, idle_sec);
    }
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    static const char *const proxy_names[] = {"AIRY_HTTP_PROXY", "HTTPS_PROXY", "https_proxy",
                                              "ALL_PROXY",       "all_proxy",   "HTTP_PROXY",
                                              "http_proxy"};
    const char *proxy = env_first_set(proxy_names, sizeof(proxy_names) / sizeof(proxy_names[0]));
    if (proxy)
        curl_easy_setopt(curl, CURLOPT_PROXY, proxy);

    static const char *const ca_names[] = {"AIRY_HTTP_CAINFO", "CURL_CA_BUNDLE", "SSL_CERT_FILE"};
    const char *ca = env_first_set(ca_names, sizeof(ca_names) / sizeof(ca_names[0]));
    if (!ca)
        ca = ca_bundle_probe();
    if (ca)
        curl_easy_setopt(curl, CURLOPT_CAINFO, ca);
}

const char *provider_http_diag(CURLcode code)
{
    switch (code) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
        return "DNS_FAIL";
    case CURLE_COULDNT_CONNECT:
        return "CONNECT_FAIL";
    case CURLE_OPERATION_TIMEDOUT:
        return "TIMEOUT";
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_SSL_CACERT_BADFILE:
        return "TLS_FAIL";
    case CURLE_PROXY:
        return "PROXY_FAIL";
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
        return "NET_IO_FAIL";
    default:
        return "OTHER";
    }
}

/* 超时三拆的传输侧判据。连接从未建立（CONNECT_TIME 为 0）说明请求未送达，
 * 可安全重试；总耗时已贴近整轮预算说明是预算不足而非上游停摆；其余情形为
 * 连接已建立但上游停止产出。用 double 版 CURLINFO 而非 _TIME_T 版，兼容旧
 * libcurl 与三端构建。 */
prov_tmo_t provider_tmo_class(CURL *curl, double budget_sec)
{
    if (!curl)
        return PROV_TMO_KIND_N;

    double total = 0.0;
    double connect = 0.0;
    if (curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &total) != CURLE_OK)
        total = 0.0;
    if (curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME, &connect) != CURLE_OK)
        connect = 0.0;

    if (connect <= 0.0)
        return PROV_TMO_CONNECT;
    if (budget_sec > 0.0 && total >= budget_sec - 1.0)
        return PROV_TMO_TOTAL;
    return PROV_TMO_STALL;
}

void prov_http_done(CURL *curl, double budget_sec, CURLcode res, int *out_tmo)
{
    if (res == CURLE_OPERATION_TIMEDOUT) {
        prov_tmo_t kind = provider_tmo_class(curl, budget_sec);
        *out_tmo = (int)kind;
        if (kind != PROV_TMO_KIND_N)
            prov_stat_hit(kind);
    }
    curl_easy_cleanup(curl);
}

/* 非流式单次尝试的上下文：写回调绑定到响应缓冲。 */
typedef struct {
    const char *url;
    struct curl_slist *headers;
    const char *body;
    double timeout_sec;
    provider_http_resp_t *resp;
} http_try_ctx_t;

static provider_attempt_t http_try(void *ud, int retry, double left_sec, CURLcode *out_res,
                                   long *out_http_code, int *out_tmo)
{
    http_try_ctx_t *ctx = (http_try_ctx_t *)ud;

    CURL *curl = curl_easy_init();
    if (!curl) {
        SVC_LOG_ERROR("C-L02: PROVIDER: HTTP-POST-FAIL url=%s errno=%d retry=%d "
                      "STACK: http_try curl_easy_init",
                      ctx->url, errno, retry);
        return PROVIDER_TRY_FATAL;
    }

    curl_easy_setopt(curl, CURLOPT_URL, ctx->url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, ctx->body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, ctx->headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, ctx->resp);
    /* 首试给足全额预算；重试用整轮剩余墙钟，避免单次尝试越过总预算。
     * 非流式响应体在生成结束后一次到达，无产出节律可判，读空闲传 0 关闭。 */
    double budget = retry == 0 ? ctx->timeout_sec : left_sec;
    provider_http_setup(curl, budget, 0.0);

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, out_http_code);
    prov_http_done(curl, budget, res, out_tmo);

    *out_res = res;
    return res == CURLE_OK ? PROVIDER_TRY_DONE : PROVIDER_TRY_FAILED;
}

/* 重试前丢弃上一次尝试可能已写入的部分响应体。 */
static void http_try_reset(void *ud)
{
    provider_http_resp_t *resp = ((http_try_ctx_t *)ud)->resp;
    AIRY_FREE(resp->data);
    resp->data = NULL;
    resp->size = 0;
    resp->capacity = 0;
}

int provider_http_post(const char *url, struct curl_slist *headers, const char *body,
                       double timeout_sec, int max_retries, provider_retry_class_t retry_class,
                       int idempotent, provider_http_resp_t **out_response, long *out_http_code)
{
    if (!url || !body || !out_response || !out_http_code) {
        errno = EINVAL;
        return AIRY_ERR_INVALID_PARAM;
    }

    provider_http_resp_t *resp = (provider_http_resp_t *)AIRY_CALLOC(1, sizeof(*resp));
    if (!resp)
        return AIRY_ERR_OUT_OF_MEMORY;

    http_try_ctx_t ctx = {
        .url = url,
        .headers = headers,
        .body = body,
        .timeout_sec = timeout_sec,
        .resp = resp,
    };
    provider_retry_cfg_t cfg = {
        .tag = "HTTP-POST",
        .url = url,
        .timeout_sec = timeout_sec,
        .max_retries = max_retries,
        .retry_class = retry_class,
        .idempotent = idempotent,
        .attempt = http_try,
        .gate = NULL,
        .reset = http_try_reset,
        .ud = &ctx,
    };

    CURLcode res = CURLE_OK;
    long http_code = 0;
    int tmo = (int)PROV_TMO_KIND_N;
    int rc = provider_retry_run(&cfg, &res, &http_code, &tmo);
    if (rc != AIRY_OK || res != CURLE_OK) {
        provider_http_resp_free(resp);
        if (rc != AIRY_OK)
            return rc;
        if (res != CURLE_OPERATION_TIMEDOUT)
            return AIRY_ERR_IO;
        /* 停摆可被上层按幂等性重试；总预算耗尽不可重试；连接未建立按 I/O 处理。 */
        if (tmo == (int)PROV_TMO_STALL)
            return AIRY_ERR_LLM_STREAM_STALL;
        if (tmo == (int)PROV_TMO_TOTAL)
            return AIRY_ETIMEDOUT;
        return AIRY_ERR_IO;
    }

    *out_response = resp;
    *out_http_code = http_code;
    return AIRY_OK;
}

int provider_url_join(const char *api_base, const char *path, char *out, size_t out_size)
{
    if (!api_base || !path || !out || out_size == 0) {
        errno = EINVAL;
        return AIRY_ERR_INVALID_PARAM;
    }

    size_t blen = strlen(api_base);
    while (blen > 0 && (api_base[blen - 1] == '/' || api_base[blen - 1] == '\\'))
        blen--;
    if (blen == 0) {
        errno = EINVAL;
        return AIRY_ERR_INVALID_PARAM;
    }

    int n = snprintf(out, out_size, "%.*s%s", (int)blen, api_base, path);
    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return AIRY_ERR_INVALID_PARAM;
    }
    return AIRY_OK;
}

/* 单发 GET（不重试）：幂等只读请求。健康探测对同一不可达端点反复重试没有
 * 意义——它只会把"端点是否可用"的结论推迟到探测窗口之外，且探测本身运行
 * 在线程池 worker 上，重试会长期占用 worker。故此处有意不经 retry 壳。 */
int provider_http_get(const char *url, struct curl_slist *headers, double timeout_sec,
                      provider_http_resp_t **out_response, long *out_http_code)
{
    if (!url || !out_response || !out_http_code) {
        errno = EINVAL;
        return AIRY_ERR_INVALID_PARAM;
    }

    provider_http_resp_t *resp = (provider_http_resp_t *)AIRY_CALLOC(1, sizeof(*resp));
    if (!resp)
        return AIRY_ERR_OUT_OF_MEMORY;

    CURL *curl = curl_easy_init();
    if (!curl) {
        AIRY_FREE(resp);
        return AIRY_ERR_IO;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, resp);
    /* 健康探测是幂等只读单发，响应即到；读空闲传 0 关闭。 */
    provider_http_setup(curl, timeout_sec, 0.0);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    if (res == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        SVC_LOG_DEBUG("C-L02: PROVIDER: HTTP-GET-FAIL url=%s diag=%s", url,
                      provider_http_diag(res));
        provider_http_resp_free(resp);
        return AIRY_ERR_IO;
    }

    *out_response = resp;
    *out_http_code = http_code;
    return AIRY_OK;
}

/* R-1 / N-3：provider HTTP 状态码 → airy 错误码归一（流式与非流式共用
 * SSoT）。401/403 归鉴权失败、429 归限流，避免笼统的"网络请求失败"掩盖
 * 根因；400/422 是 provider 明确拒绝请求体，归专用码以便跳过外层重试。
 * 503 表示端点尚未就绪（自托管推理正在加载权重、上游正在重启），与真实
 * 传输故障是两种事实，归 SVC_NOT_READY 让健康账与日志分别呈现。
 * http_code == 0 表示请求未达上游，返回 fallback。 */
int provider_http_err_map(long http_code, int fallback)
{
    switch (http_code) {
    case 401:
    case 403:
        return AIRY_ERR_LLM_AUTH_FAIL;
    case 429:
        return AIRY_ERR_LLM_RATE_LIMIT;
    case 400:
    case 422:
        return AIRY_ERR_LLM_BAD_REQUEST;
    case 503:
        return AIRY_ERR_SVC_NOT_READY;
    default:
        return fallback;
    }
}

/* 状态码 → 日志诊断串（与 err_map 配套，收敛各适配器 DIAGNOSIS= 分支）。 */
const char *provider_http_err_diag(long http_code)
{
    switch (http_code) {
    case 401:
    case 403:
        return "auth_failed";
    case 429:
        return "rate_limit_exhausted";
    case 400:
    case 422:
        return "request_body_rejected";
    case 503:
        return "endpoint_not_ready";
    case 0:
        return "transport_error";
    default:
        return "http_error";
    }
}

