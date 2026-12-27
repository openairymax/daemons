// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file svc.c
 * @brief think_d 生命周期策略域（config 加载链 / 服务装配 / 依赖治理）。
 *
 * 端点族委托 daemon_cfg_file 机制件（daemon_ep_load/free/apply）；策略
 * 键经 cfg_keys 自持提取 think 段。策略优先级（Model SSoT）：
 * env (AIRY_THINK_*) > model.yaml think 段 > -c JSON think/daemon 段 >
 * 内置缺省——daemon_ep_load（JSON）先行，model.yaml 与 env 顺序在后。
 */

#include "airy_budget.h"
#include "airy_defaults.h"
#include "airy_memory.h"
#ifdef AIRY_HAS_COGNITION_STRATEGY
#include "cog_review_strategy.h"
#include "gccp_strategy.h"
#include "grad_strategy.h"
#include "payload_registry.h"
#endif
#include "cognitive_review.h"
#include "daemon_cfg_file.h"
#include "svc_think_d.h"
#include "think_d_internal.h"
#include "lang/lang_svc.h"
#include "review/review_svc.h"
#include "service/think_evolve.h"
#include "platform.h"
#include "svc_logger.h"
#include "svc_model_defaults.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif

think_service_t *g_svc = NULL;

sd_helper_t *g_sdh = NULL;

const daemon_dep_spec_t g_think_deps[1] = {
    {"llm_d", true},
};

/* 端点三元组由 daemon_cfg_file 机制件持有；此处只留 think 策略键 */
typedef struct {
    uint32_t process_timeout_ms;
    int think_enabled;
    int perf_light;
    char think2_slow_model[128];
    char think1_fast_model[128];
    char think1_prof_model[128];
    int checkpoint_enabled;
} think_daemon_config_t;

static think_daemon_config_t g_cfg = {0};

/* 策略载荷注表面守卫：产品库挂载（AIRY_HAS_COGNITION_STRATEGY）时注入
 * CPR/GCCP/GRAD ops；未挂载时机制核 are_ops_get_cpr()/get_gccp()/
 * get_grad() 恒 NULL，静默旁路（fail-open），本文件不引用任何 products
 * 符号。 */
#ifdef AIRY_HAS_COGNITION_STRATEGY

/* 生态认知审查 ops provider 注表（M5-4 C2）：只读转发 products/cognition
 * 策略载荷，与契约签名 1:1。注入后机制核 engine_phase0 经
 * are_ops_get_cpr() 分发认知并行审查（CPR）；未注入（NULL）时
 * 静默旁路，不阻断推理主链。 */
static const cog_review_ops_t g_cog_review_ops = {
    .run = cog_review_run,
    .result_init = cog_review_result_init,
    .result_free = cog_review_result_free,
};

/* GCCP 目标澄清 ops provider 注表（M5-4）：只读转发 products/cognition
 * 策略载荷，与 airy_gccp_ops_t 契约签名 1:1。注入后机制核 engine_phase0
 * 经 are_ops_get_gccp() 分发两段式目标澄清（probe/step/confirm）；未注入
 * （NULL）时静默旁路，不阻断认知主链（LLM 补全闭包由 engine 侧
 * trampoline 注入回 ops 表，daemon 侧不持 LLM 句柄）。 */
static const airy_gccp_ops_t g_gccp_ops = {
    .probe = gccp_probe,
    .confirm = gccp_confirm,
    .step = gccp_step,
};

/* GRAD 计划级批判环 ops provider 注表（M5-4）：只读转发 products/cognition
 * 策略载荷，与 airy_grad_ops_t 契约签名 1:1。注入后机制核
 * engine_process_grad 经 are_ops_get_grad() 分发计划级批判循环；GRAD 启用
 * 但未注入（NULL）时 fail-closed 转人工评审，不静默放行种子计划（LLM 补全
 * 闭包由 engine 侧 trampoline 注入回 ops 表，daemon 侧不持 LLM 句柄）。 */
static const airy_grad_ops_t g_grad_ops = {
    .run = grad_run,
};

#endif /* AIRY_HAS_COGNITION_STRATEGY */

