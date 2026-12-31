/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file llm_router.h
 * @brief LLM router interface.
 *
 * The LLM Router routes LLM requests to the most suitable provider and
 * model based on request characteristics (complexity, cost, latency, etc.).
 *
 * Routing strategies (selection-level only: pick an endpoint before the call):
 *   - COMPLEXITY_BASED:  route by task complexity
 *   - COST_OPTIMIZED:    cost-optimized routing
 *   - LATENCY_OPTIMIZED: latency-optimized routing
 *   - FALLBACK:          selection fallback (re-select with another strategy
 *                        when no endpoint is eligible; NOT call-level failover)
 *   - ROUND_ROBIN:       round-robin routing
 *
 * 执行期故障切换不在此处：失败后换端点见 rpc/service_chain.h 与
 * router/core/llm_failover.h（0.1.19 §3.8，证伪 H2）。
 *
 * 端点健康面（0.1.19 §3.8.2）同属本契约：llm_endpoint_t 的四个健康字段
 * 只由 llm_ep_* 迁移，使「端点还能不能用」成为一处可判定、可单测的规则。
 * 端点状态与选择面共享同一 llm_endpoint_t 值语义，故同头；把端点状态聚
 * 合成上游结论的报告面不消费 llm_endpoint_t，已独立为
 * router/core/llm_rtr_health.h，使 health_check 一侧不必摘入选路面。
 *
 * 按同一判据（G13：只为用到的词汇付费）再切两面：纯类型（策略位、能力位、
 * 请求/结果）见 router/core/llm_route_types.h；以 provider/model 名为键的
 * 端点运行证据（放行/已知/失败/成功/测量）见 router/core/llm_rtr_ep.h。
 * 本头保留端点结构、健康状态机与选路函数，供实现面与路由上下文消费。
 *
 *   CLOSED --窗口内连续失败达 LLM_EP_FAIL_MAX，或 AUTH 一次--> OPEN
 *   OPEN   --open_until_ms 过期--> HALF，只放行单次探测
 *   HALF   --探测成功--> CLOSED；连续失败达 LLM_EP_PROBE_MAX--> OPEN
 *
 * CLOSED 期的连续失败计数按滑动窗口衰减：距上次失败已满
 * LLM_EP_FAIL_WINDOW_MS 的失败不再与前一轮累计。每次自 HALF 转入 OPEN
 * 都抬一档退避（LLM_EP_OPEN_MS 起，按 2 的幂递增，封顶
 * LLM_EP_OPEN_MAX_MS），探测成功归 CLOSED 时归零档位。
 *
 * @owner team-A
 * @see contracts/contract_A_B.h section 3 (protocol routing table)
 */

#ifndef AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_ROUTER_H
#define AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_ROUTER_H

#include "airy_abi.h"
#include "llm_route_types.h"
#include "llm_rtr_ep.h"
#include "llm_service_types.h"

AIRY_ABI_BEGIN

#define LLM_ROUTER_MAX_ENDPOINTS 64

typedef struct {
    char provider_name[64];
    char model_name[64];
    char endpoint[256];
    char api_key_env[64];
    uint32_t capabilities;
    uint32_t context_window;
    double cost_per_1k_input;
    double cost_per_1k_output;
    uint32_t avg_latency_ms;
    bool enabled;
    int priority;

    /* 端点健康面（0.1.19 §3.8.2）：仅 llm_d 内部可见，注册时清零，迁移
     * 规则见本头文件「端点健康面」段。计时为 airy_time_ms() 截断到 32 位，
     * 以无符号差比较抵御回绕，同时避免 32 位平台上的 64 位读撕裂。 */
    uint32_t consec_fail;
    uint32_t last_fail_ms;
    uint32_t open_until_ms;
    uint32_t probe_until_ms;
    uint32_t probe_fail;
    uint8_t open_level;
} llm_endpoint_t;

/** 熔断三态。 */
typedef enum {
    LLM_EP_CLOSED = 0,
    LLM_EP_OPEN = 1,
    LLM_EP_HALF = 2
} llm_ep_state_t;

/** 连续失败阈值：达此值转 OPEN。 */
#define LLM_EP_FAIL_MAX 3U

/** 连续失败计数窗口（毫秒）：距上次失败满窗后重新起算。 */
#define LLM_EP_FAIL_WINDOW_MS 60000U

/** OPEN 保持时长（毫秒），指数退避的首档。 */
#define LLM_EP_OPEN_MS 30000U

/** OPEN 保持时长上限（毫秒）。 */
#define LLM_EP_OPEN_MAX_MS 300000U

