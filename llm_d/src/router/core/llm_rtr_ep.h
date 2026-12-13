/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file llm_rtr_ep.h
 * @brief 端点运行证据面：锁内健康迁移与测量记账。
 *
 * 自 llm_router.h 按关注点切分（G13 扇入约束）：请求编排只需要"记账"与
 * "查端点是否已注册"，不需要选路函数、候选枚举与端点结构。本件只暴露
 * 以 provider/model 名为键的五个入口（放行、已知、失败、成功、测量），
 * 使 service_request / service_chain 不再为一次记账摘入整张选路面。
 *
 * 端点未注册或 router 未初始化时一律按拒绝方向处理；llm_rtr_known() 提供
 * "未注册（按可用处理）"与"已注册但明确拒绝"的区分，供链式切换使用。
 */

#ifndef AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_RTR_EP_H
#define AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_RTR_EP_H

#include "airy_abi.h"
#include "llm_service_types.h"

#include <stdint.h>

AIRY_ABI_BEGIN

/**
 * 锁内按 provider/model 定位端点的包装；端点未注册或 router 未初始化时
 * 一律按拒绝方向处理。
 */
int llm_rtr_admit(const char *provider, const char *model);

/**
 * 端点是否已注册到健康面。
 *
 * 链式切换需要一个与「能否放行」不同的判据：llm_rtr_admit() 对未注册端点
 * 返回拒绝方向（0），据此判定会把 router 未初始化或端点超限时的候选全部
 * 跳过。本函数区分「未注册（按可用处理）」与「已注册但明确拒绝」。
 *
 * @return 1 已注册，0 未注册或 router 未初始化。
 */
int llm_rtr_known(const char *provider, const char *model);

/** 锁内记录失败。@return 0 已记录，负值未找到端点。 */
int llm_rtr_fail(const char *provider, const char *model, int err);

/** 锁内记录成功。@return 0 已记录，负值未找到端点。 */
int llm_rtr_ok(const char *provider, const char *model);

/**
 * 测量面单点记账（0.1.20 D0）：端点延迟 EWMA 回填 + stats 聚合。
 * 测量面与健康面分离——不触碰熔断四字段；熔断 off 模式同样回填，
 * 使 latency_skipped/least_latency 消费的 avg_latency_ms 恒为实测真值。
 * provider 为 NULL 表示缓存命中回放：只聚合 token 计数，不记延迟样本、
 * 不重复计 timings（响应来自历史请求的计量，不是本次上游往返）。
 * @return 0 已记账，负值参数非法或 router 未初始化。
 */
int llm_rtr_meas(const char *provider, const char *model, const llm_response_t *resp,
                 uint64_t lat_ms);

AIRY_ABI_END

#endif /* AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_RTR_EP_H */
