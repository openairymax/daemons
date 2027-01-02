// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_loop_internal.h
 * @brief Agent run 工具循环内部共享契约（模块私有，不对外导出）。
 *
 * agent_run_loop.c 保留核心循环与单轮推进；策略、执行与并行工具、恢复种子
 * 与轮次边界、工具目录协商、单次工具调用分别拆在 agent_run_loop_policy.c、
 * agent_run_loop_exec.c、agent_run_loop_seed.c、agent_run_loop_catalog.c、
 * agent_run_loop_toolcall.c。六个翻译单元共享一次 run 的上下文与跨域入口；
 * 仅域内文件与白盒测试包含，目录外不得依赖。
 */

#ifndef AIRY_RT_DAEMON_AGENT_RUN_LOOP_INTERNAL_H
#define AIRY_RT_DAEMON_AGENT_RUN_LOOP_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cjson/cJSON.h>

#include "airy_tool_schema.h"
#include "daemon_rpc_client.h"
#include "agent_run_alt.h"
#include "agent_run_internal.h"
#include "agent_run_loop.h"
#include "agent_run_loop_policy.h"
#include "agent_run_sub.h"
#include "agent_sub_policy.h"
#include "agent_turn_ckpt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGENT_RUN_SOCK_BUF AIRY_PATH_MAX

/* N-9：审批预检的 RPC 上限。干跑是纯静态判定不阻塞，正常一次往返即回；
 * 上限只兜底守护卡死，远小于工具预算。 */
#define AGENT_RUN_PROBE_TIMEOUT_MS 5000u

/* N-9 审批事件面：sink/seq/run_id/sess 四元组窄封装，执行器据此发
 * control_request 帧。NULL 等价「不预检、不发帧」：纯执行路径与单测
 * 不经过 UI，行为与旧版一致。 */
typedef struct {
    const agent_run_event_sink_t *sink;
    uint64_t *seq;
    const char *run_id;
    const char *sess;
} run_appr_ui_t;

/* C-25：主工具失败后的等价换路。换路是同一次调用的处置而非独立重试预算：
 * 执行时长并入同一次 tool_ms，连败/熔断仍按一次失败记账；每步至多换一次，
 * 替代工具失败后不再连锁换路（避免把一次失败放大成一次搜索）。策略拒绝类
 * 错误码由调用方过滤，替代工具必须在当前目录内才执行。 */
typedef int (*run_exec_fn)(const char *name, const char *args, char **out, int *code,
                           bool allow_dangerous, airy_cancel_token_t *tok, const char *agent_id,
                           const char *audit_id, const run_appr_ui_t *ui);

typedef struct loop_ctx_s {
    const agent_run_loop_args_t *args;
    agent_run_loop_result_t *out;
    cJSON *messages;
    cJSON *trace;
    agent_ledger_t lg;
    char llm_sock[AGENT_RUN_SOCK_BUF];
    const char *sess;
    const char *run_id;
    const char *ckpt_key; /* 显式检查点键（子 run 隔离）；NULL 回落 run_id/sess */
    uint64_t seq;
    char *text;
    char *reason;
    int streak;
    int fused;
    char fuse[256];
    uint64_t fail_sig; /* 上一次失败调用的签名（同调用换路判定） */
    int fail_repeat;   /* 同一签名的连败次数 */
    int denied;        /* D-10：本轮出现过审批/策略拒绝（失败归因用） */
    /* C-16 工具目录协商：catalog 是本轮下发给模型的条目（live 快照或
     * 静态 bootstrap），cat_denied 是本轮不可用/会话内已证不可用的工具及
     * 原因（跨轮累积，撤销后不再回到可见集）。cat_hash 记录已发射目录的
     * 指纹，目录不变则不重复推送 catalog 事件。 */
    cJSON *catalog;
    cJSON *cat_denied;
    const char *cat_src;
    uint64_t cat_hash;
    int user_cancel; /* R11：在途工具调用被用户取消，本轮立即收口 */
    int more;        /* 到点暂停时模型仍在推进（可续跑） */
    int cancelled;   /* 本轮被用户/上层取消 */
    int hit_tokens;  /* 停止原因是 token 预算越限（N-7 第二安全阀） */
    int hit_seconds; /* 停止原因是墙钟预算耗尽 */
    int resume_used; /* 续跑令牌携带的已用轮次（预算累计基线） */
    uint64_t resume_tokens; /* 续跑令牌携带的已用 token */
} loop_ctx_t;

