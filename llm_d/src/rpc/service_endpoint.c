// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_endpoint.c
 * @brief LLM service 端点域：降级位阶快照与 llm_router 端点登记。
 *
 * 2026-12-16 自 service.c 拆出（G24）：enumerate 持注册表锁期间不可再查
 * 注册表，故先按 provider 快照算好位阶（GPU→CPU→远端），再在登记闭包
 * 里按名字取用；端点 context_window 取 provider 能力位而非硬编码。
 */

#include "service_int.h"

/* 降级阶梯位阶表（B-4）：enumerate 持注册表锁，回调内不得再查注册表，
 * 故先按 provider 快照算好位阶（GPU→CPU→远端），再在登记闭包里按名字
 * 取用。provider 数量上限与熔断账目表一致，超出者按 NONE 处理。 */
#define SVC_DEG_MAX 64

typedef struct {
    char name[64];
    int rank;
} deg_slot_t;

typedef struct {
    deg_slot_t slots[SVC_DEG_MAX];
    size_t count;
} deg_tbl_t;

static int deg_snap_cb(const provider_t *prov, void *ud)
{
    deg_tbl_t *t = (deg_tbl_t *)ud;
    if (!prov || !prov->name)
        return 0;
    if (t->count >= SVC_DEG_MAX) {
        SVC_LOG_WARN("C-L02: SVC: degrade table full at %d, remaining providers rank NONE",
                     SVC_DEG_MAX);
        return 1;
    }
    deg_slot_t *slot = &t->slots[t->count++];
    AIRY_STRNCPY_TERM(slot->name, prov->name, sizeof(slot->name));
    slot->rank = (int)prov_deg_rank(prov);
    return 0;
}

static int deg_rank_of(const deg_tbl_t *t, const char *name)
{
    if (!t || !name)
        return (int)PROV_DEG_NONE;
    for (size_t i = 0; i < t->count; ++i) {
        if (strcmp(t->slots[i].name, name) == 0)
            return t->slots[i].rank;
    }
    return (int)PROV_DEG_NONE;
}

/* 端点登记闭包：注册表遍历期持锁，回调只拷名字与能力位，不持有 provider
 * 指针。C-1：context_window 取 provider 能力位（由模型 context_window /
 * max_context 声明派生）而非 8192 硬编码，使声明容量真正进入选路。 */
typedef struct {
    const pricing_rule_t *rules;
    int rule_count;
    int registered;
    const deg_tbl_t *deg;
    llm_endpoint_t eps[LLM_ROUTER_MAX_ENDPOINTS];
} router_reg_t;

static void reg_endpoint(router_reg_t *reg, const char *provider_name,
                         const char *model_name, uint32_t context_window)
{
    if (reg->registered >= LLM_ROUTER_MAX_ENDPOINTS) {
        SVC_LOG_WARN("C-L02: SVC: router endpoint table full, skipping %s/%s", provider_name,
                     model_name);
        return;
    }
    llm_endpoint_t *ep = &reg->eps[reg->registered];
    __builtin_memset(ep, 0, sizeof(*ep));
    snprintf(ep->provider_name, sizeof(ep->provider_name), "%s", provider_name);
    snprintf(ep->model_name, sizeof(ep->model_name), "%s", model_name);
    ep->enabled = true;
    /* 位阶即优先级：GPU(0) > CPU(-1) > 远端(-2) > 未知(-3)。策略层未显式
     * 指定顺序时的默认阶梯，配置显式优先级可在 router 侧覆盖。 */
    ep->priority = -deg_rank_of(reg->deg, provider_name);
    ep->context_window = (context_window > 0) ? (int)context_window : 8192;
    ep->avg_latency_ms = 1000;
    ep->capabilities = LLM_CAP_CHAT | LLM_CAP_COMPLETION | LLM_CAP_STREAMING;
    cost_tracker_price(reg->rules, reg->rule_count, model_name, &ep->cost_per_1k_input,
                       &ep->cost_per_1k_output);
    reg->registered++;
}

static int register_endpoint_cb(const provider_t *prov, void *user_data)
{
    router_reg_t *reg = (router_reg_t *)user_data;
    if (!prov || !prov->name || !prov->models)
        return 0;
    uint32_t cap = (prov->hw.declared && prov->hw.max_context > 0) ? prov->hw.max_context : 0u;
    for (char **m = prov->models; *m; ++m) {
        if (!**m)
            continue;
        reg_endpoint(reg, prov->name, *m, cap);
    }
    return 0;
}

void register_router_endpoints(llm_service_t *svc)
{
    struct llm_service *s = (struct llm_service *)svc;
    if (!s)
        return;
    deg_tbl_t deg;
    __builtin_memset(&deg, 0, sizeof(deg));
    provider_reg_walk(s->registry, deg_snap_cb, &deg);
    router_reg_t reg;
    __builtin_memset(&reg, 0, sizeof(reg));
    reg.rules = (const pricing_rule_t *)s->rules;
    reg.rule_count = (int)s->rule_count;
    reg.deg = &deg;
    provider_reg_walk(s->registry, register_endpoint_cb, &reg);
    int rc = rtr_swap_eps(reg.eps, (size_t)reg.registered);
    if (rc != 0)
        SVC_LOG_WARN("C-L02: SVC: router endpoint replace FAILED (rc=%d)", rc);
    SVC_LOG_INFO("C-L02: SVC: registered %d endpoints into llm_router", reg.registered);
}
