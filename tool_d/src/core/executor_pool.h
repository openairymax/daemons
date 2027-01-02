/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file executor_pool.h
 * @brief R1-a (0.1.17): tool 执行面专用有界 worker 池。
 *
 * tool.execute 原先同步阻塞在 daemon RPC 共享处理池线程上：慢工具挤占
 * 共享池导致 approve/list/health_check 饿死；多个并发 interactive-approval
 * 等待可占满池使 approve 自身排队（批准死锁）。本池把执行隔离到独立
 * 有界线程集，调用方带预算等待：超时返回 AIRY_ERR_CANCELED 并合成取消
 * 结果，不影响其它在途任务。
 *
 * 终止语义：真正的“到期终止”由执行面的单点 deadline 负责——外部进程
 * 到期即 SIGKILL（executor_budget_ms 同时是空气与池等待的基准）。本池的
 * detach 是兜底：仅当工具在预算内未返回（如内置调用阻塞在不可中断系统
 * 调用中）时才把 job 与池脱钩，由 worker 完成后自清理，真实结果丢弃。
 */

#ifndef TOOL_EXECUTOR_POOL_H
#define TOOL_EXECUTOR_POOL_H

#include "core/executor.h"
#include "tool_service_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct executor_pool executor_pool_t;

/**
 * @brief Create a bounded tool-execution pool bound to an executor.
 * @param exec Executor (BORROW; must outlive the pool)
 * @return Pool handle, NULL on failure
 *
 * Worker count, highest priority first: env AIRY_TOOL_EXEC_WORKERS in [1,8];
 * else the executor's max_workers config; else 2.
 *
 * @ownership exec: BORROW; return: OWNER
 */
executor_pool_t *executor_pool_new(tool_executor_t *exec);

/**
 * @brief Destroy the pool (drains all in-flight jobs before returning).
 * @param pool Pool
 *
 * Queued jobs are resolved as AIRY_ERR_CANCELED; running jobs are awaited.
 * The executor is NOT destroyed here (owned by the service).
 *
 * @ownership pool: TRANSFER
 */
void executor_pool_free(executor_pool_t *pool);

/**
 * @brief Stop accepting new jobs and wait up to grace_ms for in-flight jobs.
 * @return AIRY_OK when drained, AIRY_ERR_SVC_STOPPED on grace timeout
 */
int executor_pool_shutdown(executor_pool_t *pool, int grace_ms);

/**
 * @brief Submit a tool execution and block for the result within a budget.
 * @param pool Pool
 * @param meta Tool metadata (BORROW; deep-copied into the job)
 * @param params_json Parameter JSON (BORROW; copied)
 * @param agent_id Caller agent ID (BORROW; copied, may be NULL)
 * @param out_result Output result (OWNER on return, caller AIRY_FREEs via
 *        tool_result_free)
 * @return 0 on success; AIRY_ERR_BUSY when the queue is full (backpressure
 *         fast-fail); AIRY_ERR_CANCELED when the wait budget expired before
 *         the job finished - the caller gets a synthesized cancel result,
 *         while the job keeps running detached as a last resort and its
 *         eventual real result is discarded; other error codes from
 *         tool_executor_run
 *
 * Wait budget: env AIRY_TOOL_WAIT_BUDGET_MS when set (>0), otherwise
 * executor_budget_ms(meta) + slack (+ the interactive-approval ceiling when
 * interactive approval is enabled). Sharing that function with the executor
 * keeps the process deadline and the wait deadline in lockstep, so a
 * well-behaved tool is terminated at its own budget and the cancel path
 * stays a fallback.
 *
 * @ownership pool: BORROW; meta/params_json/agent_id: BORROW
 */
int executor_pool_run(executor_pool_t *pool, const tool_metadata_t *meta,
                      const char *params_json, const char *agent_id,
                      tool_result_t **out_result);

/* D-9：透传 allow_dangerous 到审批门；旧签名等价于 allow_dangerous=0。
 * N-9：approval_request_id 非空时交互等待以它作 pending 键（调用方预先
 * 亮出的凭据），缺位由 tool_d 自生成；旧签名等价于 NULL。 */
int executor_pool_run_ex(executor_pool_t *pool, const tool_metadata_t *meta,
                         const char *params_json, const char *agent_id, int allow_dangerous,
                         const char *approval_request_id, tool_result_t **out_result);

/* O-1：可取消提交。cancel_token 由调用方持有；取消（或等待预算耗尽）时
 * 执行面会终止可中断的子进程，结果以 AIRY_ERR_CANCELED 落账。 */
struct airy_cancel_token;
int pool_run_cancel(executor_pool_t *pool, const tool_metadata_t *meta,
                             const char *params_json, const char *agent_id, int allow_dangerous,
                             const char *approval_request_id,
                             struct airy_cancel_token *cancel_token, tool_result_t **out_result);

#ifdef __cplusplus
}
#endif

#endif /* TOOL_EXECUTOR_POOL_H */
