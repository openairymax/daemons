// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file local.c
 * @brief 本地模型线格式适配器（Chat Completions 兼容端点，无鉴权）。
 *
 * W2 收口：本件自持的完整编排（出网、错误归一、流末装配）
 * 的逐字重复实现收敛归 B16-S3.3 五槽契约——四槽入口以两行 shim 交
 * core/adapter.c 通用 driver 唯一编排；请求装配/响应解析复用
 * core/envelope.c 的 Chat 协议件（default_model 参置空后交纯函数槽）。
 * 适配层只留线格式差异面（端点路径、自动时延预算、无鉴权头声明、
 * 日志 tag），不含任何 curl_* 调用。
 *
 * 无鉴权是设计使然：LOCAL_HEADERS 声明 PROVIDER_AUTH_NONE，core 头链
 * （http.c provider_headers_build）对 NONE 不拼 Authorization，故 driver
 * 统一的密钥热重载对本地端点无功能影响——key 永不外发。
 */

#include "airy_defaults.h"
#include "airy_memory.h"
#include "error.h"
#include "daemon_platform_ext.h"
#include "airy_prov/providers_internal.h"
#include "airy_prov/provider_transport.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

/* 代码级默认端点只在调用方未传 base_url 时生效，取值统一引用
 * airy_defaults.h 的本地端点目录 SSoT（vLLM/OpenAI 兼容口 8080）。
 * 部署标准配置 model.yaml 显式声明 base_url，实际以 yaml 为准；
 * Ollama 11434 与自托管 llama-server 11435 是不同语义，不得互换。 */
#define LOCAL_DEFAULT_BASE AIRY_EP_LOCAL_PROVIDERS_URL
#define LOCAL_CHAT_PATH "/chat/completions"

/* D2-9④：/props 单发探测超时（秒）。探测失败即终态（不随请求重试），
 * 并发闸回落 model.yaml:max_concurrent 或 1（fail-safe）。 */
#define LOCAL_PROPS_TIMEOUT 8.0

/* 请求头声明：本地端点无鉴权（设计使然），core 仅附加 Content-Type。 */
static const provider_header_spec_t LOCAL_HEADERS = {.auth = PROVIDER_AUTH_NONE};

typedef struct {
    provider_base_ctx_t base;
} local_ctx_t;

extern const provider_adapter_t local_ops; /* shim 自引用 ops */

/* 剥离 api_base 尾部的 /v1 再拼 /props：/props 挂在根路径上。 */
static int props_url(const provider_base_ctx_t *base, char *url, size_t sz)
{
    size_t blen = strlen(base->api_base);
    if (blen > 3 && strcmp(base->api_base + blen - 3, "/v1") == 0)
        blen -= 3;

    char root[512];
    if (blen == 0 || blen >= sizeof(root))
        return -1;
    __builtin_memcpy(root, base->api_base, blen);
    root[blen] = '\0';
    return provider_url_join(root, "/props", url, sz) == AIRY_OK ? 0 : -1;
}

/* 两个容量字段的取值规则各自独立：total_slots 只认顶层，n_ctx 优先
 * default_generation_settings 内的 per-slot 值，顶层 n_ctx 仅为兼容回退。
 * 返回 1 表示至少取到一个有效值（探测成功），0 表示两端点都没报。 */
static int props_take(provider_base_ctx_t *base, const cJSON *props)
{
    cJSON *ts = cJSON_GetObjectItem(props, "total_slots");
    cJSON *dgs = cJSON_GetObjectItem(props, "default_generation_settings");
    cJSON *nc = dgs ? cJSON_GetObjectItem(dgs, "n_ctx") : NULL;

    if (!nc)
        nc = cJSON_GetObjectItem(props, "n_ctx");
    if (cJSON_IsNumber(ts) && ts->valuedouble >= 1.0)
        base->total_slots = (int)ts->valuedouble;
    if (cJSON_IsNumber(nc) && nc->valuedouble >= 1.0)
        base->n_ctx_slot = (int)nc->valuedouble;
    return base->n_ctx_slot > 0 || base->total_slots > 0;
}

