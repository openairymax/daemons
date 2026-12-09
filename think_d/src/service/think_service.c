// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file think_service.c
 * @brief Dual-think system service — core domain (split, 2026-08-27).
 *
 * 2026-08-27 域拆分（1067 行 → 2 文件）：
 *   - think_service.c  核心域：生命周期、GCCP 会话、认知引擎 process
 *   - think_orch.c     编排器域：orchestrator 同步执行 + ops 表注入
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

#include "think_orch_internal.h"

/* §271：规划策略工厂经契约分发——reactive/reflective 载荷已迁出机制核，
 * ops 由 svc_prepare 期 are_ops_set_plan() 注入（payload_registry）。 */
#include "airy_plan_ops.h"
#include "checkpoint.h" /* O-48/O-49：检查点存储 init（airy_checkpoint_init） */

#include "config_attest.h"
#include "svc_model_defaults.h"

#include <stdlib.h>

static void think_sync_engine_stats(think_service_t *svc);

/* ── GCCP 会话表管理（2026-08-25 加固，调用方须已持有 svc->lock）────── */

static uint64_t think_gccp_now_ms(void)
{
    return airy_time_ms();
}

static void think_gccp_free_session(think_gccp_session_t *s)
{
    if (!s)
        return;
    AIRY_FREE(s->questions);
    s->questions = NULL;
    AIRY_FREE(s->answers);
    s->answers = NULL;
    s->session_id[0] = '\0';
    s->updated_ms = 0;
}

/* 释放本轮暂存交互答案（幂等；防泄漏到下一轮）。 */
static void think_ans_drop(think_gccp_session_t *s)
{
    if (!s)
        return;
    AIRY_FREE(s->answers);
    s->answers = NULL;
}

/* 过期会话清理（TTL 节流：每 60s 至多全表扫描一次）。 */
static void think_gccp_expire_old(think_service_t *svc)
{
    uint64_t now = think_gccp_now_ms();
    if (now - svc->gccp_last_expire_ms < 60000u)
        return;
    svc->gccp_last_expire_ms = now;
    for (uint32_t i = 0; i < THINK_GCCP_MAX_SESSIONS; i++) {
        think_gccp_session_t *s = &svc->gccp_sessions[i];
        if (s->session_id[0] && (s->questions || s->answers) &&
            now - s->updated_ms > THINK_GCCP_TTL_MS)
            think_gccp_free_session(s);
    }
}

static think_gccp_session_t *think_gccp_find(think_service_t *svc, const char *session_id)
{
    if (!svc || !session_id)
        return NULL;
    for (uint32_t i = 0; i < THINK_GCCP_MAX_SESSIONS; i++) {
        think_gccp_session_t *s = &svc->gccp_sessions[i];
        if (s->session_id[0] && strcmp(s->session_id, session_id) == 0)
            return s;
    }
    return NULL;
}

/* 查找或创建会话；槽位满时 LRU 驱逐最旧会话。 */
static think_gccp_session_t *think_gccp_get_or_create(think_service_t *svc,
                                                      const char *session_id)
{
    think_gccp_session_t *hit = think_gccp_find(svc, session_id);
    if (hit)
        return hit;

    think_gccp_session_t *free_slot = NULL;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < THINK_GCCP_MAX_SESSIONS; i++) {
        think_gccp_session_t *s = &svc->gccp_sessions[i];
        if (!s->session_id[0]) {
            free_slot = s;
            break;
        }
        if (s->updated_ms < oldest) {
            oldest = s->updated_ms;
            free_slot = s;
        }
    }
    if (!free_slot)
        return NULL;
    think_gccp_free_session(free_slot); /* 驱逐旧会话（若为 LRU 槽） */
    AIRY_STRNCPY_TERM(free_slot->session_id, session_id, sizeof(free_slot->session_id));
    free_slot->updated_ms = think_gccp_now_ms();
    return free_slot;
}

static void think_gccp_cleanup_all(think_service_t *svc)
{
    for (uint32_t i = 0; i < THINK_GCCP_MAX_SESSIONS; i++)
        think_gccp_free_session(&svc->gccp_sessions[i]);
}