/* 策略键派发（daemon_ep_load 回调）：think 段五键自持提取（JSON 层） */
static void cfg_keys(const cJSON *root, void *ud)
{
    (void)ud;
    cJSON *think = cJSON_GetObjectItem(root, "think");
    if (think) {
        cJSON *s2 = cJSON_GetObjectItem(think, "think2_slow_model");
        if (cJSON_IsString(s2) && s2->valuestring[0])
            AIRY_STRNCPY_TERM(g_cfg.think2_slow_model, s2->valuestring,
                              sizeof(g_cfg.think2_slow_model));
        cJSON *t1f = cJSON_GetObjectItem(think, "think1_fast_model");
        if (cJSON_IsString(t1f) && t1f->valuestring[0])
            AIRY_STRNCPY_TERM(g_cfg.think1_fast_model,
                              t1f->valuestring,
                              sizeof(g_cfg.think1_fast_model));
        cJSON *t1p = cJSON_GetObjectItem(think, "think1_prof_model");
        if (cJSON_IsString(t1p) && t1p->valuestring[0])
            AIRY_STRNCPY_TERM(g_cfg.think1_prof_model,
                              t1p->valuestring,
                              sizeof(g_cfg.think1_prof_model));
        cJSON *timeout = cJSON_GetObjectItem(think, "timeout_ms");
        if (cJSON_IsNumber(timeout))
            g_cfg.process_timeout_ms = (uint32_t)timeout->valueint;
        cJSON *enabled = cJSON_GetObjectItem(think, "enabled");
        if (cJSON_IsBool(enabled) || cJSON_IsNumber(enabled))
            g_cfg.think_enabled = cJSON_IsTrue(enabled) ? 1 : 0;
    }
}

static void cfg_load(const char *config_path)
{
    g_cfg.process_timeout_ms = AIRY_THINK_TIMEOUT_DEFAULT_MS;
    g_cfg.think_enabled = 1;

    /* 机制件：端点基线 + config 文件覆盖 + cfg_keys 派发（JSON 层，
     * 优先级低于下方 model.yaml SSoT 与 env 链） */
    daemon_ep_load(daemon_ep_slot(), config_path, THINK_D_SOCKET_UNIX,
                   THINK_D_SOCKET_WIN, THINK_D_TCP_PORT, cfg_keys, NULL);

    /* Model SSoT: $AIRY_CONFIG_DIR/model.yaml 顶层 slots 段（C-19 三角色
     * 单一来源；与 llm_d / CLI / TUI 同一 svc_slot_* 公共层）。优先级：
     * AIRY_MODEL_T2/T1F/T1P（旧名 AIRY_THINK*_MODEL 仍可读并告警）>
     * slots: > 废弃 think.*_model 键 > -c JSON think 段 > 内建缺省。 */
    {
        char model_path[1024];
        const char *cfg_dir = airy_config_dir();
        int have_model_yaml = 0;
        if (cfg_dir) {
            snprintf(model_path, sizeof(model_path), "%s/model.yaml", cfg_dir);
            have_model_yaml = 1;
        }
        svc_model_slots_t slots;
        AIRY_MEMSET(&slots, 0, sizeof(slots));
        slots.enabled = g_cfg.think_enabled;
        slots.timeout_ms = g_cfg.process_timeout_ms;
        /* -c JSON 为最低优先基线：已解析值先入槽，空值不参与覆盖 */
        if (g_cfg.think2_slow_model[0])
            AIRY_STRNCPY_TERM(slots.t2, g_cfg.think2_slow_model, sizeof(slots.t2));
        if (g_cfg.think1_fast_model[0])
            AIRY_STRNCPY_TERM(slots.t1f, g_cfg.think1_fast_model, sizeof(slots.t1f));
        if (g_cfg.think1_prof_model[0])
            AIRY_STRNCPY_TERM(slots.t1p, g_cfg.think1_prof_model, sizeof(slots.t1p));
        (void)svc_slot_resolve(have_model_yaml ? model_path : NULL, &slots);

        g_cfg.think_enabled = slots.enabled;
        if (slots.timeout_ms > 0)
            g_cfg.process_timeout_ms = slots.timeout_ms;
        AIRY_STRNCPY_TERM(g_cfg.think2_slow_model, slots.t2, sizeof(g_cfg.think2_slow_model));
        AIRY_STRNCPY_TERM(g_cfg.think1_fast_model, slots.t1f, sizeof(g_cfg.think1_fast_model));
        AIRY_STRNCPY_TERM(g_cfg.think1_prof_model, slots.t1p, sizeof(g_cfg.think1_prof_model));

        if (slots.legacy_mask)
            SVC_LOG_WARN("C-19: think_d deprecated model keys in use (mask=0x%x), "
                         "migrate to slots: / AIRY_MODEL_T2|T1F|T1P",
                         slots.legacy_mask);
        for (unsigned i = 0; i < SVC_SLOT_N; ++i) {
            if (svc_slot_get(&slots, i)[0])
                continue;
            SVC_LOG_WARN("C-19: think_d slot %s unset, falls back to default_model",
                         svc_slot_name(i));
        }

        const char *e;
        if ((e = getenv("AIRY_THINK_ENABLED")) && *e) {
            int b = (strcmp(e, "0") == 0 || strcasecmp(e, "false") == 0 ||
                     strcasecmp(e, "no") == 0) ?
                        0 :
                        1;
            g_cfg.think_enabled = b;
        }
        /* O-48/O-49（0.1.21 P1）：检查点使能开关。缺省关闭（与 loop 引擎
         * yaml 缺省一致）；显式置真值后引擎阶段检查点落盘 + 启动读回恢复
         * 在 think_d 生产装配路径生效。 */
        if ((e = getenv("AIRY_CHECKPOINT_ENABLED")) && *e) {
            g_cfg.checkpoint_enabled = (strcmp(e, "0") == 0 ||
                                        strcasecmp(e, "false") == 0 ||
                                        strcasecmp(e, "no") == 0) ?
                                           0 :
                                           1;
        }
        /* 预算树（0.1.21 C-21）：think 层由 airy_budget 统一解析，
         * 兼容 AIRY_THINK_TIMEOUT_MS 与新的 AIRY_TIMEOUT_THINK_MS；
         * 仅在确实声明了环境变量时覆盖 model.yaml，避免凭空改写 yaml。 */
        if ((e = getenv("AIRY_THINK_TIMEOUT_MS")) || (e = getenv("AIRY_TIMEOUT_THINK_MS"))) {
            if (e && *e)
                g_cfg.process_timeout_ms = airy_budget_ms(AIRY_BUDGET_THINK);
        }

        /* 本地低算力（performance_mode）：lightweight 不关闭 think 服务，
         * 而是把 GRAD 批判环降为单轮确定性验证（max_iterations=1、跳过
         * B 语义仲裁，零生成 token；C 四验含 E-02 环检测全部保留）。
         * 性能模式是设备级策略包络，判据来自 env AIRY_PERF_MODE >
         * model.yaml 顶层键（svc_perf_resolve 单一入口）；置于 env 链之后，
         * 故 lightweight 对 GRAD 档位具有终裁权——用户回退完整能力应改
         * AIRY_PERF_MODE=full，而非隐式的 AIRY_THINK_ENABLED。auto 仅提示，
         * 不改配置。 */
        g_cfg.perf_light =
            svc_perf_resolve(have_model_yaml ? model_path : NULL) == SVC_PERF_LIGHTWEIGHT;
        if (g_cfg.perf_light)
            SVC_LOG_WARN("ThinkPerf: performance_mode=lightweight, "
                         "GRAD folded to single-round C verify (zero LLM tokens)");
    }
}

