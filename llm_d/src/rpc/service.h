/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service.h
 * @brief llm_d rpc 域私有：service 实例结构（struct llm_service）声明。
 */

#ifndef AIRY_RT_LLM_RPC_SERVICE_H
#define AIRY_RT_LLM_RPC_SERVICE_H

#include <stdint.h>

#include "cache_common.h"
#include "cost_tracker.h"
#include "llm_service.h"
#include "daemon_platform_ext.h"
#include "airy_prov/registry.h"
#include "rpc/service_chain.h"
#include "svc_model_defaults.h"
#include "svc_model_watch.h"
#include "svc_swap.h"

/* 排空超时后旧注册表仍有在途请求持有 provider 句柄，必须延后回收；
 * 宽限期取冷启动慢推理的量级，避免刚切换就释放正在使用的连接。 */
#define LLM_RETIRED_MAX 4
#define LLM_RETIRED_GRACE_MS 600000U

/* 热重载失败后的退避窗口：配置可能正被编辑，连续请求不应反复解析。 */
#define LLM_RELOAD_BACKOFF_MS 30000U

typedef struct {
    provider_registry_t *registry;
    pricing_rule_t *rules;
    int rule_count;
    uint64_t retire_ms;
} llm_retired_t;

struct llm_service {
    provider_registry_t *registry;
    cache_t cache;
    cost_tracker_t *cost;
    airy_mtx_t lock;
    void *rules;
    size_t rule_count;
    char default_model[128];
    char default_provider[64]; /* global.default_provider */
    /* 引擎级输出上限（model.yaml llm.max_output / models[0].max_output 的
     * token 数，0 = 未配置）。请求未指定 max_tokens 且模型未在 provider
     * 侧声明上限时的兜底值，使配置面写下的上限真正生效。 */
    int default_max_output_tokens;
    /* 0.1.19 §3.5 缺陷5 / 0.1.20 D2-7：启动快照（manager 配置 + 用户覆盖
     * model.yaml）。tick 只检测并发 config_drift，应用只由 SIGHUP 经
     * svc_mw_reload 触发；成功即就地重照快照，失败保留旧基线。 */
    svc_mw_t mw;
    svc_mw_t mw_usr;
    /* 0.1.19 §3.8.4：调用级链式切换配置。缺省 off，现网选路行为不变；
     * 由 model.yaml routing 段填充（A4），CALLOC 全零不等于缺省，故
     * create 时必须经 svc_chain_def() 显式初始化。 */
    llm_route_cfg_t route;

    /* 0.1.20 D2-10：排空闸门与世代。配置字段只在 begin…commit 内替换，
     * 请求只在 enter…leave 内读取，两侧同锁故无撕裂。 */
    svc_swap_t swap;
    airy_mtx_t reload_lock; /* 单飞：同一时刻只有一个重载在执行 */
    uint64_t reload_next_ms;
    uint32_t reload_ok;
    uint32_t reload_fail;
    char cfg_path[1024];
    /* 排空超时的旧配置退场区（有界，最旧先回收） */
    llm_retired_t retired[LLM_RETIRED_MAX];
    int retired_n;
    int retire_reserved;
    /* 0.1.21 A-8：首次真实调用打印一次「声明 → 实际」模型对，使槽位/默认
     * 模型改写后的实际生效值在日志中可达，而不必等 404 才暴露。 */
    int attest_first_seen;
    /* 0.1.21 C-19：角色槽位（tc3）随配置整体换表；slots_degraded=1 表示
     * 至少一个角色未显式配置（回落 default_model），由 think_d 落
     * grad_degraded 事件，不允许静默。 */
    svc_model_slots_t slots;
    unsigned slots_degraded;
    /* 0.1.21 D-7（Q19）：请求四元组。只统计已受理（req_enter 成功）的请求，
     * 三者互斥且 total = ok + fail + timeout，失败率不再由多个重叠计数器
     * 反推。计数器在 svc->lock 内累加，与注册表查询共用同一把短锁。 */
    uint64_t req_total;
    uint64_t req_ok;
    uint64_t req_fail;
    uint64_t req_timeout;
    /* 0.1.21 D-1：最近一次失败的上下文（失败/超时任一），供自托管面板
     * 直接展示「哪次请求、什么原因」，与 daemon 日志同一事实；成功不清零
     * ——面板需要看到上次故障而不是被后续成功擦除。 */
    int last_err_rc;
    uint64_t last_err_ms;
    char last_err_model[96];
};

/* 计费/用量持久化路径（$AIRY_DATA_DIR/agentrt/llm_usage.json）：
 * create 加载、每次真实调用后兜底保存、destroy 保存。 */
const char *llm_usage_state_path(void);

/**
 * @brief 把注册表内全部 (provider, model) 端点登记进进程级 llm_router。
 *
 * 只在启动装配链路调用一次（llm_route_init）；router 未初始化时不调用。
 */
void register_router_endpoints(llm_service_t *svc);

/**
 * @brief 按当前已落盘配置重新装配服务（0.1.20 D2-10）。
 *
 * 唯一调用方是 SIGHUP 应用链路（svc_mw_reload 的 apply 回调）；请求侧
 * 漂移检测只上报不重载。返回前要么新配置已整体生效且世代 +1，要么旧
 * 配置原样继续服务（失败退避 30s）。
 *
 * @return 0 已切换；1 已有重载在执行或处于退避窗口；非 0 失败
 */
int llm_service_reload(llm_service_t *svc);

#endif /* AIRY_RT_LLM_RPC_SERVICE_H */
