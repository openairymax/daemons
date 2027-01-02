// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file methods_err.c
 * @brief llm_d RPC 方法域共享错误面：错误码文案映射、失败文案拼装、
 *        重试分类与 JSON 直发。
 *
 * 2026-12-16 G24 域拆分自 methods.c（787 行 → 四 TU），四文件共享契约见
 * methods_int.h。本文件只承载纯策略映射，不持有请求/响应生命周期。
 */

#include "methods_int.h"

/* 流式失败按 AIRY_ERR_* 透传具体原因而非统一 -32603 "Service error"，
 * 未知错误附错误码，便于用户与 TUI 定位根因。 */
static const char *llm_err_msg(int ret)
{
    switch (ret) {
    case AIRY_ERR_INVALID_PARAM:
        return "Missing model: configure AIRY_AGENT_MODEL or config/model.yaml";
    case AIRY_ERR_LLM_INVALID_MODEL:
        return "Model not found in provider registry (check config/model.yaml and provider API key)";
    case AIRY_ERR_LLM_NO_PROVIDER:
        return "No LLM provider loaded from config/model.yaml (file missing, unreadable, or "
               "declares no providers)";
    case AIRY_ERR_LLM_AUTH_FAIL:
        return "Provider authentication failed (check API key in config/secrets.env)";
    case AIRY_ERR_LLM_RATE_LIMIT:
        return "Provider rate limited (HTTP 429), retry later";
    case AIRY_ERR_LLM_BAD_REQUEST:
        return "Provider rejected the request body (HTTP 400/422): malformed JSON or "
               "invalid UTF-8 in messages; check the message content";
    case AIRY_ERR_LLM_CONTEXT_LEN:
        return "Context length exceeded for model";
    case AIRY_ERR_NOT_SUPPORTED:
        return "Selected provider does not support streaming";
    case AIRY_ERR_IO:
        return "Network request to provider failed (check connectivity and provider base_url)";
    case AIRY_ERR_TIMEOUT:
        return "Provider request timed out";
    case AIRY_ERR_CANCELED:
        return "Request canceled";
    default:
        return NULL;
    }
}

/* 未知错误码拼接进调用方栈缓冲，仅在同一次响应构建内使用。 */
static const char *llm_err_fmt(int ret, char *buf, size_t buf_len)
{
    const char *msg = llm_err_msg(ret);
    if (msg)
        return msg;
    snprintf(buf, buf_len, "LLM request failed (error=%d)", ret);
    return buf;
}

/* B1-d：失败面文案 = AIRY_ERR_* 映射 + 本线程上游诊断片段（若有）。
 * 诊断由 providers/core 失败点在释放 resp 前写入，handler 发起服务
 * 调用前已 clear，读到的必是本次请求最后一次上游失败。 */
const char *llm_fail_msg(int ret, char *buf, size_t buf_len)
{
    const char *diag = prov_diag_text();
    if (!diag[0])
        return llm_err_fmt(ret, buf, buf_len);
    char base[160];
    const char *msg = llm_err_fmt(ret, base, sizeof(base));
    snprintf(buf, buf_len, "%s | %s", msg, diag);
    return buf;
}

/* R-4：只有瞬态错误才值得外层重试。确定性失败（鉴权/模型/参数）重试只会
 * 把一次请求放大成 4 × 5 次打点风暴，拖慢报错并可能触发 provider 风控。 */
int llm_retryable(int ret)
{
    switch (ret) {
    case AIRY_ERR_LLM_AUTH_FAIL:
    case AIRY_ERR_LLM_INVALID_MODEL:
    case AIRY_ERR_LLM_NO_PROVIDER:
    case AIRY_ERR_LLM_CONTEXT_LEN:
    case AIRY_ERR_LLM_TOKEN_LIMIT:
    case AIRY_ERR_LLM_BAD_REQUEST:
    case AIRY_ERR_INVALID_PARAM:
    case AIRY_ERR_NOT_SUPPORTED:
    case AIRY_ERR_CANCELED:
        return 0;
    default:
        return 1;
    }
}

/* 服务层 JSON 文本直发：root 所有权移交 jsonrpc_build_success，此处不得
 * 再 delete。 */
void send_svc_json(char *json, int id, airy_sock_t fd, const char *err, const char *bad)
{
    if (!json) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, err, id);
        return;
    }

    cJSON *root = cJSON_Parse(json);
    AIRY_FREE(json);
    if (!root) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, bad, id);
        return;
    }
    JSONRPC_SEND_SUCCESS(fd, root, id);
}
