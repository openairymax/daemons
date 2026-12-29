// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * monit_rpc_trace.h - 轨迹 RPC 处理器（monit_rpc_trace.c 实现）
 *
 * 注册仍由 monit_rpc.c 的方法表完成，处理器本体拆分为独立编译单元，
 * 控制单文件规模。
 */

#ifndef MONIT_RPC_TRACE_H
#define MONIT_RPC_TRACE_H

#include "jsonrpc_helpers.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void trace_start_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_upd_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_end_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_exp_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_list_rpc(cJSON *params, int id, airy_sock_t client_fd);

/* 将当前轨迹快照格式化为 JSON，供观测 HTTP /traces 导出。 */
int monit_trace_http_format(char *buffer, size_t buffer_size);

#ifdef __cplusplus
}
#endif

#endif /* MONIT_RPC_TRACE_H */