/** 指数退避最高档位：LLM_EP_OPEN_MS << 4 已超上限，封顶生效。 */
#define LLM_EP_MAX_LEVEL 4U

/** 半开探测最长占用（毫秒）：探测方未回报则释放槽位，允许重新探测。 */
#define LLM_EP_PROBE_MS 10000U

/** HALF 期连续探测失败阈值：达此值转 OPEN 并抬升退避档位。 */
#define LLM_EP_PROBE_MAX 3U

/** 由健康字段推导当前状态（now = airy_time_ms() 截断到 32 位）。 */
llm_ep_state_t llm_ep_state(const llm_endpoint_t *ep, uint32_t now);

/** HALF 状态下首个调用方占用探测槽。@return 1 放行，0 拒绝。 */
int llm_ep_admit(llm_endpoint_t *ep, uint32_t now);

/** 记录一次失败，按判据迁移状态。不可切换类错误不计入。 */
void llm_ep_fail(llm_endpoint_t *ep, int err, uint32_t now);

/** 记录一次成功：清零计数并归 CLOSED。 */
void llm_ep_ok(llm_endpoint_t *ep);

typedef struct {
    uint64_t total_requests;
    uint64_t routed_count[5];
    uint64_t fallback_count;
    uint64_t error_count;
    double total_cost;
    uint64_t total_tokens;
    /* 测量面聚合（0.1.20 D0/G47/G62）：lat_* 来自逐请求实测；meas_* 仅统计
     * 端点真实上报 timings 的请求，未上报者不入样本，防止分列均值被零值稀释。 */
    uint64_t lat_samples;
    uint64_t lat_total_ms;
    uint64_t prompt_tokens_sum;
    uint64_t cached_tokens_sum;
    uint64_t meas_samples;
    uint64_t prefill_tokens;
    uint64_t decode_tokens;
    uint64_t kv_cache_tokens;
    double prefill_ms;
    double decode_ms;
} llm_router_stats_t;

/** 初始化路由表。@return 0 成功，非 0 失败。 */
int llm_router_init(void);

/** 销毁路由表。 */
void llm_router_destroy(void);

/** 注册端点，健康字段清零。@return 0 成功，非 0 失败。 */
int llm_router_register_endpoint(const llm_endpoint_t *endpoint);

/**
 * @brief 清空端点表以便按新配置整表重注册，统计量保留。
 *
 * 注册是追加语义，热重载若只追加就会把同一端点重复计入、最终撞上
 * LLM_ROUTER_MAX_ENDPOINTS。重载方在排空窗口内调用本接口再重新注册，
 * 观测计数（请求、成本、错误）不因换配置而清零。
 *
 * @return 0 成功；AIRY_ERR_SYS_NOT_INIT 未初始化。
 */
int llm_rtr_reset_eps(void);

/** 原子替换端点表：构建完成后一次加锁换入，选路永不见到空表中间态。 */
int rtr_swap_eps(const llm_endpoint_t *eps, size_t count);

/** 按请求选路。@return 0 成功，非 0 失败。 */
int llm_router_route(const llm_route_request_t *request, llm_route_result_t *result);

/**
 * @brief 枚举本次请求的全部可达端点，按优先级降序、估算成本升序排列。
 *
 * 调用级链式切换（0.1.19 §3.8.4 A3）需要「下一个候选」而非「唯一最优」，
 * 且候选必须与 llm_router_route() 使用同一套可达性口径（熔断 OPEN 排除、
 * 能力位与 preferred_provider 过滤）。排序取 priority 降序、估算成本升序、
 * 注册序升序，使首选与 llm_router_route() 的 COST 策略一致。
 *
 * 本函数只读端点表，不加锁，与既有策略实现保持一致；调用方看到的是
 * 某一瞬间的快照，方向安全。
 *
 * @param request   路由请求。
 * @param out       结果数组，容量由 max 指定。
 * @param max       结果数组容量。
 * @param out_count 实际写出数量。
 * @return 0 成功（含无候选），AIRY_ERR_SYS_NOT_INIT 路由未初始化。
 */
int llm_router_pick(const llm_route_request_t *request, llm_route_result_t *out, size_t max,
                          size_t *out_count);

/**
 * @brief Get router statistics.
 * @param stats Output statistics
 * @return 0 on success, non-zero on failure
 */
int llm_router_get_stats(llm_router_stats_t *stats);

AIRY_ABI_END

#endif /* AIRY_RT_DAEMON_LLM_D_ROUTER_LLM_ROUTER_H */