/* D2-9④：llama.cpp /props 容量发现（懒执行一次）。/props 挂根路径而
 * api_base 以 /v1 收尾，剥离后拼接。失败置终态 2：并发闸回落配置面，
 * 绝不阻塞请求。 */
static void local_props_discover(local_ctx_t *ctx)
{
    provider_base_ctx_t *base = &ctx->base;
    if (base->props_state != 0)
        return;
    base->props_state = 2;

    char url[576];
    if (props_url(base, url, sizeof(url)) != 0)
        return;

    provider_http_resp_t *resp = NULL;
    long code = 0;
    int rc = provider_http_get(url, NULL, LOCAL_PROPS_TIMEOUT, &resp, &code);
    if (rc != AIRY_OK || !resp) {
        SVC_LOG_WARN("C-L02: LOCAL: /props probe failed (rc=%d http=%ld) — "
                     "capacity gates fall back to model.yaml",
                     rc, code);
        return;
    }

    cJSON *props = cJSON_Parse(resp->data);
    if (!props) {
        SVC_LOG_WARN("C-L02: LOCAL: /props body unparsable — capacity gates fall back "
                     "to model.yaml");
    } else if (props_take(base, props)) {
        base->props_state = 1;
        SVC_LOG_INFO("C-L02: LOCAL: /props capacity n_ctx_slot=%d total_slots=%d "
                     "(per-slot values)",
                     base->n_ctx_slot, base->total_slots);
    }
    cJSON_Delete(props);
    provider_http_resp_free(resp);
}

