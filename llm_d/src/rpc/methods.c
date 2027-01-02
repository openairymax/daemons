// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file methods.c
 * @brief llm.* RPC 方法域：complete / list_models / embeddings /
 *        count_tokens / health_check / get_stats / slots_* 的 handler 与
 *        m_* 薄壳。
 *
 * 2026-12-16 G24 域拆分（787 行 → 四 TU + 共享契约头）：
 *   - methods.c        模型/槽位/嵌入/分词/健康/统计/complete（本文件）
 *   - methods_err.c    错误文案映射、重试分类与 JSON 直发
 *   - methods_probe.c  probe 连通性探测域
 *   - methods_stream.c complete_stream 流式域（RS 帧与阻塞发送）
 *   - methods_int.h    四文件共享契约头
 *
 * 0.1.19 gen5：方法实现集中于此，生命周期/端点在 src/svc.c，请求解析在
 * src/rpc/dispatch.c；m_* 签名与 .manifest rpc.methods 一一对应
 * （svc_llm_d.h 由生成器产出，L3 SSoT），壳体经 DAEMON_RPC_SHELL 生成。
 */

#include "methods_int.h"
#include "rpc/prov_store.h"

#define LLM_MAX_RETRIES 3
#define LLM_BASE_DELAY_MS 100

/* R-5：complete 总耗时须严格小于调用方背压（0.1.21 C-21 起由预算树保证：
 * 调用方取 server / client 层，本层取 provider 层，且 provider ≤ server）。
 * 否则调用方先放弃，provider 侧精确诊断（鉴权/限流/连接）回传不到用户。
 * 最坏总耗时 = LLM_MAX_RETRIES × 本上界 + 单次超时 = 3 × 5s + 70s = 85s
 * < server 层 150s；单次尝试已接近完整超时（对端不可达/挂起）时不再重试。 */
#define LLM_RETRY_FAST_FAIL_MS 5000

static void h_models(cJSON *params, int id, airy_sock_t fd)
{
    (void)params;
    if (!g_service) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Service not ready", id);
        return;
    }

    send_svc_json(llm_service_list_models(g_service), id, fd, "Out of memory",
                      "Invalid list result");
}

/* C-19：槽位读视图（只读，任何调用方均可取）。 */
static void h_slots_get(cJSON *params, int id, airy_sock_t fd)
{
    (void)params;
    if (!g_service) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Service not ready", id);
        return;
    }
    send_svc_json(llm_slots_get(g_service), id, fd, "Out of memory",
                      "Invalid slots result");
}

/* C-19：槽位绑定。role/model 二者必填（model 允许空串=清空该角色），
 * 校验与持久化在 service 域，成功后回读生效视图，调用方无需再发 get。 */
static void h_slots_set(cJSON *params, int id, airy_sock_t fd)
{
    JSONRPC_REQUIRE(params && g_service, fd, "Invalid params", id);
    cJSON *rj = cJSON_GetObjectItem(params, "role");
    cJSON *mj = cJSON_GetObjectItem(params, "model");
    const char *role = (cJSON_IsString(rj) && rj->valuestring) ? rj->valuestring : NULL;
    const char *model = (cJSON_IsString(mj) && mj->valuestring) ? mj->valuestring : NULL;
    char err[256];
    int rc = llm_slots_set(g_service, role, model, err, sizeof(err));
    if (rc != 0) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, err[0] ? err : "slots_set failed", id);
        return;
    }
    send_svc_json(llm_slots_get(g_service), id, fd, "Out of memory",
                      "Invalid slots result");
}

/* g7：桌面端 provider 保存/删除。参数允许 {config:{...}} 或扁平对象；
 * 校验、secrets.env 落盘与热重载在 service 域，失败码区分为参数错误与
 * 运行期错误（写盘/重载被拒）。 */
