// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_exec_spec.c
 * @brief agent.run 执行编排域：依赖 daemon 的会话辅助与 agent_file 角色解析。
 *
 * 承接 think_d / mem_d / hall 三个依赖域的薄适配（RPC 调用、事件落盘、
 * 双思考与轮次持久化），以及受控根内的 agent_file 路径校验、YAML role
 * 键解析与角色 spec 对象构造；会话开启与终态收尾仍在 agent_run_exec.c。
 * 依赖域均按 best-effort 降级：不可达只记告警，不阻塞主对话。
 */

#include "agent_run_exec_internal.h"

#include "agent_turn_rec.h"

#include "airy_memory.h"
#include "airy_run_stream.h"
#include "daemon_rpc_client.h"
#include "err_class.h"
#include "error.h"
#include "hall_event.h"
#include "platform.h"
#include "safe_utf8.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 依赖 daemon 的会话域辅助（本文件独占） ---- */

/* 依赖域统一出口：params 只读（生命周期归调用方），成功返回已解包响应体。 */
static char *run_rpc(const char *sock_name, const char *method, const cJSON *params,
                     int timeout_ms)
{
    if (!params)
        return NULL;
    char *params_str = cJSON_PrintUnformatted(params);
    if (!params_str)
        return NULL;

    char sock[AGENT_RUN_SOCK_BUF];
    snprintf(sock, sizeof(sock), "%s", airy_runtime_dir_socket(sock_name));
    char *resp = NULL;
    int rc = daemon_rpc_call(sock, method, params_str, &resp, timeout_ms);
    AIRY_FREE(params_str);
    if (rc != AIRY_SUCCESS || !resp) {
        AIRY_FREE(resp);
        return NULL;
    }
    return resp;
}

int agent_evt_ok(const char *line)
{
    if (!line)
        return 0;
    if (!utf8_validate(line, strlen(line)))
        return 0;
    cJSON *probe = cJSON_Parse(line);
    if (!probe)
        return 0;
    cJSON_Delete(probe);
    return 1;
}

/* 记录一条 hall 事件（决策链写侧，best effort：写失败不阻塞主流程）。
 * 落盘前校验 JSON 合法性与 UTF-8：链事件是后续复盘与回放的输入，写入
 * 一条坏行会让整段链路（NDJSON）解析失败，故宁可丢弃并告警。 */
void ag_ev_rec(const char *session_id, const char *category, cJSON *content)
{
    if (!session_id || !session_id[0] || !content)
        return;
    char *content_str = cJSON_PrintUnformatted(content);
    if (!content_str)
        return;
    if (agent_evt_ok(content_str)) {
        (void)hall_evt_write(session_id, category, NULL, content_str);
    } else {
        SVC_LOG_WARN("agent.run: dropping malformed %s event (session=%s, %zu bytes)", category,
                     session_id, strlen(content_str));
    }
    AIRY_FREE(content_str);
}

/* GCCP 双思考：think_d.process（降级容忍：不可达时返回非零，调用方回退直接
 * LLM 工具循环，对话可用性不受影响）。gccp_confirmed 非零表示目标已经带外
 * 确认（task 执行轮），think_d 据此跳过交互挂起直接产出计划。 */
int agent_think(const char *session_id, const char *prompt,
                const char *gccp_answers, int gccp_confirmed, cJSON **out_think)
{
    *out_think = NULL;
    if (!prompt || !prompt[0])
        return -1;

    cJSON *params = cJSON_CreateObject();
    if (!params)
        return -1;
    cJSON_AddStringToObject(params, "prompt", prompt);
    if (session_id && session_id[0])
        cJSON_AddStringToObject(params, "session_id", session_id);
    if (gccp_answers && gccp_answers[0])
        cJSON_AddStringToObject(params, "gccp_answers", gccp_answers);
    if (gccp_confirmed)
        cJSON_AddBoolToObject(params, "gccp_confirmed", 1);

    char *resp = run_rpc("think.sock", "process", params, AGENT_RUN_THINK_TIMEOUT_MS);
    cJSON_Delete(params);
    if (!resp) {
        SVC_LOG_WARN("agent.run: think.process unreachable, degrading to direct LLM");
        return -1;
    }
    /* daemon_rpc_call 已提取 result 字段；think.process 的 result 是
     * 双思考结果的 JSON 字符串（与旧 gateway 解析一致），需再析一层
     * 才是双思考对象；对象形状回包直接消费。 */
    cJSON *think = cJSON_Parse(resp);
    AIRY_FREE(resp);
    if (cJSON_IsString(think)) {
        cJSON *inner = cJSON_Parse(think->valuestring);
        cJSON_Delete(think);
        think = inner;
    }
    if (!think || !cJSON_IsObject(think)) {
        if (think)
            cJSON_Delete(think);
        return -1;
    }
    *out_think = think;
    return 0;
}

