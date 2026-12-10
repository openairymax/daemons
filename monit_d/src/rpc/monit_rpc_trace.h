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

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void trace_start_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_upd_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_end_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_exp_rpc(cJSON *params, int id, airy_sock_t client_fd);
void trace_list_rpc(cJSON *params, int id, airy_sock_t client_fd);

#ifdef __cplusplus
}
#endif

#endif /* MONIT_RPC_TRACE_H */
