// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file think_service.c
 * @brief Dual-think system service — 生命周期与认知引擎 process 域。
 *
 * 2026-08-27 域拆分（1067 行 → orchestrator 域迁至 think_orch.c）。
 * 2026-12-16 再拆分：
 *   - think_service.c          核心域：生命周期、引擎装配、process
 *   - think_service_gccp.c     GCCP 会话表、反馈回调与事件环
 *   - think_service_json.c     配置自证、槽位热重载与结果序列化
 *   - think_orch.c             编排器域：orchestrator 同步执行 + ops 表注入
 *
 * Design notes:
 * - Hosts the CoreLoopThree cognitive engine (airy_cognition_*), connecting
 *   directly to the llm_d Unix socket via llm_svc_adapter, interoperating
 *   natively with the daemon architecture.
 * - The t2/t1-f/t1-p models are injected via airy_cognition_set_tc3_models
 *   (NULL = defaults).
 * - Dual-thinking model (2026-08-07): GCCP fact lock + GRAD plan-level
 *   logic lock. GRAD loop: t2 (A) drafts the plan -> t1-p (C) runs the
 *   deterministic four-check verifier (zero token) -> t1-f (B) makes the
 *   final accept/reject call -> converge or fall back to the seed plan.
 * - Thinking events (feedback callback) are collected into a ring buffer
 *   and returned with the think.process result for TUI/upper-layer process
 *   visualization.
 */
#include "think_service_int.h"

/* §271：规划策略工厂经契约分发——reactive/reflective 载荷已迁出机制核，
 * ops 由 svc_prepare 期 are_ops_set_plan() 注入（payload_registry）。 */
#include "airy_plan_ops.h"
#include "checkpoint.h" /* O-48/O-49：检查点存储 init（airy_checkpoint_init） */

#include <stdlib.h>

/* 模型槽拷贝：NULL 源保持零初始化（引擎据 [0]=='\0' 取 provider 默认）；
 * snprintf 保证 cap-1 截断后仍带 NUL，消除原内联三目填满槽位后无终止符、
 * 下游 strlen 越界读的隐患。 */
static void think_copy_slot(char *dst, size_t cap, const char *src)
{
    if (src)
        (void)snprintf(dst, cap, "%s", src);
}

/* 建到一半的逆序回滚：已装配部分按 orch -> engine -> adapter -> events ->
 * lock -> svc 释放，全部 NULL 安全。orch_lock 须未初始化，调用方须自行
 * 在已初始化的路径上先行销毁。 */
static void think_svc_drop(think_service_t *svc)
{
    if (svc->orch) {
        orchestrator_destroy(svc->orch);
        svc->orch = NULL;
    }
    if (svc->engine) {
        airy_cognition_destroy(svc->engine);
        svc->engine = NULL;
    }
    /* engine 只借用 tool_adapter，故在 engine 之后销毁。 */
    if (svc->tool_adapter) {
        tool_svc_adapter_destroy(svc->tool_adapter);
        svc->tool_adapter = NULL;
    }
    if (svc->llm_adapter) {
        llm_svc_adapter_destroy(svc->llm_adapter);
        svc->llm_adapter = NULL;
    }
    AIRY_FREE(svc->events);
    svc->events = NULL;
    airy_mtx_destroy(&svc->lock);
    AIRY_FREE(svc);
}

/* 引擎接线：adapter 注入 + 三模型槽 + GCCP 交互回调 + 双思考开关。
 * Inject the t2/t1-f/t1-p three independent model slots (NULL -> provider
 * default). GRAD's three-model roles reuse these slots: model A=t2 slow
 * thinking (generation), model C=t1-p professional thinking
 * (quadruple-check), model B=t1-f fast thinking (final ruling).
 * P-A (2026-08-23): 注册 GCCP 交互回调——两段式交互协议（无答案首轮返回
 * 问题集挂起，携带答案次轮回调返回答案继续）。此前缺失注册导致主链路走
 * 无交互降级（实测 feedback intent_confirmed 恒 interacted:0）。
 * Dual-thinking switch: enabled=0 -> disable the GRAD plan-level critique
 * loop (degrades to single-round planning); the t2/t1-f/t1-p three roles
 * then do not participate in critique and the plain GCCP -> plan path is
 * used. */