static provider_ctx_t *local_init(const char *name, const char *api_key, const char *api_base,
                                  const char *organization, double timeout_sec, int max_retries)
{
    local_ctx_t *ctx = (local_ctx_t *)AIRY_CALLOC(1, sizeof(local_ctx_t));
    if (!ctx) {
        SVC_LOG_ERROR("C-L02: LOCAL: INIT-FAIL — OOM allocating ctx (size=%zu)",
                      sizeof(local_ctx_t));
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    /* 本地端点免 key：显式空串告知 base 层「无密钥、不得推导环境变量名」，
     * 避免自托管模型被误报 NO-KEY 引导。 */
    provider_base_init(&ctx->base, name, "", api_base, NULL, timeout_sec, max_retries,
                       LOCAL_DEFAULT_BASE);

    /* D2-9：本地慢推理没有固定上界，预算改由实测时延 p99 推导（floor 120s，
     * 无样本回落 180s）；model.yaml 的 timeout_sec 显式值时仍以显式值为准。 */
    if (timeout_sec <= 0) {
        ctx->base.timeout_sec = 0.0;
        ctx->base.timeout_auto = 1;
    }

    /* 本地慢推理是预期行为而非瞬时故障：超时不做重发（retry_class =
     * CONNECT_ONLY，仅连接建立失败可重试），故重试预算固定收窄为一次——
     * 覆盖"端点刚起未就绪"的短窗口，再多的重发只是空转首屏等待。收窄在
     * 装配点一次定稿，重试壳只读 base.max_retries，不重复裁决。 */
    ctx->base.max_retries = 1;
    ctx->base.retry_class = PROVIDER_RETRY_CONNECT_ONLY;

    SVC_LOG_INFO("C-L02: LOCAL: INIT api_base=%s timeout=%.1fs(auto=%d) max_retries=%d "
                 "has_api_key=%d (no auth, local endpoint, auto timeout from p99)",
                 ctx->base.api_base, ctx->base.timeout_sec, ctx->base.timeout_auto,
                 ctx->base.max_retries, 0);

    return (provider_ctx_t *)ctx;
}

static void local_destroy(provider_ctx_t *ctx_ptr)
{
    if (ctx_ptr) {
        SVC_LOG_DEBUG("C-L02: LOCAL: DESTROY ctx=%p", (void *)ctx_ptr);
        AIRY_FREE(ctx_ptr);
    }
}

/* 纯函数槽：Chat 请求装配为 core 共享协议件（envelope.c），此处仅注入
 * 本地端点扩展参数；响应解析直接挂 prov_parse_chat。
 *
 * Ollama 专有扩展（D3）：keep_alive 为 Ollama 顶层扩展字段（Chat 兼容
 * 端点受支持），默认 5min 卸载导致「间隔后首请求」冷加载尖峰，此处置
 * "30m" 摊薄重载。num_ctx 不在 Chat 兼容端点生效（官方文档明确该端点
 * 不提供上下文大小设置）：上下文窗口由托管启动参数 -c 在进程启动时确定，
 * 取值来自 model.yaml 的 context_window（airy_cli mr_sync 装配），故此处
 * 不注入 num_ctx 是端点契约而非遗漏；num_predict 已由顶层 max_tokens 覆盖。
 * 常量置本件（线格式扩展面）。0.1.21 r57：默认仍是 "30m"，但允许
 * AIRY_LOCAL_KEEP_ALIVE 覆盖——小显存机器需要更短驻留，长任务则需要
 * 更长；写死 30m 会让前者显存被占、后者反复冷加载。取值仅接受
 * 数字 + 可选时长单位（Ollama 的 Go duration 子集），空串或 "0" 表示
 * 不注入该字段（保持端点默认）。只接受该字符集同时杜绝 JSON 注入。 */
#define LOCAL_KEEP_ALIVE_DEFAULT "30m"
#define LOCAL_EXTRA_MAX 128

static AIRY_THREAD_LOCAL char g_local_extra[LOCAL_EXTRA_MAX];

static int local_keep_alive_valid(const char *s)
{
    size_t n;
    if (!s || !s[0])
        return 0;
    if (s[0] == '-') {
        if (!s[1])
            return 0;
        s++;
    }
    n = 0;
    while (s[n] >= '0' && s[n] <= '9')
        n++;
    if (n == 0)
        return 0;
    if (!s[n])
        return 1; /* 纯数字：纳秒 */
    return strcmp(s + n, "ns") == 0 || strcmp(s + n, "us") == 0 ||
           strcmp(s + n, "ms") == 0 || strcmp(s + n, "s") == 0 ||
           strcmp(s + n, "m") == 0 || strcmp(s + n, "h") == 0;
}

static const char *local_extra_params(void)
{
    const char *ka = getenv("AIRY_LOCAL_KEEP_ALIVE");
    if (!ka || !ka[0])
        ka = LOCAL_KEEP_ALIVE_DEFAULT;
    else if (!local_keep_alive_valid(ka))
        ka = LOCAL_KEEP_ALIVE_DEFAULT;
    if (strcmp(ka, "0") == 0)
        return NULL;
    snprintf(g_local_extra, sizeof(g_local_extra), "{\"keep_alive\":\"%s\"}", ka);
    return g_local_extra;
}

static char *local_build_request(const llm_request_config_t *manager)
{
    return prov_build_chat(manager, NULL, local_extra_params());
}

static int local_complete(provider_ctx_t *ctx, const llm_request_config_t *manager,
                          llm_response_t **out_response)
{
    local_props_discover((local_ctx_t *)ctx);
    return provider_driver_complete(ctx, &local_ops, manager, out_response);
}

static int local_complete_stream(provider_ctx_t *ctx, const llm_request_config_t *manager,
                                 llm_stream_callback_t callback, void *callback_data,
                                 llm_response_t **out_response)
{
    local_props_discover((local_ctx_t *)ctx);
    return provider_driver_complete_stream(ctx, &local_ops, manager, callback, callback_data,
                                           out_response);
}

/* 五槽装配：feed_event 留空（NULL）= 行协议流，on_chunk 机制件由
 * driver 挂 core prov_stream_chunk；本地端点无令牌桶（rate_limiter
 * 留空，driver 判 NULL 即不接限流出网）。 */
const provider_adapter_t local_ops = {
    .name = "local", .tag = "LOCAL",
    .default_model = NULL, .default_base_url = LOCAL_DEFAULT_BASE,
    .chat_path = LOCAL_CHAT_PATH, .headers = &LOCAL_HEADERS,
    .init = local_init, .destroy = local_destroy,
    .complete = local_complete, .complete_stream = local_complete_stream,
    .build_request = local_build_request, .parse_response = prov_parse_chat,
};