int svc_prepare(const char *config_path)
{
    airy_paths_init();
    cfg_load(config_path);

    think_service_config_t svc_cfg;
    AIRY_MEMSET(&svc_cfg, 0, sizeof(svc_cfg));
    svc_cfg.enabled = g_cfg.think_enabled;
    svc_cfg.think2_slow_model = g_cfg.think2_slow_model[0] ? g_cfg.think2_slow_model : NULL;
    svc_cfg.think1_fast_model = g_cfg.think1_fast_model[0] ? g_cfg.think1_fast_model : NULL;
    svc_cfg.think1_prof_model = g_cfg.think1_prof_model[0] ? g_cfg.think1_prof_model : NULL;
    svc_cfg.process_timeout_ms = g_cfg.process_timeout_ms;
    svc_cfg.perf_light = g_cfg.perf_light;
    svc_cfg.checkpoint_enabled = g_cfg.checkpoint_enabled;
    svc_cfg.slot_hook = review_svc_set_models;

#ifdef AIRY_HAS_COGNITION_STRATEGY
    /* M5-4 C2：注入认知审查 ops（products/cognition 策略载荷），机制核
     * engine_phase0 经 are_ops_get_cpr() 分发 CPR。 */
    are_ops_set_cpr(&g_cog_review_ops);

    /* M5-4：注入 GCCP 目标澄清 ops（products/cognition 策略载荷），机制核
     * engine_phase0 经 are_ops_get_gccp() 分发两段式交互。 */
    are_ops_set_gccp(&g_gccp_ops);

    /* M5-4 §267：注入 GRAD 计划级批判环 ops（products/cognition 策略
     * 载荷），机制核 engine_process_grad 经 are_ops_get_grad() 分发。 */
    are_ops_set_grad(&g_grad_ops);

    /* M5-4 §268：注入 TC/MC 双思考载荷 ops（products/cognition 策略
     * 载荷，静态生命周期），机制核 engine/reflective/orchestrator 经
     * are_ops_get_tc()/get_mc() 分发；缺席时 engine create 按契约
     * fail-fast（ENOSYS），不产生无思考核心的空壳。
     * 注表面必须在 think_service_create 之前就位——引擎创建在该调用内部
     * 读取 tc/mc/plan ops。 */
    are_ops_set_tc(cog_payload_tc());
    are_ops_set_mc(cog_payload_mc());

    /* M5-4 §269：注入意图解析载荷 ops（products/cognition 策略载荷），
     * 机制核 sc Phase0 经 are_ops_get_intent() 分发；缺席语义与 tc/mc
     * 不同——不进 engine create fail-fast，Phase0 遇 NULL 返回 ENOSYS
     * 中断流式管线（与 Phase0 既有 fail-through 同构）。 */
    are_ops_set_intent(cog_payload_intent());

    /* M5-4 §271：注入规划策略载荷 ops（products/cognition 策略载荷），
     * 装配层 loop/think_service 经 are_ops_get_plan() 分发 reactive/
     * reflective 工厂；缺席时装配层拒绝创建服务（BAN-257 装配期
     * fail fast，think_init_eng 拒绝裸引擎，与 tc/mc 契约对齐）。 */
    are_ops_set_plan(cog_payload_plan());
#endif

    g_svc = think_service_create(&svc_cfg);
    if (!g_svc) {
        SVC_LOG_ERROR("Failed to create think service");
        return -1;
    }

    /* M1-1c：推理语言策略服务面初始化（language-policy 懒创建，此处仅 mutex） */
    if (lang_svc_init() != 0)
        SVC_LOG_WARN("lang_svc_init failed, think.lang_* unavailable");

    /* M1-1c：执行复核服务面初始化（t2/t1-f 语义判断策略收拢到 think_d） */
    if (review_svc_init(think_service_llm_adapter(g_svc), g_cfg.think2_slow_model,
                        g_cfg.think1_fast_model) != 0)
        SVC_LOG_WARN("review_svc_init failed, think.review unavailable");

    SVC_LOG_INFO("think service started (enabled=%d, timeout_ms=%u)", g_cfg.think_enabled,
                 g_cfg.process_timeout_ms);
    airy_budget_log("think_d");
    return 0;
}