static void think_feedback_cb(int level, const char *module, const char *event, const char *data,
                              size_t data_len, void *user_data)
{
    think_service_t *svc = (think_service_t *)user_data;
    if (!svc)
        return;

    airy_mtx_lock(&svc->lock);
    think_feedback_event_t *slot = &svc->events[svc->event_head];
    slot->level = level;
    if (module)
        __builtin_memcpy(slot->module, module,
                         (strlen(module) < sizeof(slot->module)) ? strlen(module) + 1 :
                                                                   sizeof(slot->module));
    else
        slot->module[0] = '\0';
    if (event)
        __builtin_memcpy(slot->event, event,
                         (strlen(event) < sizeof(slot->event)) ? strlen(event) + 1 :
                                                                 sizeof(slot->event));
    else
        slot->event[0] = '\0';
    if (data && data_len > 0) {
        size_t n = (data_len < sizeof(slot->data) - 1) ? data_len : sizeof(slot->data) - 1;
        __builtin_memcpy(slot->data, data, n);
        slot->data[n] = '\0';
    } else {
        slot->data[0] = '\0';
    }
    svc->event_head = (svc->event_head + 1) % svc->event_capacity;
    if (svc->event_count < svc->event_capacity)
        svc->event_count++;
    airy_mtx_unlock(&svc->lock);

    SVC_LOG_DEBUG("ThinkDual feedback: level=%d module=%s event=%s", level, module ? module : "?",
                  event ? event : "?");
}

/* ── GCCP 交互回调（两段式协议, P-A 2026-08-23）─────────────────────
 *
 * think_d↔客户端是异步 RPC 往返，回调内无法同步收集答案，因此：
 *   第一段（无 gccp_answers）：把 probe 的问题集序列化进当前会话
 *     （svc->active_session 对应的 gccp_sessions[] 条目），返回哨兵
 *     AIRY_GCCP_INTERACT_PENDING——引擎返回 AIRY_ERR_GCCP_INTERACTION，
 *     think_service_process 捕获后把问题集随结果 JSON 回给客户端
 *     （gccp_need_interaction=1）。
 *   第二段（携带 gccp_answers 重发）：从当前会话取出暂存的答案 JSON，
 *     引擎据此完成目标确认并正常进入后续 Phase（GCCP+GRAD 完整链路）。
 * 调用约定：svc->lock 已由 think_service_process 持有（引擎调用串行化），
 * 本回调与 process 同线程执行，直接读写 svc->gccp_sessions[] 字段，
 * 不得重复加锁。 */
static char *think_gccp_interact_cb(const airy_gccp_probe_t *probe, void *user_data)
{
    think_service_t *svc = (think_service_t *)user_data;
    if (!svc || !probe)
        return NULL;

    think_gccp_session_t *sess = think_gccp_get_or_create(svc, svc->active_session);
    if (!sess) {
        SVC_LOG_ERROR("ThinkDual: GCCP session table full, cannot record interaction");
        return AIRY_STRDUP(AIRY_GCCP_INTERACT_PENDING); /* 兜底挂起，避免误收敛 */
    }

    /* 第二段：本会话已暂存答案，直接交给引擎确认（单次有效，用完即清；
     * 同时清理问题集，避免残留到下一轮第一段）。 */
    if (sess->answers) {
        char *answers = sess->answers;
        sess->answers = NULL;
        AIRY_FREE(sess->questions);
        sess->questions = NULL;
        sess->updated_ms = think_gccp_now_ms();
        SVC_LOG_INFO("ThinkDual: GCCP answers consumed (pass 2, session=%s), resuming",
                     sess->session_id);
        return answers; /* OWNER -> airy_gccp_confirm 释放 */
    }

    /* 第一段：序列化问题集到当前会话，返回哨兵挂起本轮处理。 */
    cJSON *qarr = cJSON_CreateArray();
    if (qarr) {
        for (size_t i = 0; i < probe->question_count; i++) {
            const airy_gccp_question_t *q = &probe->questions[i];
            cJSON *qj = cJSON_CreateObject();
            cJSON_AddStringToObject(qj, "id", q->id);
            cJSON_AddStringToObject(qj, "question", q->question);
            cJSON_AddStringToObject(qj, "hint", q->hint);
            cJSON_AddBoolToObject(qj, "required", q->required ? 1 : 0);
            cJSON_AddItemToArray(qarr, qj);
        }
        char *qjson = cJSON_PrintUnformatted(qarr);
        cJSON_Delete(qarr);
        if (qjson) {
            AIRY_FREE(sess->questions);
            sess->questions = qjson;
            sess->updated_ms = think_gccp_now_ms();
            SVC_LOG_INFO("ThinkDual: GCCP questions captured (%zu, session=%s), pending",
                         probe->question_count, sess->session_id);
        }
    }
    return AIRY_STRDUP(AIRY_GCCP_INTERACT_PENDING);
}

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
    airy_cognition_set_gccp_interact(svc->engine, think_gccp_interact_cb, svc);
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
    cfg.feedback_callback = think_feedback_cb;
    cfg.feedback_user_data = svc;
    cfg.perf_light = config ? config->perf_light : 0;

    ce = airy_cognition_create_ex_take(&cfg, plan_strat, NULL, NULL, &svc->engine);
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