static void think_eng_bind(think_service_t *svc, const think_service_config_t *config)
{
    airy_cognition_set_llm_adapter(svc->engine, svc->llm_adapter);
    airy_cognition_set_tc3_models(svc->engine,
                                  svc->think2_slow_model[0] ? svc->think2_slow_model : NULL,
                                  svc->think1_fast_model[0] ? svc->think1_fast_model : NULL,
                                  svc->think1_prof_model[0] ? svc->think1_prof_model : NULL);
    airy_cognition_set_gccp_interact(svc->engine, think_probe_cb, svc);
    SVC_LOG_INFO("ThinkDual: GCCP interact callback registered (two-pass protocol)");

    /* C-12：执行通道注入。GRAD 计划里的 exec 节点必须真的能到 tool_d；
     * 缺席不阻断服务创建（只规划/汇报的请求仍可完成），但执行节点会在
     * dispatch 处以 EINVAL 判红，不再静默成功。 */
    tool_svc_adapter_config_t tcfg;
    __builtin_memset(&tcfg, 0, sizeof(tcfg));
    tcfg.tool_d_service_name = "tool_d";
    tcfg.channel_name = "think-tool";
    tcfg.request_timeout_ms =
        svc->process_timeout_ms > 0 ? svc->process_timeout_ms : 60000;
    svc->tool_adapter = tool_svc_adapter_create(&tcfg);
    if (svc->tool_adapter) {
        airy_cognition_set_tool_adapter(svc->engine, svc->tool_adapter);
        SVC_LOG_INFO("C-12: tool IPC adapter wired to cognition engine");
    } else {
        SVC_LOG_WARN("C-12: tool IPC adapter unavailable, exec nodes will fail "
                     "closed (planning-only requests still succeed)");
    }
    if (config && config->enabled == 0) {
        airy_cognition_set_grad_enabled(svc->engine, 0);
        SVC_LOG_WARN("ThinkDual: dual-thinking disabled (enabled=0), GRAD off");
    }

    /* O-48/O-49（0.1.21 P1）：检查点使能接入 think_d 生产装配。此前
     * enable+读回恢复只接在 loop 引擎装配路径（loop.c），而 loop 引擎
     * 在本仓无生产驱动方，检查点能力实际不可达。启用语义与 loop 对齐：
     * 存储就绪 → 引擎阶段检查点使能 → 读回最近快照恢复计数器/序号；
     * 任一步失败按冷启动降级，不阻断服务创建。 */
    if (config && config->checkpoint_enabled) {
        char cp_path[1024];
        const char *data_dir = airy_data_dir();
        if (data_dir &&
            snprintf(cp_path, sizeof(cp_path), "%s/checkpoints", data_dir) > 0 &&
            airy_checkpoint_init(cp_path) == AIRY_SUCCESS) {
            airy_cognition_enable_checkpoint(svc->engine, 1, "think_d");
            airy_err_t re = airy_cognition_restore_checkpoint(svc->engine);
            SVC_LOG_INFO("ThinkChk: checkpoint auto-save on (session=think_d, "
                         "restore=%s)",
                         re == AIRY_SUCCESS ? "restored" : "cold-start");
        } else {
            SVC_LOG_WARN("ThinkChk: checkpoint storage unavailable, "
                         "persistence disabled");
        }
    }
}

