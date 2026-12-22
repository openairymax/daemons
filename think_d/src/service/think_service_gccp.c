// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file think_service_gccp.c
 * @brief Dual-think system service — GCCP 会话与事件环域。
 *
 * 2026-12-16 自 think_service.c 拆分：GCCP 交互会话表管理、引擎反馈
 * 回调、两段式交互回调、本轮事件环与失败归因快照。
 */
#include "think_service_int.h"

#include <stdlib.h>

/* ── GCCP 会话表管理（2026-08-25 加固，调用方须已持有 svc->lock）────── */

uint64_t think_now_ms(void)
{
    return airy_time_ms();
}

static void think_sess_free(think_gccp_session_t *s)
{
    if (!s)
        return;
    AIRY_FREE(s->questions);
    s->questions = NULL;
    AIRY_FREE(s->answers);
    s->answers = NULL;
    AIRY_FREE(s->answers_acc);
    s->answers_acc = NULL;
    s->session_id[0] = '\0';
    s->updated_ms = 0;
}

/* 释放本轮暂存交互答案（幂等；防泄漏到下一轮）。累计答案保留给追问轮，
 * 终态由 think_ans_clear 一并清理。 */
void think_ans_drop(think_gccp_session_t *s)
{
    if (!s)
        return;
    AIRY_FREE(s->answers);
    s->answers = NULL;
}

/* 清理本次交互全部答案（成功/真实失败终态；新交互从零累计）。 */
void think_ans_clear(think_gccp_session_t *s)
{
    if (!s)
        return;
    AIRY_FREE(s->answers);
    s->answers = NULL;
    AIRY_FREE(s->answers_acc);
    s->answers_acc = NULL;
}

/* 合并本轮答案到累计对象：追问轮客户端只回传新问题答案，历史维度必须
 * 保留；空对象 "{}" 视为用户放弃本轮，清空累计并原样存 "{}"。 */
void think_ans_store(think_gccp_session_t *s, const char *incoming)
{
    if (!s || !incoming)
        return;
    cJSON *add = cJSON_Parse(incoming);
    if (!add || !cJSON_IsObject(add)) {
        cJSON_Delete(add);
        AIRY_FREE(s->answers);
        s->answers = AIRY_STRDUP(incoming);
        s->updated_ms = think_now_ms();
        return;
    }
    if (cJSON_GetArraySize(add) == 0) {
        cJSON_Delete(add);
        AIRY_FREE(s->answers_acc);
        s->answers_acc = NULL;
        AIRY_FREE(s->answers);
        s->answers = AIRY_STRDUP("{}");
        s->updated_ms = think_now_ms();
        return;
    }
    cJSON *acc = s->answers_acc ? cJSON_Parse(s->answers_acc) : NULL;
    if (!acc || !cJSON_IsObject(acc)) {
        cJSON_Delete(acc);
        acc = cJSON_CreateObject();
    }
    if (!acc) {
        cJSON_Delete(add);
        return;
    }
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, add)
    {
        if (!it->string)
            continue;
        cJSON *dup = cJSON_Duplicate(it, 1);
        if (!dup)
            continue;
        cJSON_DeleteItemFromObject(acc, it->string);
        cJSON_AddItemToObject(acc, it->string, dup);
    }
    cJSON_Delete(add);
    char *merged = cJSON_PrintUnformatted(acc);
    cJSON_Delete(acc);
    if (!merged)
        return;
    AIRY_FREE(s->answers_acc);
    s->answers_acc = AIRY_STRDUP(merged);
    AIRY_FREE(s->answers);
    s->answers = merged;
    s->updated_ms = think_now_ms();
}

