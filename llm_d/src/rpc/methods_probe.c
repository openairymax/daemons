// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file methods_probe.c
 * @brief llm_d RPC 方法域 probe 连通性探测：目标选择、传输探测与结果回执。
 *
 * 2026-12-16 G24 域拆分自 methods.c（787 行 → 四 TU），四文件共享契约见
 * methods_int.h。D-2：密钥写入后由 `agentrt key` 立即调用；判据与业务请求
 * 同源（provider_refresh_api_key 热解析 + prov_probe_get 出网）。
 */

#include "methods_int.h"

typedef struct {
    const char *want;
    const provider_t *hit;
    int exact;
} probe_pick_t;

static int probe_walk(const provider_t *prov, void *ud)
{
    probe_pick_t *pick = (probe_pick_t *)ud;
    if (!prov || !prov->name)
        return 0;
    if (!pick->hit)
        pick->hit = prov;
    if (pick->want && strcmp(prov->name, pick->want) == 0) {
        pick->hit = prov;
        pick->exact = 1;
        return 1;
    }
    return 0;
}

static const char *probe_reason(int rc, long code, int key_missing, int base_missing)
{
    if (base_missing)
        return "api_base_missing";
    if (key_missing)
        return "api_key_missing";
    if (rc != AIRY_OK && code == 0)
        return (rc == AIRY_ERR_TIMEOUT) ? "timeout" : "unreachable";
    if (code >= 200 && code < 400)
        return "ok";
    if (code == 401 || code == 403)
        return "auth_failed";
    if (code == 404)
        return "endpoint_not_found";
    if (code == 429)
        return "rate_limited";
    if (code >= 500)
        return "upstream_error";
    return "unexpected_status";
}

/* 探测目标：显式 model 精确命中优先；未注册的 model 是请求错误，不回落。
 * 否则按 provider 名选（want 为空时取注册表首项）。 */
static const provider_t *probe_pick_prov(cJSON *params, airy_sock_t fd, int id)
{
    cJSON *pj = cJSON_GetObjectItem(params, "provider");
    cJSON *mj = cJSON_GetObjectItem(params, "model");
    const char *want = (cJSON_IsString(pj) && pj->valuestring && pj->valuestring[0])
                           ? pj->valuestring
                           : NULL;
    const char *model = (cJSON_IsString(mj) && mj->valuestring && mj->valuestring[0])
                            ? mj->valuestring
                            : NULL;

    provider_registry_t *reg = llm_svc_reg(g_service);
    const provider_t *prov = (model && reg) ? provider_registry_find(reg, model) : NULL;
    if (prov)
        return prov;
    if (model) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, "model not registered", id);
        return NULL;
    }

    probe_pick_t pick = {.want = want, .hit = NULL, .exact = 0};
    provider_reg_walk(reg, probe_walk, &pick);
    if (want && !pick.exact) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, "provider not found", id);
        return NULL;
    }
    if (!pick.hit) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, "no provider configured", id);
        return NULL;
    }
    return pick.hit;
}

/* 传输探测：api_base/密钥齐全才发 GET /models（缺项不发请求，
 * 由 reason 说明缺什么，避免把配置缺失误报成上游不可达）。 */
static int probe_run(const provider_t *prov, provider_base_ctx_t *base, int attempted,
                     long *out_code, double *out_latency)
{
    *out_code = 0;
    *out_latency = 0.0;
    if (!attempted)
        return AIRY_ERR_INVALID_PARAM;
    uint64_t t0 = airy_time_ms();
    provider_http_resp_t *resp = NULL;
    int rc = prov_probe_get(base, "/models", prov->adapter ? prov->adapter->headers : NULL, 8.0,
                            &resp, out_code);
    *out_latency = (double)(airy_time_ms() - t0);
    provider_http_resp_free(resp);
    return rc;
}

/* 探测结果：reachable 只由 reason 判定；实际发过请求且失败时附原始码。 */
static void probe_reply(airy_sock_t fd, int id, const provider_t *prov,
                        const provider_base_ctx_t *base, const char *reason, long code,
                        double latency_ms, int rc, int attempted)
{
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddStringToObject(result, "provider", prov->name);
    cJSON_AddStringToObject(result, "api_base", base->api_base);
    cJSON_AddBoolToObject(result, "reachable", strcmp(reason, "ok") == 0);
    cJSON_AddNumberToObject(result, "http_code", (double)code);
    cJSON_AddNumberToObject(result, "latency_ms", latency_ms);
    cJSON_AddStringToObject(result, "reason", reason);
    if (attempted && rc != AIRY_OK)
        cJSON_AddNumberToObject(result, "rc", (double)rc);
    JSONRPC_SEND_SUCCESS(fd, result, id);
}

static void handle_probe(cJSON *params, int id, airy_sock_t fd)
{
    JSONRPC_REQUIRE(params && g_service, fd, "Invalid params", id);

    const provider_t *prov = probe_pick_prov(params, fd, id);
    if (!prov)
        return;

    provider_base_ctx_t *base = prov->ctx ? provider_base_ctx(prov->ctx) : NULL;
    if (!base) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "provider base unavailable", id);
        return;
    }

    /* 热解析：secrets.env 刚写入的密钥本次即可生效，无需重启。 */
    provider_refresh_api_key(base);

    int base_missing = (base->api_base[0] == '\0');
    int key_missing = (!base_missing && prov->adapter && prov->adapter->headers &&
                       prov->adapter->headers->auth != PROVIDER_AUTH_NONE &&
                       base->api_key[0] == '\0');
    int attempted = !base_missing && !key_missing;

    long code = 0;
    double latency_ms = 0.0;
    int rc = probe_run(prov, base, attempted, &code, &latency_ms);
    probe_reply(fd, id, prov, base, probe_reason(rc, code, key_missing, base_missing), code,
                latency_ms, rc, attempted);
}

/* 显式配置重载：首次启动向导/外部工具刚写入 model.yaml 后调用，避免
 * 用户完成配置却仍用启动时的旧注册表，直到重启才生效。
 * 语义与 SIGHUP 应用路径同源（svc_mw_reload → llm_cfg_apply），复用排空与
 * 世代切换；返回 applied=false 表示退避或排空中，配置未切换。 */
static void handle_reload_config(cJSON *params, int id, airy_sock_t fd)
{
    (void)params;
    if (!g_service) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Service not ready", id);
        return;
    }
    int rc = llm_svc_cfg_hup(g_service);
    if (rc < 0) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "config reload failed", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddBoolToObject(result, "applied", rc == 0);
    JSONRPC_SEND_SUCCESS(fd, result, id);
}

/* RPC 蹦床：壳体经 DAEMON_RPC_SHELL 单点生成；调用点行尾不加分号。 */
DAEMON_RPC_SHELL(probe, handle_probe)
DAEMON_RPC_SHELL(reload_config, handle_reload_config)