static void h_save_provider(cJSON *params, int id, airy_sock_t fd)
{
    JSONRPC_REQUIRE(params && g_service, fd, "Invalid params", id);
    cJSON *cfg = cJSON_GetObjectItem(params, "config");
    if (!cfg && cJSON_IsObject(params))
        cfg = params;
    if (!cfg || !cJSON_IsObject(cfg)) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, "config object is required", id);
        return;
    }
    char err[256];
    char *out = NULL;
    int rc = prov_store_save(g_service, cfg, &out, err, sizeof(err));
    if (rc != 0) {
        int code = (rc == AIRY_ERR_INVALID_PARAM) ? JSONRPC_INVALID_PARAMS
                                                  : JSONRPC_INTERNAL_ERROR;
        JSONRPC_SEND_ERROR(fd, code, err[0] ? err : "save_provider failed", id);
        return;
    }
    send_svc_json(out, id, fd, "Out of memory", "Invalid provider result");
}

static void h_del_provider(cJSON *params, int id, airy_sock_t fd)
{
    JSONRPC_REQUIRE(params && g_service, fd, "Invalid params", id);
    cJSON *pj = cJSON_GetObjectItem(params, "provider_id");
    if (!cJSON_IsString(pj))
        pj = cJSON_GetObjectItem(params, "id");
    const char *pid = (cJSON_IsString(pj) && pj->valuestring) ? pj->valuestring : NULL;
    char err[256];
    char *out = NULL;
    int rc = prov_store_del(g_service, pid, &out, err, sizeof(err));
    if (rc != 0) {
        int code = (rc == AIRY_ERR_INVALID_PARAM) ? JSONRPC_INVALID_PARAMS
                                                  : JSONRPC_INTERNAL_ERROR;
        JSONRPC_SEND_ERROR(fd, code, err[0] ? err : "delete_provider failed", id);
        return;
    }
    send_svc_json(out, id, fd, "Out of memory", "Invalid provider result");
}

/* 把 OpenAI 格式请求原样转发到归属 provider 的 $api_base/embeddings。 */
static void h_embed(cJSON *params, int id, airy_sock_t fd)
{
    JSONRPC_REQUIRE(params && g_service, fd, "Invalid params", id);

    char *model = NULL;
    cJSON *m = cJSON_GetObjectItem(params, "model");
    if (cJSON_IsString(m) && m->valuestring && m->valuestring[0])
        model = AIRY_STRDUP(m->valuestring);

    char *body = cJSON_PrintUnformatted(params);
    if (!body) {
        AIRY_FREE(model);
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }

    char *out = NULL;
    prov_diag_clear();
    int rc = llm_service_embeddings(g_service, model, body, &out);
    AIRY_FREE(body);
    AIRY_FREE(model);

    if (rc != 0 || !out) {
        AIRY_FREE(out);
        char ebuf[640];
        const char *msg = (rc != 0) ? llm_fail_msg(rc, ebuf, sizeof(ebuf)) : "Embedding failed";
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, msg, id);
        return;
    }
    send_svc_json(out, id, fd, "Out of memory", "Invalid embedding response");
}

static void h_tokcount(cJSON *params, int id, airy_sock_t fd)
{
    cJSON *text = cJSON_GetObjectItem(params, "text");
    JSONRPC_REQUIRE(cJSON_IsString(text) && text->valuestring, fd, "Missing text string", id);

    cJSON *model_json = cJSON_GetObjectItem(params, "model");
    const char *model = (cJSON_IsString(model_json) && model_json->valuestring)
                            ? model_json->valuestring
                            : (g_service ? llm_service_default_model(g_service) : NULL);
    /* 分词族由模型策略声明（products 层掌握厂商知识），未声明落默认族。 */
    cJSON *family_json = cJSON_GetObjectItem(params, "family");
    const char *family = (cJSON_IsString(family_json) && family_json->valuestring &&
                          family_json->valuestring[0])
                             ? family_json->valuestring
                             : AIRY_TOKEN_MODEL_NAME_DEFAULT;
    airy_token_counter_t *counter = airy_token_counter_create(family);
    if (!counter) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, "Unknown token family", id);
        return;
    }
    size_t tokens = airy_token_counter_count(counter, text->valuestring);
    airy_token_counter_destroy(counter);
    if (tokens == (size_t)-1) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Token counting failed", id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    if (!result) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddStringToObject(result, "model", model ? model : "default");
    cJSON_AddStringToObject(result, "family", family);
    cJSON_AddStringToObject(result, "text", text->valuestring);
    cJSON_AddNumberToObject(result, "tokens", (double)tokens);
    cJSON_AddStringToObject(result, "algorithm", airy_token_get_algorithm_info());
    JSONRPC_SEND_SUCCESS(fd, result, id);
}