static inline uint64_t run_sub_cap(const loop_ctx_t *r)
{
    uint64_t cap = tokens_resolve(r->args->token_budget);
    if (!cap)
        return 0;
    if (!r->out || r->out->tokens >= cap)
        return 1;
    return cap - r->out->tokens;
}

/* 单次工具调用的中间态：让「解析 / 拒绝 / 执行 / 记账 / 落盘」各自成函数，
 * 避免单函数承担全部分支（R18 复杂度压降）。 */
typedef struct {
    const char *tname;
    const char *targs;
    const char *tid;
    uint64_t sig;
    int blocked;
    int erc;
    char *res;
    cJSON *fbev;
    char note[256];
    const char *why; /* 换路原因：指向 note 或 NULL */
} run_tc_t;

/* P1-7：同一轮的多个委派必须真并行。旧实现逐条同步跑子循环，N 个独立
 * 子目标就是 N 倍墙钟；这里把本轮的委派一次性派给工作线程，再按调用顺序
 * 统一记账。只在「整轮都是委派工具」时启用：混入普通工具时普通工具与
 * 事件通道都不是为并发写的（tool_d 目录/审计在父线程内联维护），串行
 * 语义不能被打乱。
 *
 * 事件：各工作线程共用父 run 的序号与 socket，会互相踩踏。批次级互斥量
 * 挂在父 sink 上，agent_run_emit_event 在「取序号 + 写帧」期间持锁，帧不
 * 交错且序号单调；工作线程从父链深度起算，深度上限不被并行放大。 */
#define RUN_PAR_MIN 2

typedef struct {
    run_tc_t tc;
    agent_sub_req_t q;
    agent_sub_out_t o;
    airy_thread_func_t fn; /* 工作体：生产路径固定 run_par_main，测试可替换 */
    int depth_base;
    int rc;
    int accounted;
    uint64_t ms;
    int ran; /* 1 = 由工作线程执行（需 join）；0 = 主线程内联执行或未派发 */
} run_par_job_t;

/* exec */
void run_appr_probe(const char *sock, const char *name, const char *args_json, bool allow_dangerous, const char *agent_id, const run_appr_ui_t *ui, char *rid, size_t rid_cap, uint64_t *out_wait_ms);
int run_tool_exec(const char *name, const char *args_json, char **out_text, int *out_code, bool allow_dangerous, airy_cancel_token_t *tok, const char *agent_id, const char *audit_id, const run_appr_ui_t *ui);
int fail_streak_inc(int *streak, int tool_rc);
uint64_t run_call_sig(const char *name, const char *args);
int run_repeat_bump(uint64_t *last, int *repeat, uint64_t sig, int tool_rc);
int repeat_blocked(uint64_t last, int repeat, uint64_t sig);
void run_par_run_all(run_par_job_t *jobs, airy_thread_t *th, int n);
void run_par_book(loop_ctx_t *r, run_par_job_t *j);
int run_all_sub(cJSON *calls, int n);
int tool_parallel(loop_ctx_t *r, cJSON *calls, int n);
/* seed */
cJSON *resume_parse(const char *tok);
int resume_usage(const char *tok, int *used, uint64_t *tokens);
char *run_seed_render(const cJSON *p);
int run_seed(loop_ctx_t *r);
void run_fit(char *buf, size_t cap, const char *src);
char *run_resume_emit(const loop_ctx_t *r);
/* catalog */
int run_cat_has(const cJSON *tools, const char *name);
const char *cat_block(const cJSON *denied, const char *name);
void run_cat_revoke(loop_ctx_t *r, const char *name, int code);
void catalog_load(loop_ctx_t *r);
/* toolcall */
int run_alt_try(loop_ctx_t *r, run_alt_t *alt, run_exec_fn exec, char **out, cJSON **fbev);
void run_tc_head(loop_ctx_t *r, run_tc_t *c, cJSON *tc);
void run_tc_miss(loop_ctx_t *r, run_tc_t *c);
void run_tc_block(loop_ctx_t *r, run_tc_t *c);
void run_tc_cancel(loop_ctx_t *r, run_tc_t *c);
void run_tc_acct(loop_ctx_t *r, run_tc_t *c);
void run_tc_rec(loop_ctx_t *r, run_tc_t *c);
const char *run_ckpt_key(const loop_ctx_t *r);
int run_tool_one(loop_ctx_t *r, cJSON *tc);
/* loop */
uint64_t *run_seqp(loop_ctx_t *r);
void run_ev_send(loop_ctx_t *r, const char *type, cJSON *ev);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_AGENT_RUN_LOOP_INTERNAL_H */
