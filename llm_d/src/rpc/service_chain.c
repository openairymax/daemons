/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service_chain.c
 * @brief 调用级链式切换机制实现（0.1.19 §3.8.4 A3）。
 * 顺序：解析模型→健康放行→真实调用→记账迁移→取下一候选；off 不改变选路。
 */

#include "rpc/service_chain.h"

#include "airy_memory.h"
#include "platform_misc.h"
#include "daemon_metric.h"
#include "airy_prov/provider_base.h"
#include "airy_prov/provider_http.h"
#include "airy_prov/provider_rec.h"
#include "airy_prov/prov_breaker.h"
#include "rpc/gen_params.h"
#include "router/core/llm_failover.h"
#include "router/core/llm_router.h"
#include "svc_logger.h"
#include "sync.h"

#include <string.h>

/* 本地端点并发闸：容量取 min(model.yaml:max_concurrent, /props.total_slots)；
 * 云族端点 props_state=0 不设闸。 */
static int svc_gate_limit(const provider_t *prov, const char *model)
{
    provider_base_ctx_t *base = provider_base_ctx(prov->ctx);
    if (!base || base->props_state == 0)
        return 0;
    int cfg = prov_max_conc(prov, model);
    int sp = base->total_slots > 0 ? base->total_slots : 0;
    int cap = cfg > 0 ? cfg : sp;

    if (cap <= 0)
        return 1;
    return (sp > 0 && cap > sp) ? sp : cap;
}

/* D-1：观测面只读复用同一容量算式，避免自托管面板另写一份策略导致
 * 「面板显示 4、闸实际 2」的双口径。 */
int svc_chain_cap(const provider_t *prov, const char *model)
{
    if (!prov)
        return 0;
    return svc_gate_limit(prov, model);
}

/* r113 T-22：坐满后先有界等座，把突发抖动吸收在槽位轮转的时间尺度内；
 * 等满上限仍 BUSY，绝不无限阻塞工作线程。上限是机制常数，容量才是策略
 * 键（model.yaml:max_concurrent）；退避指数增长，等座唤醒量级可忽略。 */
#define SVC_GATE_WAIT_MS 1500
#define SVC_GATE_STEP_MS 2
#define SVC_GATE_STEP_MAX_MS 16

/* 本地生成推理耗数十秒，固定 1.5s 等座会误报 BUSY；按端点请求预算放大，
 * 未声明预算的测试替身沿用 1.5s 合同。 */
static uint32_t gate_wait_ms(const provider_base_ctx_t *base)
{
    if (!base || (!base->timeout_auto && base->timeout_sec <= 0.0))
        return SVC_GATE_WAIT_MS;
    double sec = provider_budget_sec(base);
    double ms = sec > 0.0 ? sec * 1000.0 : (double)SVC_GATE_WAIT_MS;
    if (ms < (double)SVC_GATE_WAIT_MS)
        return SVC_GATE_WAIT_MS;
    return ms > 600000.0 ? 600000U : (uint32_t)ms;
}

/* 返回值：>0 = 已占座，值为闸上限（退出前须配对 release）；0 = 未设闸；
 * -1 = 等座超时，本端点本轮不可用。 */