static void h_health(cJSON *params, int id, airy_sock_t fd)
{
    (void)params;
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }

    /* 健康口径（0.1.20 D2-5）：进程存活 ≠ 上游可用。唯一判据是端点健康
     * 状态机（探测与请求实测共喂三态），不以句柄存在性冒充健康（G54）。 */
    llm_health_snap_t snap;
    llm_health_state_t st = llm_rtr_health(&snap);

    cJSON_AddStringToObject(result, "service", "llm_d");
    cJSON_AddStringToObject(result, "health", llm_health_name(st));
    cJSON_AddBoolToObject(result, "healthy", st == LLM_HEALTH_OK);
    cJSON_AddNumberToObject(result, "upstream_total", (double)snap.total);
    cJSON_AddNumberToObject(result, "upstream_ok", (double)snap.ok);
    cJSON_AddNumberToObject(result, "timestamp", (double)(uint64_t)time(NULL) * 1000);

    /* D5 端点健康视图：回应"能力存在 ≠ 能力可用"。无匹配端点时省略
     * endpoints 字段；endpoint_probe 单独声明探测能力是否在线，供消费方
     * 区分"无端点"与"探测降级禁用"。 */
    cJSON_AddBoolToObject(result, "endpoint_probe", g_ep != NULL);
    char *ej = ep_health_json(g_ep);
    if (ej) {
        cJSON *endpoints = cJSON_Parse(ej);
        AIRY_FREE(ej);
        if (endpoints)
            cJSON_AddItemToObject(result, "endpoints", endpoints);
    }

    /* B-4 调用侧熔断视图：按 provider 聚合并出状态与分口径计数。与端点
     * 健康并置而非合并——前者是"熔断闸开没开"，后者是"端点此刻可不可达"，
     * 两者共同回答"上层失败时是端点挂了还是闸门已跳"。 */
    char *bj = prov_brk_json();
    if (bj) {
        cJSON *breakers = cJSON_Parse(bj);
        AIRY_FREE(bj);
        if (breakers)
            cJSON_AddItemToObject(result, "breakers", breakers);
    }
    /* 单口径读数（C-3）：熔断拒绝 + 预算终止。与 governance 的
     * circuit_breaks 同名同义，CLI/GRAD 不必再从 breaker 数组求和。 */
    cJSON_AddNumberToObject(result, "circuit_breaks", (double)prov_brk_breaks());

    JSONRPC_SEND_SUCCESS(fd, result, id);
}

static void h_stats(cJSON *params, int id, airy_sock_t fd)
{
    (void)params;
    if (!g_service) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Service not ready", id);
        return;
    }

    char *json = NULL;
    if (llm_service_stats(g_service, &json) != 0) {
        AIRY_FREE(json);
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Get stats failed", id);
        return;
    }

    send_svc_json(json, id, fd, "Get stats failed", "Invalid stats result");
}

/* complete：外层重试；参数解析失败在 -32602 中携带具体环节（P24，0.1.12），
 * fail_reason 需在 request_context_destroy 之前拷贝到栈缓冲。 */