int svc_activate(daemon_event_driver_t *driver, daemon_bootstrap_sd_t *bsd)
{
    /* 0.1.19 §7.2 不变式 3：启动期依赖检查（governance 面职责）。缓存 SD
     * 探测句柄（RPC 域健康面共用），此处经 SD 探测声明的硬依赖；required
     * 缺失时 WARN + hall issue 事件显式上报，禁止静默 ready。 */
    g_sdh = daemon_bootstrap_sd_get_helper(bsd);
    daemon_dep_t deps;
    if (daemon_dep_init(&deps, g_think_deps, sizeof(g_think_deps) / sizeof(g_think_deps[0])) ==
            AIRY_SUCCESS &&
        daemon_dep_probe(&deps, g_sdh) == AIRY_SUCCESS) {
        (void)daemon_dep_report(&deps, "think_d");
    }

    /* 0.1.20 W4：演化观测面采样（A6 monitoring 救活）。挂载失败只降级观测，
     * 不阻断推理主链。 */
    if (think_evolve_start(driver, g_svc) != 0)
        SVC_LOG_WARN("think_evolve_start failed, evolution metrics unavailable");
    return 0;
}

void svc_destroy(void)
{
    /* M1-1c：先释放复核/语言策略服务面对 svc 的引用，再销毁本体 */
#ifdef AIRY_HAS_COGNITION_STRATEGY
    are_ops_set_cpr(NULL);
    are_ops_set_gccp(NULL);
    are_ops_set_grad(NULL);
    are_ops_set_tc(NULL);
    are_ops_set_mc(NULL);
    are_ops_set_intent(NULL);
    are_ops_set_plan(NULL);
#endif
    review_svc_cleanup();
    lang_svc_cleanup();
    if (g_svc) {
        think_service_destroy(g_svc);
        g_svc = NULL;
    }
    daemon_ep_free(daemon_ep_slot());
}
