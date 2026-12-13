/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file llm_route_types.h
 * @brief 选路请求/结果与策略、能力位的纯类型面。
 *
 * 自 llm_router.h 按关注点切分（G13 扇入约束）：请求构造与链式候选枚举
 * 只需要"策略位、能力位、请求与结果长什么样"，不需要端点健康迁移与选路
 * 函数。类型单独成件后，请求侧两件（service_pick / service_chain）不再为
 * 一个结构体把整张选路面摘进来，端点健康与函数面仍留在 llm_router.h。
 */

#ifndef AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_ROUTE_TYPES_H
#define AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_ROUTE_TYPES_H

#include "airy_abi.h"

#include <stddef.h>
#include <stdint.h>

AIRY_ABI_BEGIN

/* 路由成本估算用的输出 token 兜底值。调用方（service 层）已把引擎默认
 * max_output 解析进 llm_route_request_t.max_tokens；仅当配置面完全未声明
 * 输出上限时才落到此值。四个策略必须共用同一口径，否则同一请求在不同
 * 策略下会得到不同的成本预期。 */
#define LLM_ROUTE_EST_OUTPUT_TOKENS 1024U

typedef enum {
    LLM_ROUTE_COMPLEXITY = 0,
    LLM_ROUTE_COST = 1,
    LLM_ROUTE_LATENCY = 2,
    LLM_ROUTE_FALLBACK = 3,
    LLM_ROUTE_ROUND_ROBIN = 4,
    LLM_ROUTE_COUNT = 5
} llm_route_strategy_t;

typedef enum {
    LLM_CAP_CHAT = 0x0001,
    LLM_CAP_COMPLETION = 0x0002,
    LLM_CAP_EMBEDDING = 0x0004,
    LLM_CAP_FUNCTION_CALL = 0x0008,
    LLM_CAP_VISION = 0x0010,
    LLM_CAP_STREAMING = 0x0020,
    LLM_CAP_JSON_MODE = 0x0040,
    LLM_CAP_EXTENDED_THINK = 0x0080,
    LLM_CAP_CODE_EXEC = 0x0100
} llm_capability_t;

typedef struct {
    const char *prompt;
    size_t prompt_len;
    uint32_t required_caps;
    uint32_t max_tokens;
    double max_cost;
    uint32_t max_latency_ms;
    llm_route_strategy_t strategy;
    char preferred_provider[64];
} llm_route_request_t;

typedef struct {
    char provider_name[64];
    char model_name[64];
    char endpoint[256];
    double estimated_cost;
    uint32_t estimated_latency_ms;
    llm_route_strategy_t strategy_used;
    int confidence;
    char fallback_provider[64];
    char fallback_model[64];
} llm_route_result_t;

AIRY_ABI_END

#endif /* AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_ROUTE_TYPES_H */