static void handle_complete(cJSON *params, int id, airy_sock_t fd)
{
    request_context_t *ctx = request_context_create();
    if (!ctx) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }

    llm_request_config_t cfg;
    if (parse_params(params, ctx, &cfg, 0) != 0) {
        char ebuf[200];
        snprintf(ebuf, sizeof(ebuf), "Invalid params: %s",
                 (ctx && ctx->fail_reason[0]) ? ctx->fail_reason : "request params rejected");
        SVC_LOG_ERROR("complete: %s", ebuf);
        request_context_destroy(ctx);
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, ebuf, id);
        return;
    }

    uint64_t start_time = airy_time_ms();

    prov_diag_clear();

    llm_response_t *resp = NULL;
    int ret = -1;
    int attempts_used = 0;

    for (int attempt = 0; attempt <= LLM_MAX_RETRIES; attempt++) {
        attempts_used = attempt + 1;
        uint64_t attempt_start = airy_time_ms();
        ret = llm_service_complete(g_service, &cfg, &resp);

        if (ret == 0)
            break;

        if (!llm_retryable(ret)) {
            SVC_LOG_ERROR("LLM complete aborted (id=%d): non-retryable error (err=%d)", id, ret);
            break;
        }

        if (attempt < LLM_MAX_RETRIES) {
            unsigned delay_ms = LLM_BASE_DELAY_MS * (1U << (attempt > 15 ? 15 : attempt));
            /* R-5：慢失败不再重试（见 LLM_RETRY_FAST_FAIL_MS 上界推导）。 */
            uint64_t attempt_ms = airy_time_ms() - attempt_start;
            if (attempt_ms >= LLM_RETRY_FAST_FAIL_MS) {
                SVC_LOG_WARN("LLM complete not retrying (id=%d err=%d): attempt took %llums, "
                             "reporting diagnosis before gateway timeout",
                             id, ret, (unsigned long long)attempt_ms);
                break;
            }
            SVC_LOG_WARN("LLM complete attempt %d/%d failed (id=%d err=%d), retrying in %ums",
                         attempt + 1, LLM_MAX_RETRIES + 1, id, ret, delay_ms);
            airy_sleep_ms(delay_ms);
        }
    }

    uint64_t end_time = airy_time_ms();

    if (ret != 0) {
        SVC_LOG_ERROR("LLM complete failed (id=%d) after %d attempts (total %llums)", id,
                      attempts_used, (unsigned long long)(end_time - start_time));
        AIRY_FREE((void *)cfg.model);
        request_context_destroy(ctx);
        char ebuf[640];
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, llm_fail_msg(ret, ebuf, sizeof(ebuf)), id);
        return;
    }

    char *resp_json = response_to_json(resp);
    llm_response_free(resp);
    AIRY_FREE((void *)cfg.model);
    request_context_destroy(ctx);
    send_svc_json(resp_json, id, fd, "Failed to serialize response",
                      "Invalid response format");
}

/* RPC 蹦床：m_<method> ↔ .manifest rpc.methods，壳体经 DAEMON_RPC_SHELL
 * 单点生成；调用点行尾不加分号（宏体自带 '}' 收尾）。壳置于 handler 之后，
 * 原型由生成头 svc_llm_d.h 提供，本文件不再重复前置声明。 */
DAEMON_RPC_SHELL(complete, handle_complete)
DAEMON_RPC_SHELL(list_models, h_models)
DAEMON_RPC_SHELL(slots_get, h_slots_get)
DAEMON_RPC_SHELL(slots_set, h_slots_set)
DAEMON_RPC_SHELL(save_provider, h_save_provider)
DAEMON_RPC_SHELL(delete_provider, h_del_provider)
DAEMON_RPC_SHELL(count_tokens, h_tokcount)
DAEMON_RPC_SHELL(health_check, h_health)
DAEMON_RPC_SHELL(get_stats, h_stats)
DAEMON_RPC_SHELL(embeddings, h_embed)