/* 0.1.19 §3.5 缺陷5：对启动时消费的 model.yaml think 段照快照。
 * 路径与 cfg_load() 同源（$AIRY_CONFIG_DIR/model.yaml），缺席者
 * valid=0 静默停用。 */
static void think_mw_snap(think_service_t *svc)
{
    char model_path[1024];
    const char *cfg_dir = airy_config_dir();
    int plen;

    if (!cfg_dir)
        return;
    plen = snprintf(model_path, sizeof(model_path), "%s/model.yaml", cfg_dir);
    if (plen > 0 && plen < (int)sizeof(model_path))
        (void)svc_mw_init(&svc->mw, model_path, "think_d");
}

/* ── 配置生效自证（0.1.21 A-8）───────────────────────────────────────
 * 三处对账：GRAD 开关「声明 vs 引擎持有」，三个模型槽「声明 vs 生效」，
 * 以及槽位是否指向 model.yaml 真实声明的模型 id（展示名不是 id）。
 * 环境变量显式指定时不对账声明表——外部声明不被文件注册表约束。 */

#define THINK_ATTEST_IDS 16

static int think_slot_reg(char ids[][SVC_MODEL_ID_MAX], size_t n, int have_ids,
                          const char *declared, unsigned role)
{
    char env[SVC_MODEL_ID_MAX];
    if (!have_ids || !declared || !declared[0] ||
        svc_slot_env(role, env, sizeof(env), NULL))
        return AIRY_ATTEST_REG_NA;
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(ids[i], declared) == 0)
            return AIRY_ATTEST_REG_HIT;
    }
    return AIRY_ATTEST_REG_MISS;
}