/* 认知引擎装配（adapter -> planner -> engine -> 接线）。
 * plan ops 提供 reactive planner 工厂（llm=NULL 走启发式）；§271：工厂
 * 来自注入的 plan ops 表。BAN-257（T-20）：ops 缺席或工厂失败一律在装配
 * 期 fail fast、拒绝创建服务——裸引擎（无规划策略）只会在 process 期以
 * STATE_ERROR 爆炸，偏离配置缺陷现场；与 tc/mc 缺席即 create fail-fast
 * 契约对齐。失败路径就地回滚后返回 NULL。 */
static think_service_t *think_init_eng(think_service_t *svc,
                                       const think_service_config_t *config)
{
    llm_svc_adapter_config_t acfg;
    airy_cognition_config_t cfg;
    const airy_plan_ops_t *plan_ops;
    airy_plan_strategy_t *plan_strat;
    airy_err_t ce;

    __builtin_memset(&acfg, 0, sizeof(acfg));
    acfg.request_timeout_ms = svc->process_timeout_ms;
    svc->llm_adapter = llm_svc_adapter_create(&acfg);
    if (!svc->llm_adapter) {
        SVC_LOG_ERROR("ThinkDual: llm_svc_adapter create failed");
        think_svc_drop(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "llm adapter create failed");
    }
    SVC_LOG_INFO("ThinkDual: llm_svc_adapter created (socket=%s)",
                 llm_svc_adapter_is_connected(svc->llm_adapter) ? "connected" : "pending");

    plan_ops = are_ops_get_plan();
    plan_strat =
        (plan_ops && plan_ops->create_reactive) ? plan_ops->create_reactive(NULL) : NULL;
    if (!plan_strat) {
        SVC_LOG_ERROR("ThinkDual: plan strategy unavailable (%s), refusing bare "
                      "engine (BAN-257)",
                      plan_ops ? "factory failed" : "ops not injected");
        think_svc_drop(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "plan strategy unavailable");
    }
    SVC_LOG_INFO("ThinkDual: reactive planner created (plan=%p)", (void *)plan_strat);

    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.cognition_default_timeout_ms = svc->process_timeout_ms;
    cfg.cognition_max_retries = 3;
    cfg.feedback_callback = think_fb_cb;
    cfg.feedback_user_data = svc;
    cfg.perf_light = config ? config->perf_light : 0;

    ce = airy_cognition_create_ex_take(&cfg, plan_strat, NULL, &svc->engine);
    if (ce != AIRY_SUCCESS || !svc->engine) {
        SVC_LOG_ERROR("ThinkDual: cognition engine create failed (err=%d)", (int)ce);
        think_svc_drop(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "cognition create failed");
    }

    think_eng_bind(svc, config);
    return svc;
}

static void think_log_ready(const think_service_t *svc, const think_service_config_t *config)
{
    SVC_LOG_INFO("ThinkDual: service ready (engine=%p, adapter=%p, tc3=%s/%s/%s, enabled=%d)",
                 (void *)svc->engine, (void *)svc->llm_adapter,
                 svc->think2_slow_model[0] ? svc->think2_slow_model : "(default)",
                 svc->think1_fast_model[0] ? svc->think1_fast_model : "(default)",
                 svc->think1_prof_model[0] ? svc->think1_prof_model : "(default)",
                 config ? config->enabled : 1);
}

