/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file agent_run_exec_internal.h
 * @brief agent.run 执行编排域内部共享契约（模块私有，不对外导出）。
 *
 * agent_run_exec.c 保留阶段编排入口，依赖域辅助与 spec 解析、计划与主对话、
 * 决策链与裁决复核、契约字段与终态收尾分别拆在 agent_run_exec_spec.c、
 * agent_run_exec_plan.c、agent_run_exec_chain.c、agent_run_exec_tail.c；
 * 五个翻译单元共享一次 run 的执行上下文与跨域入口，仅域内文件与白盒
 * 测试包含，目录外不得依赖。
 */

#ifndef AIRY_RT_DAEMON_AGENT_RUN_EXEC_INTERNAL_H
#define AIRY_RT_DAEMON_AGENT_RUN_EXEC_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cjson/cJSON.h>

#include "agent_run_internal.h"
#include "agent_run_loop.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGENT_RUN_SOCK_BUF AIRY_PATH_MAX

/* 一次 run 的执行上下文：阶段处理器共享，禁止跨 run 复用。 */
typedef struct {
    const char *prompt;
    const char *model;
    const cJSON *history;
    const char *gccp_answers;
    const cJSON *agent_spec;
    const char *agent_file;
    const char *session_id;
    const agent_run_event_sink_t *sink;
    int rounds;                 /* 请求轮次预算（<=0 由策略缺省） */
    const char *resume_token;   /* 入参续跑令牌（借用，可 NULL） */
    const agent_run_task_meta_t *task; /* task.submit 元数据（借用，可 NULL） */
    char *resume_out;           /* 本轮生成的续跑令牌（自持有，可 NULL） */
    int rounds_used;
    int rounds_limit;
    const char *stop_reason;    /* N-7：静态串，来自工具循环终局分类 */

    char sess[AGENT_RUN_SESSION_ID_LEN];
    agent_run_session_t *active;
    cJSON *spec_owned;
    char mname[128];
    uint64_t run_start_ms;
    uint64_t seq;

    int gccp_round;
    cJSON *think;
    cJSON *trace;
    char *text;
    char *reason;
    uint64_t tokens;
    double cost;
    uint64_t tokens_in;   /* D-11：prompt 分量（provider 实报） */
    uint64_t tokens_out;  /* D-11：completion 分量（provider 实报） */
    char fail_node[128];  /* D-10：熔断工具 id（affected_node） */
    int fail_denied;      /* D-10：失败前出现过审批/策略拒绝 */
    /* 上游失败明细（LLM 传输错误 / 'E' 帧码与文案）：终态错误帧优先采用，
     * 客户端据此区分「不可达 / 鉴权 / 超时 / 模型名错误」。 */
    char fail_msg[256];
    int fail_transport;   /* 上游失败是否为传输层（决定能否说「不可达」） */
    int fail_code;        /* 'E' 帧携带的真实上游码（0 = 未携带） */
    uint64_t think_ms;
    uint64_t llm_ms;
    uint64_t tool_ms;
    int rc;
    bool cancelled;
    /* D-13（E-20）：取消追溯在会话注销前捕获，终态落账与发帧共用。 */
    char cancel_by[64];
    uint64_t cancel_at_ms;
    char run_id[AGENT_RUN_SESSION_ID_LEN];
    /* O-51：monit_d 轨迹句柄与上报主体；trace_id 为空表示未上报。 */
    char trace_id[64];
    char agent_id[64];
    cJSON *verify;        /* C-17：tool_d verifier 逐项证据（可 NULL） */
    char *criteria;       /* C-17：生效判据串（任务自带或计划派生，自持有） */
    char *plan;           /* B3-11：计划快照（随检查点续跑，自持有） */
} run_ctx_t;

/* 会话开启与任务状态域（agent_run_exec.c）。 */
void run_free(run_ctx_t *c);
void run_task_state(run_ctx_t *c, const char *state, const char *reason);

/* 依赖域适配与角色解析（agent_run_exec_spec.c）。 */
void ag_ev_rec(const char *session_id, const char *category, cJSON *content);
int agent_think(const char *session_id, const char *prompt, const char *gccp_answers,
                int gccp_confirmed, cJSON **out_think);
bool slots_degraded(void);
void agent_persist(const char *session_id, const char *source, const char *user_prompt,
                   const char *assistant_text, bool incomplete);
cJSON *agent_spec_from_file(const char *path);
int agent_path_res(const char *in, char *out, size_t cap);

/* 计划与主对话（agent_run_exec_plan.c）。 */
void run_think(run_ctx_t *c);
void run_tools_evt(run_ctx_t *c);
cJSON *run_usage_obj(const run_ctx_t *c);
/* 统一 tokens 契约对象：input/output/total/estimated，缺失时归零并标估计。 */
cJSON *run_tokens_obj(const run_ctx_t *c);

/* 决策链与裁决复核（agent_run_exec_chain.c）。 */
void run_chain(run_ctx_t *c);
void run_crit_prep(run_ctx_t *c, const cJSON *plan);
cJSON *run_fail_obj(const run_ctx_t *c);
const char *run_stop_of(const run_ctx_t *c);
void exec_verdict(run_ctx_t *c);

/* 契约字段与终态收尾（agent_run_exec_tail.c）。 */
int exec_finish(run_ctx_t *c, cJSON **out_result);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_AGENT_RUN_EXEC_INTERNAL_H */
