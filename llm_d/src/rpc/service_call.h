/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service_call.h
 * @brief llm_d rpc 域·单次上游调用的适配与记账面。
 *
 * 拆分自 service_request.c（G24 单文件行数收敛）：链式切换把"真实调用"作为
 * 闭包接收，同步与流式各一个适配器；每次成功调用之后必须发生三件事——截断
 * 归因、成本回填、路由决策日志。三者与选路/编排无关，收在本件后编排件只表达
 * "选谁、切几次"。
 */

#ifndef AIRY_RT_LLM_RPC_SERVICE_CALL_H
#define AIRY_RT_LLM_RPC_SERVICE_CALL_H

#include "accounting/cost_tracker.h"
#include "llm_service_types.h"
#include "svc_step.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 流式首字节哨兵上下文：任一带内容的块下发即视为已提交。
 *
 * 已提交后禁止切换（0.1.19 §3.8.4 H6：两段不相接的内容不可拼接给下游）。
 * cancelled 区分"下游主动取消"与"上游失败"，前者不是换端理由。
 */
typedef struct {
    llm_stream_callback_t cb;
    void *ud;
    int sent;
    int cancelled;
} stream_ctx_t;

/**
 * @brief 同步真实调用闭包：适配器直调，机制层不感知传输。
 *
 * 200 但无正文（choices 为空、content 全空白、只有 reasoning_content）对
 * 下游等于没拿到答案，必须按失败上报，否则空串被当成功，既遮蔽上游故障，
 * 也让熔断与端云切换永远看不到这类退化。
 */
int complete_attempt(void *ctx, const svc_step_t *step, llm_response_t **out);

/** @brief 流式真实调用闭包：零内容块即收尾时按空响应失败上报。 */
int stream_attempt(void *ctx, const svc_step_t *step, llm_response_t **out);

/** @brief 查询首字节哨兵：非 0 表示已向下游提交内容，链式切换须停止。 */
int stream_sent(void *ctx);

/**
 * @brief 截断归因日志：只有模型/引擎边界才提示调高 max_output。
 *
 * 调用方显式设的上限（如 1-token 冒烟探针）被兑现不是配置缺陷，不应每
 * 请求 WARN 并误导去改 model.yaml（0.1.17 / P-E）。
 */
void note_truncation(const llm_response_t *resp, const char *model, int max_tokens,
                     int explicit_max);

/**
 * @brief 累计用量并回填单次成本。
 *
 * 持久化走聚合窗口：dirty 且到阈值/间隔才写，热路径稳态零 I/O；进程退出
 * 的同步落盘由 service destroy 负责。
 *
 * @param cost       成本记录句柄（调用方取 svc->cost）
 * @param state_path 聚合状态落盘路径（调用方取 llm_usage_state_path()）
 * @param model      实际服务该请求的模型
 * @param resp       本次响应（就地回填 cost_usd）
 */
void update_cost_tracking(cost_tracker_t *cost, const char *state_path, const char *model,
                          llm_response_t *resp);

/** @brief complete/stream 共用的 routing prelude：复杂度评估与路由决策日志。 */
void log_routing_prelude(const llm_request_config_t *manager, const char *routing_kind);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_LLM_RPC_SERVICE_CALL_H */