think_service_t *think_service_create(const think_service_config_t *config)
{
    think_service_t *svc = (think_service_t *)AIRY_CALLOC(1, sizeof(think_service_t));
    uint32_t cap;
    orch_config_t orch_cfg;

    if (!svc)
        AIRY_ERROR_NULL(AIRY_ERR_OUT_OF_MEMORY, "think service alloc failed");

    airy_mtx_init(&svc->lock);
    if (config) {
        think_copy_slot(svc->think2_slow_model, sizeof(svc->think2_slow_model),
                        config->think2_slow_model);
        think_copy_slot(svc->think1_fast_model, sizeof(svc->think1_fast_model),
                        config->think1_fast_model);
        think_copy_slot(svc->think1_prof_model, sizeof(svc->think1_prof_model),
                        config->think1_prof_model);
    }
    svc->slot_deg = (!svc->think2_slow_model[0] || !svc->think1_fast_model[0] ||
                     !svc->think1_prof_model[0]);
    svc->process_timeout_ms = (config && config->process_timeout_ms > 0) ?
                                  config->process_timeout_ms :
                                  THINK_DEFAULT_TIMEOUT_MS;
    cap = (config && config->max_feedback_events > 0) ? config->max_feedback_events :
                                                        THINK_DEFAULT_MAX_EVENTS;
    svc->event_capacity = cap;
    svc->events = (think_feedback_event_t *)AIRY_CALLOC(cap, sizeof(think_feedback_event_t));
    if (!svc->events) {
        think_svc_drop(svc);
        AIRY_ERROR_NULL(AIRY_ERR_OUT_OF_MEMORY, "think event buffer alloc failed");
    }

    if (!think_init_eng(svc, config))
        return NULL;
    /* 0.1.21 A-8：声明 = 注册 = 生效。引擎已接线，此处读回运行态；
     * 未闭合即拒绝启动，不以默认值兜底。 */
    if (think_attest(svc, config) != 0) {
        SVC_LOG_ERROR("ThinkDual: 配置生效自证未闭合，拒绝启动");
        think_svc_drop(svc);
        AIRY_ERROR_NULL(AIRY_ERR_SVC_CONFIG, "think config attestation rejected");
    }
    think_log_ready(svc, config);

    /* S-5 (2026-08-21): 恢复流程编排器（orchestrator，与 engine_process
     * 双管线并存）。orchestrator 自带熔断/重试/超时/进度/取消与自定义
     * pipeline，其 LLM 调用经 daemon_rpc_call 直连 llm_d。 */
    airy_mtx_init(&svc->orch_lock);
    svc->next_run_id = 1;
    orch_config_get_defaults(&orch_cfg);
    orch_cfg.timeout_ms = svc->process_timeout_ms;
    svc->orch = orchestrator_create(&orch_cfg);
    if (!svc->orch) {
        SVC_LOG_ERROR("ThinkDual: orchestrator create failed");
        airy_mtx_destroy(&svc->orch_lock);
        think_svc_drop(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "orchestrator create failed");
    }
    SVC_LOG_INFO("ThinkDual: orchestrator ready (timeout=%ums, retries=%u, breaker=%s)",
                 orch_cfg.timeout_ms, orch_cfg.max_retries,
                 orch_cfg.enable_circuit_breaker ? "on" : "off");
    think_orch_ops_inject(svc);
    think_mw_snap(svc);
    return svc;
}

void think_service_destroy(think_service_t *svc)
{
    if (!svc)
        return;
    think_orch_ops_inject(NULL);
    /* 编排器运行槽清理：释放未完成 run 的输入与结果 */
    for (uint32_t i = 0; i < THINK_ORCH_MAX_RUNS; i++) {
        think_orch_run_t *r = &svc->runs[i];
        if (r->run_id > 0) {
            airy_mtx_lock(&svc->orch_lock);
            if (r->state == 1)
                r->state = 4;
            airy_mtx_unlock(&svc->orch_lock);
            (void)airy_platform_thread_join(r->thread, NULL);
            AIRY_FREE(r->input);
            r->input = NULL;
            if (r->results) {
                for (size_t j = 0; j < r->result_count; j++)
                    orchestrator_result_free(&r->results[j]);
                AIRY_FREE(r->results);
                r->results = NULL;
            }
            r->run_id = 0;
            r->state = 4;
        }
    }
    airy_mtx_destroy(&svc->orch_lock);
    think_gc_purge(svc);
    /* 装配尾段与半成品回滚同一实现（think_svc_drop）：order 一致，
     * 避免两处销毁序列各自漂移。 */
    think_svc_drop(svc);
}

