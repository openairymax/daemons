// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_dag_internal.h
 * @brief test_dag 拆分后各测试文件共享的声明与宏
 */

#ifndef TEST_DAG_INTERNAL_H
#define TEST_DAG_INTERNAL_H

#include "service/scheduler_service.h"
#include "airy_memory.h"
#include "error.h"
#include "multi_agent_collaboration.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "platform.h"

#define TEST_SLEEP_MS(ms) airy_sleep_ms((ms))

/* ---- 共享全局测试状态（定义于 test_dag.c，各域文件经此访问） ---- */
extern char g_exec_log[64][256];
extern _Atomic size_t g_exec_count;
extern _Atomic size_t g_exec_reserved;
extern const char *g_fail_goal;
extern const char *g_fatal_goal;
extern const char *g_flaky_goal;
extern const char *g_empty_goal;
extern const char *g_slow_goal;
extern _Atomic int g_flaky_left;
extern _Atomic int g_block;
extern _Atomic int g_concurrent_now;
extern _Atomic int g_concurrent_max;
extern _Atomic unsigned g_last_timeout_ms;
extern _Atomic int g_cancel_count;
extern char g_cancel_ids[4][64];
int test_cancel_hook(const char *request_id);

/* ---- 共享辅助函数（定义于 test_dag.c） ---- */
void exec_log_reset(void);
int fake_executor(const char *agent_id, const char *task_description, const char *workspace_dir,
                  const char *request_id, uint32_t timeout_ms, char **out_output);
sched_service_t *make_service(void);
sched_service_t *make_service_graded(bool fatal_cascade, uint32_t parallel);
sched_service_t *make_parallel_service(void);
int wait_dag_terminal(sched_service_t *svc, const char *dag_id, int timeout_ms);
int get_dag_status_str(sched_service_t *svc, const char *dag_id, char *out, size_t cap);
int parallel_executor(const char *agent_id, const char *task_description,
                      const char *workspace_dir, const char *request_id, uint32_t timeout_ms,
                      char **out_output);

/* ---- 各域文件的测试函数（main() 直接调用，调用语句保持原样） ---- */
/* test_dag_core.c */
int test_dag_topological_order(void);
int test_dag_cycle_detection(void);
int test_dag_invalid_node_ids(void);
int test_priority_queue_order(void);
int test_dag_input_fallback(void);
int test_dag_upstream_inject(void);
int test_dag_list(void);
/* test_dag_failure.c */
int test_dag_failure_cascade(void);
int test_dag_cancel(void);
int test_dag_normal_failure_no_cascade(void);
int test_dag_fatal_cascade_whole(void);
int test_dag_transient_retry(void);
int test_dag_transient_retry_exhausted(void);
int test_dag_semantic_failed(void);
int test_dag_timeout(void);
int test_dag_stats(void);
int test_dag_recycle_and_namespace(void);
/* test_dag_parallel.c */
int test_dag_parallel_delegation(void);
int test_dag_upstream_inject_par(void);
int test_dag_group_consensus_collab(void);

#endif /* TEST_DAG_INTERNAL_H */