static int think_attest(const think_service_t *svc, const think_service_config_t *config)
{
    char ids[THINK_ATTEST_IDS][SVC_MODEL_ID_MAX];
    char path[1024];
    size_t id_n = 0;
    int have_ids = 0;
    const char *cfg_dir = airy_config_dir();
    const char *esc = getenv("AIRY_ALLOW_UNKNOWN_MODEL");
    const char *t2 = config ? config->think2_slow_model : "";
    const char *t1f = config ? config->think1_fast_model : "";
    const char *t1p = config ? config->think1_prof_model : "";

    if (cfg_dir) {
        int len = snprintf(path, sizeof(path), "%s/model.yaml", cfg_dir);
        if (len > 0 && len < (int)sizeof(path))
            have_ids = (model_ids_from_yaml(path, ids, THINK_ATTEST_IDS, &id_n) == 0);
    }

    char en_decl[2] = {(config && config->enabled) ? '1' : '0', '\0'};
    char en_eff[2] = {cog_grad_on(svc->engine) ? '1' : '0', '\0'};
    airy_attest_item_t items[4] = {
        {.key = "think.enabled",
         .declared = en_decl,
         .effective = en_eff,
         .in_registry = AIRY_ATTEST_REG_NA},
        {.key = "think.t2",
         .declared = t2,
         .effective = svc->think2_slow_model,
         .in_registry = think_slot_reg(ids, id_n, have_ids, t2, SVC_SLOT_T2)},
        {.key = "think.t1f",
         .declared = t1f,
         .effective = svc->think1_fast_model,
         .in_registry = think_slot_reg(ids, id_n, have_ids, t1f, SVC_SLOT_T1F)},
        {.key = "think.t1p",
         .declared = t1p,
         .effective = svc->think1_prof_model,
         .in_registry = think_slot_reg(ids, id_n, have_ids, t1p, SVC_SLOT_T1P)},
    };
    airy_attest_opts_t opts = {.owner = "think_d", .allow_unknown = (esc && esc[0]) ? 1 : 0};
    airy_attest_result_t res;

    return airy_attest_run(&opts, items, 4, &res) == AIRY_SUCCESS ? 0 : -1;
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
    /* 编排器运行槽清理：释放未完成 run 的输入与结果 */
    for (uint32_t i = 0; i < THINK_ORCH_MAX_RUNS; i++) {
        think_orch_run_t *r = &svc->runs[i];
        if (r->run_id > 0) {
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
    think_gccp_cleanup_all(svc);
    /* 装配尾段与半成品回滚同一实现（think_svc_drop）：order 一致，
     * 避免两处销毁序列各自漂移。 */
    think_svc_drop(svc);
}

/* 字符串数组 -> cJSON 字符串数组，NULL 元素跳过；depends/inputs/outputs/
 * entry_points 四处同形序列化的唯一实现。 */
static void think_add_strs(cJSON *obj, const char *key, char *const *arr, size_t cnt)
{
    cJSON *a = cJSON_CreateArray();

    for (size_t i = 0; arr && i < cnt; i++) {
        if (arr[i])
            cJSON_AddItemToArray(a, cJSON_CreateString(arr[i]));
    }
    cJSON_AddItemToObject(obj, key, a);
}

static cJSON *think_plan_to_json(const airy_task_plan_t *plan)
{
    if (!plan)
        return NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return NULL;
    cJSON_AddStringToObject(root, "task_plan_id", plan->task_plan_id ? plan->task_plan_id : "");
    cJSON_AddNumberToObject(root, "node_count", (double)plan->task_plan_node_count);
    cJSON *nodes = cJSON_CreateArray();
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        const airy_task_node_t *n = plan->task_plan_nodes[i];
        if (!n)
            continue;
        cJSON *nj = cJSON_CreateObject();
        cJSON_AddStringToObject(nj, "id", n->task_node_id ? n->task_node_id : "");
        cJSON_AddStringToObject(nj, "goal", n->task_node_goal ? n->task_node_goal : "");
        cJSON_AddStringToObject(nj, "handler",
                                n->task_node_handler_name ? n->task_node_handler_name : "");
        cJSON_AddStringToObject(nj, "role", n->task_node_agent_role ? n->task_node_agent_role : "");
        think_add_strs(nj, "depends", n->task_node_depends_on, n->task_node_depends_count);
        /* GRAD quadruple-check metadata (E-01 data dependency / E-03
         * resource conservation / E-04 purpose drift): outputs inputs/outputs/
         * cost/invariant_guard in full, proving the DAG is not pure display. */
        think_add_strs(nj, "inputs", n->task_node_inputs, n->task_node_inputs_count);
        think_add_strs(nj, "outputs", n->task_node_outputs, n->task_node_outputs_count);
        cJSON_AddNumberToObject(nj, "cost_time_ms", (double)n->task_node_cost_time_ms);
        cJSON_AddNumberToObject(nj, "cost_mem_mb", (double)n->task_node_cost_mem_mb);
        cJSON_AddBoolToObject(nj, "invariant_guard", n->task_node_invariant_guard != 0);
        cJSON_AddItemToArray(nodes, nj);
    }
    cJSON_AddItemToObject(root, "nodes", nodes);

    think_add_strs(root, "entry_points", plan->task_plan_entry_points,
                   plan->task_plan_entry_count);
    return root;
}

/* 反馈事件环形缓冲按统一字段契约序列化；三处响应共用同一形状。 */
static cJSON *think_ev_json(const think_service_t *svc)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr)
        return NULL;
    for (uint32_t i = 0; i < svc->event_count; i++) {
        const think_feedback_event_t *ev = &svc->events[i];
        cJSON *ej = cJSON_CreateObject();
        cJSON_AddNumberToObject(ej, "level", ev->level);
        cJSON_AddStringToObject(ej, "module", ev->module);
        cJSON_AddStringToObject(ej, "event", ev->event);
        cJSON_AddStringToObject(ej, "data", ev->data);
        cJSON_AddItemToArray(arr, ej);
    }
    return arr;
}

/* C-10（0.1.21）：失败归因快照。
 *
 * 引擎把"失败在哪一环、哪个节点"申报在反馈事件里（manual_review_required
 * / grad_no_llm / grad_arbiter_failure_error），daemon 只搬运、不推断，
 * CLI 与事件因此看到同一份证据。必须在 svc->lock 内调用：下一轮 process
 * 起始会清零事件环，解锁后读取可能串到别的请求。 */