/* 过期会话清理（TTL 节流：每 60s 至多全表扫描一次）。 */
void think_gc_expire(think_service_t *svc)
{
    uint64_t now = think_now_ms();
    if (now - svc->gccp_last_expire_ms < 60000u)
        return;
    svc->gccp_last_expire_ms = now;
    for (uint32_t i = 0; i < THINK_GCCP_MAX_SESSIONS; i++) {
        think_gccp_session_t *s = &svc->gccp_sessions[i];
        if (s->session_id[0] && (s->questions || s->answers || s->answers_acc) &&
            now - s->updated_ms > THINK_GCCP_TTL_MS)
            think_sess_free(s);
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
think_gccp_session_t *think_sess_get(think_service_t *svc,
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
    think_sess_free(free_slot); /* 驱逐旧会话（若为 LRU 槽） */
    AIRY_STRNCPY_TERM(free_slot->session_id, session_id, sizeof(free_slot->session_id));
    free_slot->updated_ms = think_now_ms();
    return free_slot;
}

void think_gc_purge(think_service_t *svc)
{
    for (uint32_t i = 0; i < THINK_GCCP_MAX_SESSIONS; i++)
        think_sess_free(&svc->gccp_sessions[i]);
}

void think_fb_cb(int level, const char *module, const char *event, const char *data,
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

/* 从 probe 的 prefill 合成答案 JSON（契约键 endpoint/start/bottleneck/
 * audience/verify，见 gccp.h）。策略层 confirm 把答案 JSON 嵌入确认提示，
 * 缺失维度由 LLM/启发式推断；全缺时返回 NULL（等同无答案确认）。 */
static char *prefill_answers(const airy_gccp_goal_t *prefill)
{
    static const char *const keys[] = {"endpoint", "start", "bottleneck", "audience", "verify",
                                       NULL};
    const char *vals[5];
    cJSON *obj;
    int n = 0;

    if (!prefill)
        return NULL;
    vals[0] = prefill->goal_endpoint;
    vals[1] = prefill->goal_start;
    vals[2] = prefill->goal_bottleneck;
    vals[3] = prefill->goal_audience;
    vals[4] = prefill->goal_verify;
    obj = cJSON_CreateObject();
    if (!obj)
        return NULL;
    for (size_t i = 0; i < 5; i++) {
        if (vals[i] && vals[i][0]) {
            cJSON_AddStringToObject(obj, keys[i], vals[i]);
            n++;
        }
    }
    if (!n) {
        cJSON_Delete(obj);
        return NULL;
    }
    char *out = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return out;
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
char *think_probe_cb(const airy_gccp_probe_t *probe, void *user_data)
{
    think_service_t *svc = (think_service_t *)user_data;
    if (!svc || !probe)
        return NULL;

    think_gccp_session_t *sess = think_sess_get(svc, svc->active_session);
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
        sess->updated_ms = think_now_ms();
        SVC_LOG_INFO("ThinkDual: GCCP answers consumed (pass 2, session=%s), resuming",
                     sess->session_id);
        return answers; /* OWNER -> airy_gccp_confirm 释放 */
    }

    /* 预确认轮（L-8, 0.1.21）：客户端已带外确认目标（think.process 入参
     * gccp_confirmed，如 TUI/CLI 在 GRAD 确认后提交的执行轮）。再挂起只会
     * 让执行轮零工具调用停在 paused——直接以本轮 prefill 合成答案交给
     * confirm，不捕获问题集，避免污染下一轮第一段语义。 */
    if (svc->active_confirmed) {
        char *synth = prefill_answers(probe->prefill);
        SVC_LOG_INFO("ThinkDual: GCCP pre-confirmed (session=%s), skipping interaction (%s)",
                     sess->session_id, synth ? "prefill answers" : "no prefill");
        return synth; /* OWNER -> airy_gccp_confirm 释放 */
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
            sess->updated_ms = think_now_ms();
            SVC_LOG_INFO("ThinkDual: GCCP questions captured (%zu, session=%s), pending",
                         probe->question_count, sess->session_id);
        }
    }
    return AIRY_STRDUP(AIRY_GCCP_INTERACT_PENDING);
}

/* C-10（0.1.21）：失败归因快照。
 *
 * 引擎把"失败在哪一环、哪个节点"申报在反馈事件里（manual_review_required
 * / grad_no_llm / grad_arbiter_failure_error），daemon 只搬运、不推断，
 * CLI 与事件因此看到同一份证据。必须在 svc->lock 内调用：下一轮 process
 * 起始会清零事件环，解锁后读取可能串到别的请求。 */
void think_fail_attr(const think_service_t *svc, think_fail_attr_t *attr)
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
void think_ev_add(think_service_t *svc, int level, const char *event, const char *data)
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
int think_ev_flag(const think_service_t *svc, const char *event)
{
    for (uint32_t i = 0; i < svc->event_count; ++i) {
        uint32_t idx = (svc->event_head + svc->event_capacity - 1 - i) % svc->event_capacity;
        if (strcmp(svc->events[idx].event, event) == 0)
            return 1;
    }
    return 0;
}