static int svc_gate_acquire(const provider_t *prov, const char *model)
{
    int cap = svc_gate_limit(prov, model);
    if (cap <= 0)
        return 0;

    provider_base_ctx_t *base = provider_base_ctx(prov->ctx);
    uint64_t start = airy_time_ms();
    uint32_t wait_ms = gate_wait_ms(base);
    uint32_t step = SVC_GATE_STEP_MS;
    int seat_logged = 0;

    for (;;) {
        uintptr_t cur = sync_atomic_load(&base->inflight);
        if ((int)cur < cap && sync_atomic_cas(&base->inflight, cur, cur + 1)) {
            /* 等座可见化（社区反馈③）：等过座才补占座成功事件，与超时
             * WARN 构成完整等待弧线；即到即得不打点。 */
            if (seat_logged) {
                (void)sync_atomic_sub(&base->waiting, 1);
                SVC_LOG_INFO("C-L02: SVC: CHAIN-SEAT %s/%s granted after %ums (inflight=%d "
                             "cap=%d)",
                             prov->name ? prov->name : "?", model,
                             (unsigned)(airy_time_ms() - start), (int)cur + 1, cap);
            }
            return cap;
        }
        if (!seat_logged) {
            /* 首次占座失败即声明等座（inflight 已到容量），等待去向在
             * daemon 日志可观测，不再静默悬置至 1.5s 超时。D-1：同时
             * 计入 waiting，供自托管面板展示真实队列深度。 */
            (void)sync_atomic_add(&base->waiting, 1);
            SVC_LOG_INFO("C-L02: SVC: CHAIN-SEAT-WAIT %s/%s inflight=%d cap=%d — bounded wait "
                         "%ums",
                         prov->name ? prov->name : "?", model, (int)cur, cap,
                         (unsigned)wait_ms);
            seat_logged = 1;
        }
        uint64_t left = wait_ms - (airy_time_ms() - start);
        if ((int64_t)left <= 0) {
            (void)sync_atomic_sub(&base->waiting, 1);
            SVC_LOG_WARN("C-L02: SVC: CHAIN-QUEUE %s/%s wait %ums exhausted (inflight=%d cap=%d)",
                         prov->name ? prov->name : "?", model, (unsigned)wait_ms, (int)cur, cap);
            return -1;
        }
        airy_sleep_ms(left < step ? (uint32_t)left : step);
        step = step < SVC_GATE_STEP_MAX_MS ? step * 2 : SVC_GATE_STEP_MAX_MS;
    }
}

static void svc_gate_release(const provider_t *prov)
{
    provider_base_ctx_t *base = provider_base_ctx(prov->ctx);
    if (base)
        (void)sync_atomic_sub(&base->inflight, 1);
}

void svc_chain_def(llm_route_cfg_t *cfg)
{
    if (!cfg)
        return;
    cfg->mode = SVC_CHAIN_OFF;
    cfg->depth = SVC_CHAIN_DEF_DEPTH;
    cfg->on_mask = LLM_FO_ON_DEFAULT;
    cfg->budget_ms = 0;
}

void svc_chain_init(svc_chain_t *chain, const llm_route_cfg_t *cfg)
{
    if (!chain)
        return;
    AIRY_MEMSET(chain, 0, sizeof(*chain));
    svc_chain_def(&chain->cfg);
    if (cfg)
        chain->cfg = *cfg;
    chain->start_ms = airy_time_ms();
}

int svc_chain_left(const svc_chain_t *chain, uint64_t now)
{
    if (!chain || chain->cfg.budget_ms <= 0)
        return 1;
    /* 无符号差比较：跨 2^49 毫秒的回绕也不会误判为耗尽。 */
    return (now - chain->start_ms) < (uint64_t)chain->cfg.budget_ms;
}

int svc_chain_auto(const svc_chain_t *chain)
{
    return chain && chain->cfg.mode == SVC_CHAIN_AUTO;
}

static int chain_tried(const svc_chain_t *chain, const char *prov, const char *model)
{
    for (int i = 0; i < chain->tried_n; i++) {
        if (strcmp(chain->tried[i].prov, prov) == 0 &&
            strcmp(chain->tried[i].model, model) == 0)
            return 1;
    }
    return 0;
}

void svc_chain_mark(svc_chain_t *chain, const char *prov, const char *model)
{
    if (!chain || !prov || !model || chain->tried_n >= SVC_CHAIN_MAX_TRIED)
        return;
    if (chain_tried(chain, prov, model))
        return;

    svc_ep_t *ep = &chain->tried[chain->tried_n++];
    AIRY_STRNCPY_TERM(ep->prov, prov, sizeof(ep->prov));
    AIRY_STRNCPY_TERM(ep->model, model, sizeof(ep->model));
}