typedef struct {
    uint32_t stage;
    uint32_t rounds;
    uint32_t rejections;
    char affected_node[64];
    char err_detail[192];
} think_fail_attr_t;

static void think_fail_attr(const think_service_t *svc, think_fail_attr_t *attr)
{
    __builtin_memset(attr, 0, sizeof(*attr));
    if (!svc || !svc->events)
        return;
    for (uint32_t i = 0; i < svc->event_count; i++) {
        const think_feedback_event_t *ev = &svc->events[i];
        if (strcmp(ev->event, "manual_review_required") != 0 &&
            strcmp(ev->event, "grad_no_llm") != 0 &&
            strcmp(ev->event, "grad_arbiter_failure_error") != 0)
            continue;
        cJSON *root = cJSON_Parse(ev->data);
        if (!root)
            continue;
        __builtin_memset(attr, 0, sizeof(*attr));
        const cJSON *stage = cJSON_GetObjectItem(root, "stage");
        const cJSON *rounds = cJSON_GetObjectItem(root, "rounds");
        const cJSON *round1 = cJSON_GetObjectItem(root, "round");
        const cJSON *rej = cJSON_GetObjectItem(root, "rejections");
        const cJSON *node = cJSON_GetObjectItem(root, "affected_node");
        const cJSON *name = cJSON_GetObjectItem(root, "stage_name");
        const cJSON *detail = cJSON_GetObjectItem(root, "detail");
        const cJSON *code = cJSON_GetObjectItem(root, "err");
        const char *sname = cJSON_IsString(name) ? name->valuestring : NULL;
        const char *sdet = cJSON_IsString(detail) ? detail->valuestring : NULL;
        if (cJSON_IsNumber(stage))
            attr->stage = (uint32_t)stage->valuedouble;
        if (cJSON_IsNumber(rounds))
            attr->rounds = (uint32_t)rounds->valuedouble;
        else if (cJSON_IsNumber(round1))
            attr->rounds = (uint32_t)round1->valuedouble;
        if (cJSON_IsNumber(rej))
            attr->rejections = (uint32_t)rej->valuedouble;
        if (cJSON_IsString(node))
            snprintf(attr->affected_node, sizeof(attr->affected_node), "%s", node->valuestring);
        if (sname && sdet)
            snprintf(attr->err_detail, sizeof(attr->err_detail), "%s: %s", sname, sdet);
        else if (sname && cJSON_IsNumber(code))
            snprintf(attr->err_detail, sizeof(attr->err_detail), "%s: err=%d", sname,
                     (int)code->valuedouble);
        else if (sdet)
            snprintf(attr->err_detail, sizeof(attr->err_detail), "%s", sdet);
        else if (cJSON_IsNumber(code))
            snprintf(attr->err_detail, sizeof(attr->err_detail), "err=%d",
                     (int)code->valuedouble);
        else if (sname)
            snprintf(attr->err_detail, sizeof(attr->err_detail), "%s", sname);
        cJSON_Delete(root);
    }
}

/* 调用方须已持有 svc->lock：向本轮事件环追加一条本地事件（非引擎回执）。 */
static void think_ev_add(think_service_t *svc, int level, const char *event, const char *data)
{
    think_feedback_event_t *slot = &svc->events[svc->event_head];
    slot->level = level;
    AIRY_STRNCPY_TERM(slot->module, "think_d", sizeof(slot->module));
    AIRY_STRNCPY_TERM(slot->event, event, sizeof(slot->event));
    AIRY_STRNCPY_TERM(slot->data, data ? data : "", sizeof(slot->data));
    svc->event_head = (svc->event_head + 1) % svc->event_capacity;
    if (svc->event_count < svc->event_capacity)
        svc->event_count++;
}

/* 本轮事件环内是否出现指定事件（自 head 逆序，环满时只看最新 capacity 条）。 */
static int think_ev_flag(const think_service_t *svc, const char *event)
{
    for (uint32_t i = 0; i < svc->event_count; ++i) {
        uint32_t idx = (svc->event_head + svc->event_capacity - 1 - i) % svc->event_capacity;
        if (strcmp(svc->events[idx].event, event) == 0)
            return 1;
    }
    return 0;
}

