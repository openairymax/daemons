// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file executor_internal.h
 * @brief executor.c 与 executor_observe.c 共享的执行器结构与观测域声明。
 *
 * 执行器句柄在生命周期、执行主链与结果观测之间共享；审批门与沙箱均为
 * 指针持有（生命周期归执行器），门未注入或沙箱为空时执行链 fail-closed。
 */

#ifndef AIRY_RT_TOOL_D_CORE_EXECUTOR_INTERNAL_H
#define AIRY_RT_TOOL_D_CORE_EXECUTOR_INTERNAL_H

#include "core/executor.h"
#include "platform_base.h"
#include "tool_service_types.h"

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

struct tool_executor {
    tool_executor_config_t manager;
    airy_mtx_t lock;
    uint64_t total_executions;
    uint64_t success_count;
    struct approval_gate *gate;
    struct airy_sandbox *sandbox;
};

/* 执行结果观测与失败归因域（executor_observe.c）。 */
void tool_hall_emit_result(const tool_metadata_t *meta, const char *caller_agent,
                           const tool_result_t *result);
void tool_call_log(const tool_metadata_t *meta, const char *caller_agent,
                   const char *params_json, const tool_result_t *result);
int tool_fail(tool_result_t *result, char *msg, tool_result_class_t cls, int err);
char *tool_shrink(char *buffer, size_t cap_size);
void tool_set_exit(tool_executor_t *exec, tool_result_t *result, int ret,
                   uint32_t timeout_ms, const char *exe);
int tool_builtin_exec(tool_executor_t *exec, const tool_metadata_t *meta,
                      const char *params_json, tool_result_t *result, time_t start_time);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_TOOL_D_CORE_EXECUTOR_INTERNAL_H */
