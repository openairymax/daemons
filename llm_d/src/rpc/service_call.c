// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_call.c
 * @brief llm_d rpc 域·单次上游调用的适配与记账实现。
 *
 * 拆分自 service_request.c（G24 单文件行数收敛）。本件只回答三个问题：
 * 这次调用是否真的拿到了正文（可用性判据）、是否被上限截断（归因）、
 * 花了多少（成本回填）；"选谁、切几次、能否缓存"全部留在编排件。
 */

#include "service_call.h"
#include "daemon_metric.h"

#include "accounting/metrics.h"
#include "error.h"
#include "gen_params.h"
#include "response.h"
#include "svc_logger.h"

#include <string.h>

int complete_attempt(void *ctx, const svc_step_t *step, llm_response_t **out)
{
    (void)ctx;
    int ret = step->prov->adapter->complete(step->prov->ctx, &step->eff, out);
    if (ret != 0) {
        SVC_LOG_ERROR("C-L02: SVC: COMPLETE-ATTEMPT-FAIL provider=%s model=%s error=%d",
                      step->prov->name ? step->prov->name : "?", step->eff.model, ret);
        return ret;
    }
    if (!llm_resp_usable(*out)) {
        SVC_LOG_ERROR("C-L02: SVC: COMPLETE-EMPTY provider=%s model=%s",
                      step->prov->name ? step->prov->name : "?", step->eff.model);
        return AIRY_ERR_LLM_EMPTY_RESP;
    }
    return 0;
}

static int stream_guard(const char *chunk, void *user_data)
{
    stream_ctx_t *ctx = (stream_ctx_t *)user_data;
    if (ctx->cancelled)
        return 1;
    if (chunk && chunk[0])
        ctx->sent = 1;
    if (ctx->cb(chunk, ctx->ud) != 0) {
        ctx->cancelled = 1;
        return 1;
    }
    return 0;
}

int stream_sent(void *ctx)
{
    return ((stream_ctx_t *)ctx)->sent;
}

int stream_attempt(void *ctx, const svc_step_t *step, llm_response_t **out)
{
    stream_ctx_t *sc = (stream_ctx_t *)ctx;

    if (!step->prov->adapter->complete_stream) {
        SVC_LOG_ERROR("C-L02: SVC: STREAM-ATTEMPT-FAIL provider=%s model=%s error=NOT_SUPPORTED",
                      step->prov->name ? step->prov->name : "?", step->eff.model);
        return AIRY_ERR_NOT_SUPPORTED;
    }

    int ret = step->prov->adapter->complete_stream(step->prov->ctx, &step->eff, stream_guard, sc,
                                                   out);
    if (ret == AIRY_ERR_CANCELED)
        SVC_LOG_INFO("C-L02: SVC: STREAM-CANCELLED provider=%s model=%s",
                     step->prov->name ? step->prov->name : "?", step->eff.model);
    else if (ret != 0)
        SVC_LOG_ERROR("C-L02: SVC: STREAM-ATTEMPT-FAIL provider=%s model=%s error=%d",
                      step->prov->name ? step->prov->name : "?", step->eff.model, ret);
    else if (!sc->sent && !sc->cancelled) {
        /* 零内容块即收尾：下游没收到任何正文，等同于空响应。 */
        SVC_LOG_ERROR("C-L02: SVC: STREAM-EMPTY provider=%s model=%s",
                      step->prov->name ? step->prov->name : "?", step->eff.model);
        return AIRY_ERR_LLM_EMPTY_RESP;
    }
    return ret;
}

void note_truncation(const llm_response_t *resp, const char *model, int max_tokens,
                     int explicit_max)
{
    if (!resp || !llm_finish_is_truncated(resp->finish_reason))
        return;

    if (gen_bound_src(explicit_max, max_tokens) == GEN_BOUND_REQ) {
        SVC_LOG_INFO("C-L02: SVC: output truncated at max_tokens=%d (model=%s) — this bound "
                     "came from the request; raise the caller max_tokens for a longer answer",
                     max_tokens, model ? model : "?");
        return;
    }

    SVC_LOG_WARN("C-L02: SVC: output truncated at max_tokens=%d (model=%s) — raise the model "
                 "max_output in model.yaml or shorten the request",
                 max_tokens, model ? model : "?");
}

void update_cost_tracking(cost_tracker_t *cost, const char *state_path, const char *model,
                          llm_response_t *resp)
{
    if (!cost || !model || !resp) {
        return;
    }

    cost_tracker_add(cost, model, resp->prompt_tokens, resp->completion_tokens,
                     resp->cached_tokens);
    resp->cost_usd = cost_tracker_estimate(cost, model, resp->prompt_tokens,
                                           resp->completion_tokens, resp->cached_tokens);
    dm_metric_add("airy_llm_cost_usd_total", resp->cost_usd, "usd");

    if (state_path)
        (void)cost_tracker_flush(cost, state_path);
}

void log_routing_prelude(const llm_request_config_t *manager, const char *routing_kind)
{
    const char *first_content = NULL;
    size_t input_len = 0;
    if (manager->message_count > 0 && manager->messages[0].content) {
        first_content = manager->messages[0].content;
        input_len = strlen(first_content);
    }
    llm_complexity_level_t complexity = assess_complexity(first_content);
    log_routing_decision(manager->model, complexity, input_len, routing_kind);
}