int svc_chain_retry(svc_chain_t *chain, int err)
{
    if (!chain)
        return 0;
    if (chain->first_err == 0)
        chain->first_err = err;
    if (!svc_chain_auto(chain))
        return 0;
    if (!llm_fo_should(err, chain->cfg.on_mask))
        return 0;
    if (chain->hops >= chain->cfg.depth)
        return 0;
    return svc_chain_left(chain, airy_time_ms());
}

int svc_chain_next(const llm_route_request_t *req, svc_chain_t *chain, char *prov, size_t psz,
                   char *model, size_t msz)
{
    llm_route_result_t cand[SVC_CHAIN_MAX_TRIED];
    size_t n = 0;

    if (!req || !chain || !prov || !model || psz == 0 || msz == 0)
        return 0;
    /* 尝试集合有界是终止性前提：集合满则不再枚举，避免排除集合溢出后
     * 反复取回同一端点。 */
    if (chain->tried_n >= SVC_CHAIN_MAX_TRIED)
        return 0;
    if (llm_router_pick(req, cand, SVC_CHAIN_MAX_TRIED, &n) != 0)
        return 0;

    for (size_t i = 0; i < n; i++) {
        if (chain_tried(chain, cand[i].provider_name, cand[i].model_name))
            continue;
        AIRY_STRNCPY_TERM(prov, cand[i].provider_name, psz);
        AIRY_STRNCPY_TERM(model, cand[i].model_name, msz);
        svc_chain_mark(chain, cand[i].provider_name, cand[i].model_name);
        chain->hops++;
        return 1;
    }
    return 0;
}

/* 健康面放行。未注册端点无从判定，按可用处理：router 未初始化或端点
 * 超出注册上限时，若按拒绝处理会把本可尝试的端点全部跳过。
 *
 * 两闸串联：路由健康面先判端点是否可用，调用侧熔断闸再判该 provider 是否
 * 已连续失败到阈值。健康面拒绝时不进熔断账目（本次未发起调用），避免把
 * 探针态拒绝记成调用失败；熔断拒绝则计入 breaks（C-3 单一读数）。 */
static int ep_gate(const provider_t *prov, const char *model)
{
    if (!prov || !prov->name)
        return 1;
    if (!llm_rtr_admit(prov->name, model) && llm_rtr_known(prov->name, model))
        return 0;
    return prov_brk_allow(prov->name);
}

/* 取下一个候选并解析回注册表；未命中的候选已记入集合，继续向后。 */
static const provider_t *next_prov(llm_service_t *svc, const llm_route_request_t *req,
                                   svc_chain_t *chain, char *model, size_t msz)
{
    char prov[64];

    while (svc_chain_next(req, chain, prov, sizeof(prov), model, msz)) {
        const provider_t *hit = svc_find_prov(svc, model);
        if (hit)
            return hit;
        SVC_LOG_DEBUG("C-L02: SVC: CHAIN-SKIP %s/%s not in registry", prov, model);
    }
    return NULL;
}

/* 单步装配：生效配置（模型 + 生成参数）与命中报告一次成型。 */
static void step_build(llm_service_t *svc, const provider_t *prov,
                       const llm_request_config_t *manager, const char *cur_model,
                       svc_step_t *step, char *model, size_t msz, int *max_tokens, svc_hit_t *hit)
{
    llm_request_config_t eff = *manager;
    const char *def_model = NULL;
    int def_max = 0;

    if (cur_model[0])
        eff.model = cur_model;
    svc_gen_ctx(svc, &def_model, &def_max);
    resolve_gen_params(def_model, def_max, prov, &eff, model, msz, max_tokens);
    resolve_sample(prov, model, &eff);
    eff.model = model;
    eff.max_tokens = *max_tokens;

    step->prov = prov;
    step->eff = eff;

    if (hit) {
        hit->prov = prov;
        AIRY_STRNCPY_TERM(hit->model, model, sizeof(hit->model));
        hit->max_tokens = *max_tokens;
    }
}

/* 链上放行：返回 0 = 放行（*out_gated 记录占座深度），1 = 转下一候选，
 * -1 = 座满且非 auto 模式（调用方原样回 BUSY）。 */