/* C-19/R-6b：查询模型槽位是否处于降级态（槽位缺失时 llm_d 回落默认模型）。
 * llm_d 不可达时按「未降级」处理，避免把依赖不可用误判为槽位降级。 */
bool slots_degraded(void)
{
    cJSON *params = cJSON_CreateObject();
    if (!params)
        return false;
    char *resp = run_rpc("llm.sock", "slots_get", params, 1000);
    cJSON_Delete(params);
    if (!resp)
        return false;
    cJSON *root = cJSON_Parse(resp);
    AIRY_FREE(resp);
    bool degraded = root && cJSON_IsTrue(cJSON_GetObjectItem(root, "degraded"));
    cJSON_Delete(root);
    return degraded;
}

/* 会话持久化：成功后把本轮问答写入 mem_d（best effort），记录树由本函数释放；
 * 写失败只降级为日志，不回滚已完成的一轮。 */
void agent_persist(const char *session_id, const char *source, const char *user_prompt,
                   const char *assistant_text, bool incomplete)
{
    cJSON *turn = agent_turn_rec(session_id, user_prompt, assistant_text, incomplete);
    int n = turn ? cJSON_GetArraySize(turn) : 0;

    /* 客户端来源（cli/tui）写入 metadata.source：CLI 恢复会话按 source
     * 过滤本端记录，缺失来源会导致统一入口后的对话无法 --continue。 */
    if (turn && source && source[0]) {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, turn) {
            cJSON *md = cJSON_GetObjectItem(it, "metadata");
            if (cJSON_IsObject(md))
                cJSON_AddStringToObject(md, "source", source);
        }
    }
    for (int i = 0; i < n; i++) {
        char *resp = run_rpc("mem.sock", "write", cJSON_GetArrayItem(turn, i),
                             AGENT_RUN_TOOL_TIMEOUT_MS);
        if (!resp)
            SVC_LOG_WARN("agent.run: mem.write failed (session=%s, record=%d)",
                         session_id ? session_id : "?", i);
        else
            AIRY_FREE(resp);
    }
    cJSON_Delete(turn);
}

/* 顶层 "role:" 键解析（简单 YAML；复杂 YAML 应使用 JSON）。 */
static const char *yaml_role_value(const char *buf)
{
    const char *p = buf;
    while ((p = strstr(p, "role")) != NULL) {
        const char *q = p + 4;
        while (*q == ' ' || *q == '\t')
            q++;
        if (*q == ':')
            return q + 1;
        p = p + 4;
    }
    return NULL;
}

/* agent_file 必须落在受控根内：输入是远端可控字符串，绝对路径原样
 * fopen 等于把守护的读权限借给调用方（/etc/shadow 等）。根取
 * AIRY_AGENT_FILE_ROOT，缺省 AIRY_HOME；POSIX 先 realpath 消解 ".." 与
 * 符号链接；Windows 的 _fullpath 只做词法规范化（补全相对段、折叠
 * ".."），不解析符号链接/junction——根内指向根外的链接在 Windows 侧
 * 不在本约束覆盖范围（需要本地写权限才能放置，超出远端威胁模型）。
 * 随后按前缀判定，根后必须紧跟分隔符或结束（防
 * /home/airyevil 冒充 /home/airy）。 */
static int agent_path_in(const char *path)
{
    const char *root_env = getenv("AIRY_AGENT_FILE_ROOT");
    if (!root_env || !root_env[0])
        root_env = getenv("AIRY_HOME");
    if (!root_env || !root_env[0] || !path || !path[0])
        return 0;
    char root[AIRY_PATH_MAX];
    char real[AIRY_PATH_MAX];
#ifdef _WIN32
    if (!_fullpath(root, root_env, sizeof(root)) ||
        !_fullpath(real, path, sizeof(real)))
        return 0;
#else
    if (!realpath(root_env, root) || !realpath(path, real))
        return 0;
#endif
    size_t rl = strlen(root);
    if (rl == 0 || strncmp(real, root, rl) != 0)
        return 0;
    return real[rl] == '\0' || real[rl] == '/' || real[rl] == '\\';
}

