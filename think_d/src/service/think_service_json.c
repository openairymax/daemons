// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file think_service_json.c
 * @brief Dual-think system service — 配置自证、槽位热重载与结果序列化域。
 *
 * 2026-12-16 自 think_service.c 拆分：model.yaml 启动快照与配置生效自证、
 * 三角色槽位热重载、计划/事件/元数据 JSON 序列化与统计读取。
 */
#include "think_service_int.h"

#include "config_attest.h"
#include "review/review_svc.h"
#include "svc_model_defaults.h"

#include <stdlib.h>

/* 0.1.19 §3.5 缺陷5：对启动时消费的 model.yaml think 段照快照。
 * 路径与 cfg_load() 同源（$AIRY_CONFIG_DIR/model.yaml），缺席者
 * valid=0 静默停用。 */
void think_mw_snap(think_service_t *svc)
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

int think_attest(const think_service_t *svc, const think_service_config_t *config)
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

cJSON *think_plan_json(const airy_task_plan_t *plan)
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
cJSON *think_ev_json(const think_service_t *svc)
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

/* C-19：结果元数据——本轮回显实际生效的三 model_id，GRAD 未真正运行时
 * 显式标 grad_degraded（引擎 grad_no_llm / 槽位缺省均视为降级）。 */
void think_res_meta(cJSON *root, const think_service_t *svc)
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
void think_slot_load(think_service_t *svc)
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
    review_svc_set_models(svc->think2_slow_model, svc->think1_fast_model);
    (void)svc_mw_rebase(&svc->mw, NULL);
    SVC_LOG_INFO("C-19: think_d slots reloaded t2=%s t1f=%s t1p=%s",
                 next.t2[0] ? next.t2 : "(default)", next.t1f[0] ? next.t1f : "(default)",
                 next.t1p[0] ? next.t1p : "(default)");
}

/* Read the real dual-thinking stats from the engine (engine-internal
 * dual_think_corrections update points: Phase 1 S1 pre-validation failure /
 * TC3 corrections / GRAD rejections) and backfill the svc stats. */
void think_stat_sync(think_service_t *svc)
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
    think_stat_sync(svc);
    cJSON_AddNumberToObject(root, "dual_invocations", svc->dual_invocations);
    cJSON_AddNumberToObject(root, "dual_corrections", svc->dual_corrections);
    cJSON_AddBoolToObject(root, "llm_adapter_connected",
                          llm_svc_adapter_is_connected(svc->llm_adapter));
    airy_mtx_unlock(&svc->lock);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}
