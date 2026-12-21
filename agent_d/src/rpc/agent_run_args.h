// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_args.h
 * @brief agent.run / task.submit 的入参面。
 *
 * 线协议到引擎入参的翻译（goal 三形态、预算、模式声明、判据、GCCP 材料）
 * 只依赖 cJSON 与错误帧宏，不碰引擎、不碰 socket 写路径。与请求处理面
 * 分开后，线协议演进不再推动处理面所在的文件变长。
 */

#ifndef AIRY_RT_DAEMON_AGENT_D_RPC_AGENT_RUN_ARGS_H
#define AIRY_RT_DAEMON_AGENT_D_RPC_AGENT_RUN_ARGS_H

#include "daemon_platform_ext.h"

#include <cjson/cJSON.h>

#include <stdbool.h>

/* agent.run / agent.run_stream 公共入参：JSON params -> 引擎七参。 */
typedef struct {
    const char *prompt;
    const char *model;
    cJSON *history;    /* 借用 messages 数组节点（可 NULL） */
    const char *gccp_answers;
    cJSON *agent_spec; /* 借用 params.agent 节点（可 NULL） */
    const char *agent_file;
    const char *session_id;
    int rounds;               /* params.rounds（缺省 0，交由引擎按策略解析） */
    const char *resume_token; /* params.resume_token（可 NULL） */
} run_args_t;

/* task 入参：goal 与 agent.run 的 prompt 同义，另带模式声明与 GCCP 材料。 */
typedef struct {
    const char *goal;
    const char *model;
    cJSON *history;            /* 借用 messages 数组节点（可 NULL） */
    cJSON *agent_spec;         /* 借用 params.agent 节点（可 NULL） */
    const char *agent_file;    /* params.agent_file（可 NULL） */
    const char *gccp_answers;  /* 借用字符串，或指向 gccp_owned */
    char *gccp_owned;          /* 对象答案序列化后的临时串（自持有） */
    const char *session_id;
    const char *resume_token;
    const char *declared_mode; /* "chat"/"task"/"auto"/NULL */
    const char *success_criteria;
    char *criteria_owned;      /* success_criteria 为数组时的序列化副本（自持有） */
    bool mode_declared;        /* 客户端显式声明 chat/task（非 auto） */
    const char *client;
    int rounds;
    long tokens;              /* budget.tokens（0 = 取策略/机制缺省） */
    long seconds;             /* budget.seconds（0 = 不设时间预算） */
    bool gccp_confirmed;
    bool allow_dangerous; /* 高危工具放行声明（透传到 tool_d 审批门） */
} task_args_t;

/* 取对象字符串字段；非字符串或空串视同缺省，返回 NULL。 */
const char *json_str(cJSON *o, const char *key);

/* 解析公共入参；缺参时下发 JSON-RPC 错误并返回 -1。 */
int parse_run_args(cJSON *params, int id, airy_sock_t fd, run_args_t *out);

/* 解析 task 入参；缺参时下发 JSON-RPC 错误并返回 -1。 */
int parse_task_args(cJSON *params, int id, airy_sock_t fd, task_args_t *out);

#endif /* AIRY_RT_DAEMON_AGENT_D_RPC_AGENT_RUN_ARGS_H */