static int chain_gate(svc_chain_t *chain, const provider_t *prov, const char *model,
                      int auto_mode, int *out_gated)
{
    *out_gated = 0;

    if (auto_mode) {
        /* 先记集合再判放行：被健康面拒绝的端点同样不得再次入选。 */
        svc_chain_mark(chain, prov->name, model);
        if (!ep_gate(prov, model)) {
            SVC_LOG_WARN("C-L02: SVC: CHAIN-SKIP %s/%s (circuit open or probe busy)",
                         prov->name ? prov->name : "?", model);
            chain->gated_skip++;
            return 1;
        }
    }

    /* 容量背压不记健康面失败：auto 转下一候选，off 原样回 BUSY。 */
    int gated = svc_gate_acquire(prov, model);

    if (gated < 0) {
        SVC_LOG_WARN("C-L02: SVC: CHAIN-BUSY %s/%s (inflight at cap)",
                     prov->name ? prov->name : "?", model);
        return auto_mode ? 1 : -1;
    }
    *out_gated = gated;
    return 0;
}

/* 单次尝试：退座、成功度量、失败记账一次收口。返回 attempt 的错误码，
 * 失败路径上的半成品响应在此释放，避免每次切换泄漏一次。
 *
 * 调用侧熔断与端点健康同源记账：一次调用只产生一个结论，两本账各取所需。
 * 熔断账按 provider 名聚合（跨模型共享连败），端点健康按 provider+模型
 * 聚合（选路粒度），二者不互相推导。 */
static int attempt_run(const provider_t *prov, const char *model, svc_attempt_fn attempt,
                       void *actx, svc_step_t *step, int gated, llm_response_t **resp)
{
    uint64_t t0 = airy_time_ms();
    int ret = attempt(actx, step, resp);

    if (gated > 0)
        svc_gate_release(prov);
    if (ret == 0) {
        uint64_t dur_ms = airy_time_ms() - t0;
        prov_brk_ok(prov->name);
        (void)llm_rtr_ok(prov->name, model);
        (void)llm_rtr_meas(prov->name, model, *resp, dur_ms);
        dm_metric_add("airy_llm_request_duration_ms", (double)dur_ms, "ms");
        return 0;
    }

    llm_response_free(*resp);
    *resp = NULL;
    /* 下游取消不是端点故障：记进健康账本会把用户中止算成上游不可用。 */
    if (ret != AIRY_ERR_CANCELED) {
        prov_brk_fail(prov->name, ret);
        (void)llm_rtr_fail(prov->name, model, ret);
    }
    return ret;
}

/* 单端点推进的三态结果：成功 / 换下一候选 / 终止整条链。 */
enum { CHAIN_OK = 0, CHAIN_NEXT = 1, CHAIN_STOP = 2 };

/* 一次调用的不变量：调用方给定、循环内不改变的部分集中在此，避免把同一
 * 组实参在循环与助手之间来回搬运。 */
typedef struct {
    llm_service_t *svc;
    const llm_request_config_t *manager;
    const llm_route_request_t *req;
    svc_attempt_fn attempt;
    void *actx;
    svc_sent_fn sent;
    svc_hit_t *hit;
    char *cur_model; /* 指向调用方栈上的生效模型槽，由 next_prov 回写 */
} run_ctx_t;

static int run_args_ok(const run_ctx_t *rc, const provider_t *first)
{
    return rc && rc->svc && rc->manager && rc->req && first && rc->attempt;
}

/* 单端点推进：装配 → 放行 → 调用。成功时 *done 指向响应；失败按模式决定
 * 换候选（CHAIN_NEXT）、终止（CHAIN_STOP）或把返回码原样上抛。 */