int think_service_process(think_service_t *svc, const char *session_id, const char *prompt,
                          const char *gccp_answers, int gccp_confirmed,
                          think_process_result_t *out_result)
{
    if (!svc || !prompt || !out_result)
        return AIRY_ERR_INVALID_PARAM;
    out_result->json = NULL;
    out_result->json_len = 0;

    size_t plen = strlen(prompt);
    if (plen == 0)
        return AIRY_ERR_INVALID_PARAM;

    airy_mtx_lock(&svc->lock);
    svc->event_head = 0;
    svc->event_count = 0;
    svc->dual_invocations++;
    /* C-19：请求侧槽位热重载（未变路径仅一次 stat）；槽位缺省显式落
     * grad_degraded 事件，禁止把角色模型回落当成正常配置静默放行。 */
    think_slot_load(svc);
    if (svc->slot_deg)
        think_ev_add(svc, 3, "grad_degraded",
                     "{\"reason\":\"slot_unset\",\"degraded\":1,\"review_required\":true}");

    /* GCCP 会话隔离（2026-08-25 加固）：交互状态按 session_id 维度存取，
     * 杜绝多客户端并发串台。active_session 供回调在引擎同步调用中读取。 */
    const char *sid = (session_id && *session_id) ? session_id : "default";
    AIRY_STRNCPY_TERM(svc->active_session, sid, sizeof(svc->active_session));
    /* L-8（0.1.21）：预确认标记与 active_session 同步落位（每请求显式
     * 赋值，无跨轮残留）；交互回调据此跳过挂起。 */
    svc->active_confirmed = gccp_confirmed ? 1u : 0u;
    think_gc_expire(svc);
    think_gccp_session_t *sess = think_sess_get(svc, sid);

    /* GCCP 两段式交互第二段：客户端携带答案重发——暂存到当前会话，引擎
     * Phase 0 的交互回调（think_probe_cb）会取走它完成目标确认。
     * 单次有效，无论引擎是否消费，process 结束统一清理，避免泄漏到下一轮。 */
    if (gccp_answers && *gccp_answers && sess)
        think_ans_store(sess, gccp_answers);

    airy_task_plan_t *plan = NULL;
    airy_err_t err = airy_cognition_process(svc->engine, prompt, plen, &plan);
    if (err != AIRY_SUCCESS || !plan) {
        /* 引擎返回成功却无 plan 属契约违约，按 UNKNOWN 记；其余保留原码。 */
        int err_code = (err != AIRY_SUCCESS) ? (int)err : AIRY_ERR_UNKNOWN;

        /* GCCP 两段式交互第一段（P-A）：引擎挂起（交互回调返回哨兵），
         * 问题集已捕获到当前会话——返回给客户端，语义为成功
         * （客户端据 gccp_need_interaction 进入问答轮）。 */
        if (err_code == AIRY_ERR_GCCP_INTERACTION) {
            SVC_LOG_INFO("ThinkDual: GCCP interaction pending (session=%s), returning questions",
                         sid);
            cJSON *root = cJSON_CreateObject();
            if (root) {
                cJSON_AddBoolToObject(root, "gccp_need_interaction", 1);
                cJSON_AddStringToObject(root, "gccp_questions",
                                        (sess && sess->questions) ? sess->questions : "[]");
                cJSON *st = cJSON_CreateObject();
                cJSON_AddNumberToObject(st, "dual_invocations", svc->dual_invocations);
                cJSON_AddNumberToObject(st, "dual_corrections", svc->dual_corrections);
                cJSON_AddItemToObject(root, "stats", st);
                cJSON_AddItemToObject(root, "feedback", think_ev_json(svc));
                think_res_meta(root, svc);
                out_result->json = cJSON_PrintUnformatted(root);
                cJSON_Delete(root);
            }
            /* 清理本轮暂存的答案（第一段无答案；防泄漏） */
            think_ans_drop(sess);
            airy_mtx_unlock(&svc->lock);
            if (!out_result->json)
                return AIRY_ERR_OUT_OF_MEMORY;
            out_result->json_len = strlen(out_result->json);
            return AIRY_SUCCESS;
        }

        /* 清理本次交互暂存/累计的答案（真实失败路径，防泄漏到下一轮） */
        think_ans_clear(sess);
        /* C-10（0.1.21）：归因快照必须在解锁前取——事件环属本轮请求。 */
        think_fail_attr_t attr;
        think_fail_attr(svc, &attr);
        airy_mtx_unlock(&svc->lock);
        SVC_LOG_ERROR("ThinkDual: cognition process failed (err=%d)", err_code);

        cJSON *root = cJSON_CreateObject();
        if (root) {
            /* P-V：失败必须显式标记降级，且原始错误码不被折叠成 UNKNOWN，
             * 否则上层无法区分"思考未参与"与"思考成功"。 */
            cJSON_AddBoolToObject(root, "degraded", 1);
            /* C-10（0.1.21）：错误 data 固定携带归因五字段，形状不随失败
             * 类型变化；无事件证据时为零/空串，CLI 据此退回错误码。 */
            cJSON_AddNumberToObject(root, "stage", attr.stage);
            cJSON_AddNumberToObject(root, "grad_rounds", attr.rounds);
            cJSON_AddNumberToObject(root, "grad_rejections", attr.rejections);
            cJSON_AddStringToObject(root, "affected_node", attr.affected_node);
            cJSON_AddStringToObject(root, "err_detail", attr.err_detail);
            cJSON *st = cJSON_CreateObject();
            cJSON_AddNumberToObject(st, "err_code", err_code);
            cJSON_AddNumberToObject(st, "dual_invocations", svc->dual_invocations);
            cJSON_AddNumberToObject(st, "dual_corrections", svc->dual_corrections);
            cJSON_AddItemToObject(root, "stats", st);
            cJSON_AddItemToObject(root, "feedback", think_ev_json(svc));
            think_res_meta(root, svc);
            out_result->json = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
        }
        return err_code;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        airy_task_plan_free(plan);
        /* 清理本次交互暂存/累计的答案（未消费场景：need_interaction=0） */
        think_ans_clear(sess);
        airy_mtx_unlock(&svc->lock);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    cJSON *plan_json = think_plan_json(plan);
    if (plan_json)
        cJSON_AddItemToObject(root, "plan", plan_json);

    cJSON_AddItemToObject(root, "feedback", think_ev_json(svc));
    think_res_meta(root, svc);

    think_stat_sync(svc);
    cJSON *st = cJSON_CreateObject();
    cJSON_AddNumberToObject(st, "dual_invocations", svc->dual_invocations);
    cJSON_AddNumberToObject(st, "dual_corrections", svc->dual_corrections);
    cJSON_AddNumberToObject(st, "node_count", (double)plan->task_plan_node_count);
    cJSON_AddItemToObject(root, "stats", st);

    out_result->json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    airy_task_plan_free(plan);
    /* 清理本次交互暂存/累计的答案（第二段回调已消费则暂存指针已置 NULL） */
    think_ans_clear(sess);
    airy_mtx_unlock(&svc->lock);

    if (!out_result->json)
        return AIRY_ERR_OUT_OF_MEMORY;
    out_result->json_len = strlen(out_result->json);
    SVC_LOG_INFO("ThinkDual: process ok (prompt_len=%zu, result_len=%zu)", plen,
                 out_result->json_len);
    return AIRY_SUCCESS;
}

void think_result_free(think_process_result_t *res)
{
    if (!res)
        return;
    AIRY_FREE(res->json);
    res->json = NULL;
    res->json_len = 0;
}

int think_service_ready(const think_service_t *svc)
{
    return (svc && svc->engine && svc->llm_adapter) ? 1 : 0;
}

struct llm_svc_adapter_s *think_service_llm_adapter(think_service_t *svc)
{
    return svc ? svc->llm_adapter : NULL;
}