/* C-19：结果元数据——本轮回显实际生效的三 model_id，GRAD 未真正运行时
 * 显式标 grad_degraded（引擎 grad_no_llm / 槽位缺省均视为降级）。 */
static void think_res_meta(cJSON *root, const think_service_t *svc)
{
    cJSON *m = cJSON_CreateObject();
    if (!m)
        return;
    cJSON_AddStringToObject(m, "t2", svc->think2_slow_model[0] ? svc->think2_slow_model : "");
    cJSON_AddStringToObject(m, "t1f",
                            svc->think1_fast_model[0] ? svc->think1_fast_model : "");
    cJSON_AddStringToObject(m, "t1p",
                            svc->think1_prof_model[0] ? svc->think1_prof_model : "");
    cJSON_AddItemToObject(root, "models", m);
    if (svc->slot_deg || think_ev_flag(svc, "grad_no_llm") ||
        think_ev_flag(svc, "grad_degraded"))
        cJSON_AddBoolToObject(root, "grad_degraded", 1);
}

/* C-19-05：槽位热重载。model.yaml 变更后，下一个请求即在锁内重解析
 * slots 段并重接线；新值指向未注册模型时拒绝整次应用、保留旧槽位（高
 * 声日志），绝不让悬空引用静默生效。环境显式指定的角色不受文件注册表
 * 约束（与 A-8 自证口径一致）。 */
static void think_slots_reload(think_service_t *svc)
{
    char ids[THINK_ATTEST_IDS][SVC_MODEL_ID_MAX];
    char path[1024];
    svc_model_slots_t next;
    size_t id_n = 0;
    int have_ids, len;
    const char *cfg_dir = airy_config_dir();

    if (!cfg_dir || svc_mw_check(&svc->mw) != 1)
        return;
    len = snprintf(path, sizeof(path), "%s/model.yaml", cfg_dir);
    if (len <= 0 || len >= (int)sizeof(path))
        return;

    AIRY_MEMSET(&next, 0, sizeof(next));
    next.enabled = 1;
    if (svc_slot_resolve(path, &next) != 0) {
        SVC_LOG_WARN("C-19: think_d slot reload skipped (yaml unreadable), "
                     "keeping previous slots");
        return;
    }
    have_ids = (model_ids_from_yaml(path, ids, THINK_ATTEST_IDS, &id_n) == 0);
    for (unsigned i = 0; i < SVC_SLOT_N; ++i) {
        char env[SVC_MODEL_ID_MAX];
        const char *v = svc_slot_get(&next, i);
        int hit = 0;
        if (!v[0] || svc_slot_env(i, env, sizeof(env), NULL))
            continue;
        for (size_t k = 0; have_ids && k < id_n; ++k)
            hit = hit || strcmp(ids[k], v) == 0;
        if (!hit) {
            SVC_LOG_ERROR("C-19: think_d slot %s='%s' 未在 model.yaml models 注册，"
                          "拒绝本次热重载，保留旧槽位",
                          svc_slot_name(i), v);
            return;
        }
    }

    AIRY_STRNCPY_TERM(svc->think2_slow_model, next.t2, sizeof(svc->think2_slow_model));
    AIRY_STRNCPY_TERM(svc->think1_fast_model, next.t1f, sizeof(svc->think1_fast_model));
    AIRY_STRNCPY_TERM(svc->think1_prof_model, next.t1p, sizeof(svc->think1_prof_model));
    svc->slot_deg = (!next.t2[0] || !next.t1f[0] || !next.t1p[0]);
    airy_cognition_set_tc3_models(svc->engine, next.t2[0] ? next.t2 : NULL,
                                  next.t1f[0] ? next.t1f : NULL,
                                  next.t1p[0] ? next.t1p : NULL);
    (void)svc_mw_rebase(&svc->mw, NULL);
    SVC_LOG_INFO("C-19: think_d slots reloaded t2=%s t1f=%s t1p=%s",
                 next.t2[0] ? next.t2 : "(default)", next.t1f[0] ? next.t1f : "(default)",
                 next.t1p[0] ? next.t1p : "(default)");
}