/* agent_file 定位（D-11）：绝对路径按原样使用；含 '/' 的相对路径以
 * AIRY_HOME 为基准（守护进程 cwd 与客户端不同，按 cwd 解析会跨进程
 * 静默失效）；裸 agent id 解析为 $AIRY_HOME/agents/<id>.json。
 * 返回 0 可用，-2 越出受控根，-1 其他不可解析。 */
int agent_path_res(const char *in, char *out, size_t cap)
{
    const char *home = getenv("AIRY_HOME");
    int n;

    if (!in || !in[0] || !out || cap == 0)
        return -1;
    if (in[0] == '/'
#ifdef _WIN32
        || (in[0] && in[1] == ':')
#endif
    )
        n = snprintf(out, cap, "%s", in);
    else if (!home || !home[0])
        return -1;
    else if (strchr(in, '/'))
        n = snprintf(out, cap, "%s/%s", home, in);
    else
        n = snprintf(out, cap, "%s/agents/%s.json", home, in);
    if (n <= 0 || (size_t)n >= cap)
        return -1;
    return agent_path_in(out) ? 0 : -2;
}

/* 读取 agent_file 全文；失败返回 NULL（real 回填解析后的绝对路径供诊断）。 */
static char *spec_read_file(const char *path, char *real, size_t cap)
{
    int rc = agent_path_res(path, real, cap);
    if (rc != 0) {
        SVC_LOG_ERROR("agent.run: agent_file %s: %s",
                      rc == -2 ? "outside the allowed root" : "unresolvable",
                      path ? path : "(null)");
        return NULL;
    }
    FILE *f = fopen(real, "rb");
    if (!f) {
        SVC_LOG_ERROR("agent.run: agent_file unreadable: %s (input=%s)", real, path);
        return NULL;
    }
    char *buf = (char *)AIRY_MALLOC(AGENT_RUN_AGENT_FILE_MAX + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, AGENT_RUN_AGENT_FILE_MAX, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

/* 角色区间：从 src 起点裁掉首尾空白与引号，得到 [start,end) 区间。 */
static void spec_role_span(const char *src, size_t *out_start, size_t *out_end)
{
    size_t start = 0;
    while (src[start] == ' ' || src[start] == '\t')
        start++;
    size_t end = start;
    while (src[end] && src[end] != '\n' && src[end] != '\r' && src[end] != ',' &&
           end < AGENT_RUN_AGENT_FILE_MAX && end - start < 127)
        end++;
    while (end > start && (src[end - 1] == ' ' || src[end - 1] == '\t' || src[end - 1] == '"' ||
                           src[end - 1] == '\''))
        end--;
    *out_start = start;
    *out_end = end;
}

/* 角色名提取：role 值或首行，空角色视为不可用。 */
static cJSON *spec_role_obj(const char *buf, const char *real)
{
    const char *src = yaml_role_value(buf);
    if (!src)
        src = buf;
    size_t start = 0;
    size_t end = 0;
    spec_role_span(src, &start, &end);
    if (end <= start) {
        SVC_LOG_ERROR("agent.run: agent_file contains no usable role: %s", real);
        return NULL;
    }

    cJSON *spec = cJSON_CreateObject();
    if (!spec)
        return NULL;
    char role[128];
    size_t rlen = end - start;
    AIRY_MEMCPY(role, src + start, rlen);
    role[rlen] = '\0';
    cJSON_AddStringToObject(spec, "role", role);
    SVC_LOG_INFO("agent.run: agent spec built from agent_file (role=%s, file=%s)", role, real);
    return spec;
}

/* 从 agent_file 路径解析 agent spec（JSON / 简单 YAML / 纯文本首行）。 */
cJSON *agent_spec_from_file(const char *path)
{
    char real[AGENT_RUN_SOCK_BUF];
    char *buf = spec_read_file(path, real, sizeof(real));
    if (!buf)
        return NULL;

    cJSON *parsed = cJSON_Parse(buf);
    if (parsed && cJSON_IsObject(parsed)) {
        AIRY_FREE(buf);
        return parsed;
    }
    if (parsed)
        cJSON_Delete(parsed);

    cJSON *spec = spec_role_obj(buf, real);
    AIRY_FREE(buf);
    return spec;
}