static int chain_try(run_ctx_t *rc, svc_chain_t *chain, int auto_mode, const provider_t *prov,
                     llm_response_t **done)
{
    svc_step_t step;
    char model[128];
    int max_tokens = 0;
    int gated = 0;

    step_build(rc->svc, prov, rc->manager, rc->cur_model, &step, model, sizeof(model), &max_tokens,
               rc->hit);

    int gate = chain_gate(chain, prov, model, auto_mode, &gated);
    if (gate != 0)
        return gate < 0 ? AIRY_ERR_BUSY : CHAIN_NEXT;

    int ret = attempt_run(prov, model, rc->attempt, rc->actx, &step, gated, done);
    if (ret == 0)
        return CHAIN_OK;
    /* 下游取消：无论兜底掩码与剩余深度如何都立即终止，换端点只会
     * 把已放弃的请求重打到另一家上游。 */
    if (ret == AIRY_ERR_CANCELED) {
        if (chain->first_err == 0)
            chain->first_err = ret;
        return CHAIN_STOP;
    }
    /* 记账已在 attempt_run 内完成；此处只做模式分派。 */
    if (!auto_mode)
        return ret;
    if (!svc_chain_retry(chain, ret)) {
        /* 链终止可能因蒙版、深度或预算。只有预算耗尽要单独入账：预算不够
         * 是链级事实、不是端点故障，记 budget_tmo 且不推进连败；失败本身
         * 已在 attempt_run 按端点故障入账，两笔各记各的成因。 */
        if (llm_fo_should(ret, chain->cfg.on_mask) && chain->hops < chain->cfg.depth &&
            !svc_chain_left(chain, airy_time_ms()))
            prov_brk_tmo(prov->name, PROV_TMO_TOTAL);
        return CHAIN_STOP;
    }
    /* 首字节已下发后再换端点会让下游收到两段互不相接的内容。 */
    if (rc->sent && rc->sent(rc->actx))
        return CHAIN_STOP;
    /* 切换原因必须落在日志里：无原因的端云漂移无法与真实故障区分。 */
    SVC_LOG_WARN("C-L02: SVC: CHAIN-SWITCH provider=%s model=%s reason=%s err=%d",
                 prov->name ? prov->name : "?", model, llm_fo_name(llm_fo_reason(ret)), ret);
    dm_metric_add("airy_llm_retry_total", 1.0, "count");
    return CHAIN_NEXT;
}

int svc_chain_run(llm_service_t *svc, const llm_request_config_t *manager,
                  const llm_route_request_t *req, const provider_t *first, svc_attempt_fn attempt,
                  void *actx, svc_sent_fn sent, llm_response_t **out, svc_hit_t *hit)
{
    if (out)
        *out = NULL;

    char cur_model[128] = {0};
    run_ctx_t rc = {.svc = svc,
                    .manager = manager,
                    .req = req,
                    .attempt = attempt,
                    .actx = actx,
                    .sent = sent,
                    .hit = hit,
                    .cur_model = cur_model};
    if (!run_args_ok(&rc, first))
        return AIRY_ERR_INVALID_PARAM;

    svc_chain_t chain;
    llm_route_cfg_t route;

    svc_chain_ctx(svc, &route);
    svc_chain_init(&chain, &route);

    int auto_mode = svc_chain_auto(&chain);
    const provider_t *prov = first;

    while (prov) {
        llm_response_t *resp = NULL;
        int rc2 = chain_try(&rc, &chain, auto_mode, prov, &resp);

        if (rc2 == CHAIN_OK) {
            if (out)
                *out = resp;
            else
                llm_response_free(resp);
            return AIRY_OK;
        }
        if (rc2 == CHAIN_STOP)
            break;
        if (rc2 != CHAIN_NEXT)
            return rc2;
        prov = next_prov(svc, req, &chain, cur_model, sizeof(cur_model));
    }

    /* 全部候选被闸拒绝且没有任何真实尝试失败：这是熔断/健康面的快速
     * 失败，不是"模型不存在"。回 BUSY 让上层立即降级，而不是在
     * INVALID_MODEL 上做无意义的重试或配置排查。 */
    if (chain.first_err == 0 && chain.gated_skip > 0)
        return AIRY_ERR_BUSY;
    return chain.first_err ? chain.first_err : AIRY_ERR_LLM_INVALID_MODEL;
}