int think_service_process(think_service_t *svc, const char *session_id, const char *prompt,
                          const char *gccp_answers, think_process_result_t *out_result)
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
    think_slots_reload(svc);
    if (svc->slot_deg)
        think_ev_add(svc, 3, "grad_degraded",
                     "{\"reason\":\"slot_unset\",\"degraded\":1,\"review_required\":true}");

    /* GCCP 会话隔离（2026-08-25 加固）：交互状态按 session_id 维度存取，
     * 杜绝多客户端并发串台。active_session 供回调在引擎同步调用中读取。 */
    const char *sid = (session_id && *session_id) ? session_id : "default";
    AIRY_STRNCPY_TERM(svc->active_session, sid, sizeof(svc->active_session));
    think_gccp_expire_old(svc);
    think_gccp_session_t *sess = think_gccp_get_or_create(svc, sid);

    /* GCCP 两段式交互第二段：客户端携带答案重发——暂存到当前会话，引擎
     * Phase 0 的交互回调（think_gccp_interact_cb）会取走它完成目标确认。
     * 单次有效，无论引擎是否消费，process 结束统一清理，避免泄漏到下一轮。 */
    if (gccp_answers && *gccp_answers && sess) {
        AIRY_FREE(sess->answers);
        sess->answers = AIRY_STRDUP(gccp_answers);
        sess->updated_ms = think_gccp_now_ms();
    }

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

        /* 清理本轮暂存的交互答案（真实失败路径，防泄漏到下一轮） */
        think_ans_drop(sess);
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
        /* 清理本轮暂存的交互答案（未消费场景：need_interaction=0） */
        think_ans_drop(sess);
        airy_mtx_unlock(&svc->lock);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    cJSON *plan_json = think_plan_to_json(plan);
    if (plan_json)
        cJSON_AddItemToObject(root, "plan", plan_json);

    cJSON_AddItemToObject(root, "feedback", think_ev_json(svc));
    think_res_meta(root, svc);

    think_sync_engine_stats(svc);
    cJSON *st = cJSON_CreateObject();
    cJSON_AddNumberToObject(st, "dual_invocations", svc->dual_invocations);
    cJSON_AddNumberToObject(st, "dual_corrections", svc->dual_corrections);
    cJSON_AddNumberToObject(st, "node_count", (double)plan->task_plan_node_count);
    cJSON_AddItemToObject(root, "stats", st);

    out_result->json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    airy_task_plan_free(plan);
    /* 清理本轮暂存的交互答案（第二段回调已消费则指针已置 NULL） */
    think_ans_drop(sess);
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

/* Read the real dual-thinking stats from the engine (engine-internal
 * dual_think_corrections update points: Phase 1 S1 pre-validation failure /
 * TC3 corrections / GRAD rejections) and backfill the svc stats. */
static void think_sync_engine_stats(think_service_t *svc)
{
    if (!svc || !svc->engine)
        return;
    char *stats = NULL;
    if (airy_cognition_stats(svc->engine, &stats, NULL) != AIRY_SUCCESS || !stats)
        return;
    cJSON *root = cJSON_Parse(stats);
    AIRY_FREE(stats);
    if (!root)
        return;
    cJSON *corr = cJSON_GetObjectItem(root, "dual_think_corrections");
    if (cJSON_IsNumber(corr))
        svc->dual_corrections = (uint32_t)corr->valuedouble;
    cJSON_Delete(root);
}

char *think_service_stats_json(think_service_t *svc)
{
    if (!svc || !svc->engine)
        return NULL;
    char *health = NULL;
    airy_err_t h = airy_cognition_health_check(svc->engine, &health);
    if (h != AIRY_SUCCESS || !health)
        return NULL;

    cJSON *root = cJSON_Parse(health);
    AIRY_FREE(health);
    if (!root)
        return NULL;
    airy_mtx_lock(&svc->lock);
    think_sync_engine_stats(svc);
    cJSON_AddNumberToObject(root, "dual_invocations", svc->dual_invocations);
    cJSON_AddNumberToObject(root, "dual_corrections", svc->dual_corrections);
    cJSON_AddBoolToObject(root, "llm_adapter_connected",
                          llm_svc_adapter_is_connected(svc->llm_adapter));
    airy_mtx_unlock(&svc->lock);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

int think_service_ready(const think_service_t *svc)
{
    return (svc && svc->engine && svc->llm_adapter) ? 1 : 0;
}

struct llm_svc_adapter_s *think_service_llm_adapter(think_service_t *svc)
{
    return svc ? svc->llm_adapter : NULL;
}
