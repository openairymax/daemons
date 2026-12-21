// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_args.c
 * @brief agent.run / task.submit 的线协议解析实现。
 *
 * 只做「JSON -> 入参」的翻译：拒绝非法请求时直接下发 JSON-RPC 错误帧并
 * 返回 -1，成功时把借用的 cJSON 节点与自持有的序列化串一并交给调用方
 * （所有权约定见 agent_run_args.h）。
 */

#include "agent_run_args.h"

#include "airy_memory.h"
#include "jsonrpc_helpers.h"
#include "run/agent_task_contract.h"

#include <string.h>

/* 取对象字符串字段；非字符串或空串视同缺省，返回 NULL。 */
const char *json_str(cJSON *o, const char *key)
{
    cJSON *v = cJSON_GetObjectItem(o, key);
    return (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) ? v->valuestring : NULL;
}

/* 解析公共入参；缺参时下发 JSON-RPC 错误并返回 -1。 */
int parse_run_args(cJSON *params, int id, airy_sock_t fd, run_args_t *out)
{
    if (!params) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, "Missing params", id);
        return -1;
    }

    cJSON *p = cJSON_GetObjectItem(params, "prompt");
    const char *prompt = cJSON_IsString(p) ? p->valuestring : NULL;
    const char *resume = json_str(params, "resume_token");
    cJSON *messages = cJSON_GetObjectItem(params, "messages");
    cJSON *m0 = (cJSON_IsArray(messages) && cJSON_GetArraySize(messages) > 0) ?
                    cJSON_GetArrayItem(messages, 0) :
                    NULL;
    if (!prompt && m0)
        prompt = json_str(m0, "content");
    /* 续跑请求可以只带令牌：原始诉求与已完成步骤都在令牌里，客户端无需
     * 重发 messages（C-14 的「不得整轮重放」）。 */
    if ((!prompt || !*prompt) && !resume) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS,
                           "Invalid params: missing prompt or resume_token", id);
        return -1;
    }

    cJSON *rounds = cJSON_GetObjectItem(params, "rounds");
    out->prompt = prompt;
    out->model = json_str(params, "model");
    out->history = (cJSON_IsArray(messages) && cJSON_GetArraySize(messages) > 0) ? messages : NULL;
    out->gccp_answers = json_str(params, "gccp_answers");
    out->agent_spec = cJSON_GetObjectItem(params, "agent");
    out->agent_file = json_str(params, "agent_file");
    out->session_id = json_str(params, "session_id");
    out->rounds = cJSON_IsNumber(rounds) ? rounds->valueint : 0;
    out->resume_token = resume;
    return 0;
}

/* goal 三形态（goal / messages[0].content / prompt）+ resume_token 兜底校验。 */
static int parse_goal(cJSON *params, task_args_t *out, int id, airy_sock_t fd)
{
    cJSON *p = cJSON_GetObjectItem(params, "goal");
    const char *goal = cJSON_IsString(p) ? p->valuestring : NULL;
    cJSON *messages = cJSON_GetObjectItem(params, "messages");
    cJSON *m0 = (cJSON_IsArray(messages) && cJSON_GetArraySize(messages) > 0)
                    ? cJSON_GetArrayItem(messages, 0)
                    : NULL;
    if (!goal && m0)
        goal = json_str(m0, "content");
    if (!goal)
        goal = json_str(params, "prompt");
    const char *resume = json_str(params, "resume_token");
    if ((!goal || !*goal) && !resume) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS,
                           "Invalid params: missing goal or resume_token", id);
        return -1;
    }
    out->goal = goal;
    out->resume_token = resume;
    out->history = m0 ? messages : NULL;
    return 0;
}

/* 预算：线协议以 budget{rounds,tokens,seconds} 为主形态，顶层 rounds 保留
 * 兼容旧调用面（N-7：tokens 此前只解析未生效，现在直通引擎作为安全阀）。 */
static void parse_budget(cJSON *params, task_args_t *out)
{
    cJSON *budget = cJSON_GetObjectItem(params, "budget");
    cJSON *rounds = cJSON_GetObjectItem(params, "rounds");
    cJSON *tok = cJSON_IsObject(budget) ? cJSON_GetObjectItem(budget, "tokens") : NULL;
    cJSON *sec = cJSON_IsObject(budget) ? cJSON_GetObjectItem(budget, "seconds") : NULL;
    if (!cJSON_IsNumber(rounds) && cJSON_IsObject(budget))
        rounds = cJSON_GetObjectItem(budget, "rounds");
    out->rounds = cJSON_IsNumber(rounds) ? rounds->valueint : 0;
    /* token 计数可越 int 上界，按 double 取值后收敛到 long。 */
    out->tokens = cJSON_IsNumber(tok) && tok->valuedouble > 0 ? (long)tok->valuedouble : 0;
    out->seconds = cJSON_IsNumber(sec) && sec->valuedouble > 0 ? (long)sec->valuedouble : 0;
}

/* "auto" 与缺省同义：交给服务端规则裁决，客户端不自行推断模式。 */
static const char *parse_mode(cJSON *params, bool *declared)
{
    const char *mode = json_str(params, "mode");
    if (mode && strcmp(mode, AGENT_TASK_MODE_AUTO) == 0)
        mode = NULL;
    *declared = mode != NULL;
    return mode;
}

/* C-17 判据：字符串与原生数组两种线形态都接受；数组序列化后交给引擎。 */
static void parse_criteria(cJSON *params, task_args_t *out)
{
    cJSON *crit = cJSON_GetObjectItem(params, "success_criteria");
    if (cJSON_IsArray(crit)) {
        out->criteria_owned = cJSON_PrintUnformatted(crit);
        out->success_criteria = out->criteria_owned;
        return;
    }
    out->success_criteria = json_str(params, "success_criteria");
}

/* gccp_answers 兼容字符串与对象：对象需序列化后才能作为引擎入参。 */
static void parse_answers(cJSON *params, task_args_t *out)
{
    cJSON *ans = cJSON_GetObjectItem(params, "gccp_answers");
    if (cJSON_IsString(ans) && ans->valuestring && ans->valuestring[0]) {
        out->gccp_answers = ans->valuestring;
        return;
    }
    if (cJSON_IsObject(ans)) {
        out->gccp_owned = cJSON_PrintUnformatted(ans);
        out->gccp_answers = out->gccp_owned;
    }
}

int parse_task_args(cJSON *params, int id, airy_sock_t fd, task_args_t *out)
{
    AIRY_MEMSET(out, 0, sizeof(*out));
    if (!params) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS, "Missing params", id);
        return -1;
    }
    if (parse_goal(params, out, id, fd) != 0)
        return -1;

    cJSON *conf = cJSON_GetObjectItem(params, "gccp_confirmed");
    cJSON *ad = cJSON_GetObjectItem(params, "allow_dangerous");
    out->model = json_str(params, "model");
    out->agent_spec = cJSON_GetObjectItem(params, "agent");
    out->agent_file = json_str(params, "agent_file");
    out->session_id = json_str(params, "session_id");
    out->declared_mode = parse_mode(params, &out->mode_declared);
    parse_criteria(params, out);
    out->client = json_str(params, "client");
    parse_budget(params, out);
    out->gccp_confirmed = cJSON_IsBool(conf) && cJSON_IsTrue(conf);
    out->allow_dangerous = cJSON_IsBool(ad) && cJSON_IsTrue(ad);
    parse_answers(params, out);
    return 0;
}
