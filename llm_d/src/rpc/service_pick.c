// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_pick.c
 * @brief llm_d rpc 域·provider 选路实现。
 *
 * 拆分自 service_request.c（G24 单文件行数收敛）。两条入口（同步/流式）与
 * 链式候选枚举共用同一请求构造与同一兜底顺序：策略路由 → 注册表精确查找 →
 * 带归因的失败，避免三处口径分叉。
 */

#include "service_pick.h"

#include "error.h"
#include "router/core/llm_router.h"
#include "service.h"
#include "svc_logger.h"

#include <string.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

void svc_route_req(llm_service_t *svc, const llm_request_config_t *manager, bool is_stream,
                   llm_route_request_t *req)
{
    __builtin_memset(req, 0, sizeof(*req));

    /* 选路/预算估算口径：全文累计，而不是只取 messages[0]。时间上下文
     * 注入后 slot 0 是短 system（几十字节），只按它估算会把数万 token 的
     * 历史当成零成本，选路与上下文超限判定同时失真。prompt 指针仅用于
     * 日志可读性，长度才是估算权威。 */
    if (manager->message_count > 0 && manager->messages) {
        const char *first = "";
        size_t total = 0;
        for (size_t i = 0; i < manager->message_count; ++i) {
            const char *body = manager->messages[i].content;
            if (!body)
                continue;
            if (i == 0)
                first = body;
            total += strlen(body);
            if (manager->messages[i].reasoning_content)
                total += strlen(manager->messages[i].reasoning_content);
        }
        req->prompt = first;
        req->prompt_len = total;
    } else {
        req->prompt = "";
        req->prompt_len = 0;
    }

    req->required_caps = LLM_CAP_CHAT | LLM_CAP_COMPLETION;
    if (is_stream) {
        req->required_caps |= LLM_CAP_STREAMING;
    }

    /* 估算用输出量与最终 max_tokens 同源：未指定时取引擎默认上限。 */
    {
        int est = (manager->max_tokens > 0) ? manager->max_tokens : svc->default_max_output_tokens;
        req->max_tokens = (est > 0) ? (uint32_t)est : 0;
    }
    req->max_cost = 0;
    req->max_latency_ms = 0;
    req->strategy = LLM_ROUTE_COST;
    req->preferred_provider[0] = '\0';
}

const provider_t *svc_route_prov(llm_service_t *svc, const llm_request_config_t *manager,
                                 const llm_route_request_t *req)
{
    if (!svc || !manager || !req) {
        return NULL;
    }

    int need_stream = (req->required_caps & LLM_CAP_STREAMING) != 0;

    if (manager->model && manager->model[0]) {
        const provider_t *exact = svc_select_prov(svc, manager->model, need_stream);
        if (exact) {
            SVC_LOG_INFO("C-L02: SVC: explicit model %s resolved directly "
                         "(provider=%s, skip router)",
                         manager->model, exact->name ? exact->name : "?");
            return exact;
        }
        SVC_LOG_WARN("C-L02: SVC: explicit model %s not in registry (simplified "
                     "llm section exposes one model only), falling back to router — "
                     "think section models outside the registry are served by the "
                     "default model",
                     manager->model ? manager->model : "(null)");
    }

    llm_route_result_t result;
    __builtin_memset(&result, 0, sizeof(result));
    int rc = llm_router_route(req, &result);
    if (rc != 0) {
        SVC_LOG_DEBUG("C-L02: SVC: router_route rc=%d — will fall back to registry lookup(%s)", rc,
                      manager->model ? manager->model : "NULL");
        return NULL;
    }

    /* 选路结果回到注册表解析真实 provider；失败则交由调用方兜底。 */
    const provider_t *prov = svc_select_prov(svc, result.model_name, need_stream);
    if (prov) {
        SVC_LOG_INFO("C-L02: SVC: ROUTED provider=%s model=%s strategy=%d cost=%.6f latency=%u",
                     result.provider_name, result.model_name, (int)result.strategy_used,
                     result.estimated_cost, result.estimated_latency_ms);
    }
    return prov;
}

int svc_pick_error(llm_service_t *svc)
{
    return svc_reg_empty(svc) ? AIRY_ERR_LLM_NO_PROVIDER : AIRY_ERR_LLM_INVALID_MODEL;
}

void svc_attest(llm_service_t *svc, const char *declared, const char *actual)
{
#ifdef _MSC_VER
    if (InterlockedExchange((volatile long *)&svc->attest_first_seen, 1L))
        return;
#else
    if (__atomic_exchange_n(&svc->attest_first_seen, 1, __ATOMIC_RELAXED))
        return;
#endif
    SVC_LOG_INFO("C-L02: ATTEST: first call declared=%s actual=%s",
                 (declared && declared[0]) ? declared : svc->default_model,
                 (actual && actual[0]) ? actual : "(unknown)");
}

const provider_t *svc_pick(llm_service_t *svc, const llm_request_config_t *manager,
                           const llm_route_request_t *req, const char *stack, bool is_stream,
                           int *err)
{
    const provider_t *prov = svc_route_prov(svc, manager, req);
    if (!prov) {
        SVC_LOG_INFO("C-L02: SVC: router miss — falling back to registry lookup(model=%s)",
                     manager->model);
        prov = svc_select_prov(svc, manager->model, is_stream);
    }
    if (!prov) {
        int rc = svc_pick_error(svc);
        if (err)
            *err = rc;
        SVC_LOG_ERROR("C-L02: SVC: %s model=%s, error=%s, STACK: %s",
                      is_stream ? "STREAM-FAIL" : "COMPLETE-FAIL",
                      manager->model ? manager->model : "(null)",
                      rc == AIRY_ERR_LLM_NO_PROVIDER ? "NO_PROVIDER" : "INVALID_MODEL", stack);
    }
    return prov;
}
