/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service_pick.h
 * @brief llm_d rpc 域·provider 选路面（显式短路、策略路由、归因、首调对账）。
 *
 * 拆分自 service_request.c（G24 单文件行数收敛）：选路面只回答"这次请求该由
 * 谁服务"，与缓存、传输适配、成本记账无关。链式切换的候选枚举同样复用本面
 * 的请求构造，避免两处 prompt / caps / max_tokens 口径漂移。
 */

#ifndef AIRY_RT_LLM_RPC_SERVICE_PICK_H
#define AIRY_RT_LLM_RPC_SERVICE_PICK_H

#include "airy_prov/provider_rec.h"
#include "llm_service_types.h"
#include "router/core/llm_route_types.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 候选枚举请求的唯一构造点（首选选路与链式候选共用）。 */
void svc_route_req(llm_service_t *svc, const llm_request_config_t *manager, bool is_stream,
                   llm_route_request_t *req);

/**
 * @brief llm_router 策略选路：显式 model 精确命中注册表时直接返回。
 *
 * COST_AWARE 会挑"最便宜端点"，可能把用户指定的模型（GRAD 三模型分离）
 * 改写掉，因此精确命中优先；未命中或选路失败才回落策略路由。
 */
const provider_t *svc_route_prov(llm_service_t *svc, const llm_request_config_t *manager,
                                 const llm_route_request_t *req);

/**
 * @brief 选路失败归因：空注册表是装配问题，未命中是请求问题。
 *
 * 若一并报成 INVALID_MODEL，调用方与 TUI 会把「model.yaml 没加载」误读成
 * 「模型名写错」，且该码不可重试，真实根因被永久掩盖（P-A，0.1.20）。
 */
int svc_pick_error(llm_service_t *svc);

/** @brief 首次真实调用成功时打印一次「声明 → 实际」模型对（A-8）。 */
void svc_attest(llm_service_t *svc, const char *declared, const char *actual);

/**
 * @brief 双入口统一的选取链：策略路由优先，miss 回落注册表精确查找。
 *
 * 仍无可用 provider 时记录带 STACK 的失败日志，并通过 @p err 回传归因码。
 */
const provider_t *svc_pick(llm_service_t *svc, const llm_request_config_t *manager,
                           const llm_route_request_t *req, const char *stack, bool is_stream,
                           int *err);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_LLM_RPC_SERVICE_PICK_H */
