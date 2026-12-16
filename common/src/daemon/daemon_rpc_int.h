// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file daemon_rpc_int.h
 * @brief daemon RPC 客户端内部契约头（非公共 API）
 *
 * 把原 daemon_rpc_client.c 的容量宏、缓冲区/预算类型与跨件声明收拢到
 * 单点，供 daemon_rpc_io.c（传输原语与缓冲区）、daemon_rpc_flow.c
 * （连接编排与收发回路）、daemon_rpc_client.c（公开入口与超时表）共享，
 * 不扩大对外头 daemon_rpc_client.h 的暴露面。
 *
 * @see agentrt/commons/utils/ipc/daemon_rpc_client.h
 */

#ifndef AIRY_RT_DAEMON_COMMON_DAEMON_RPC_INT_H
#define AIRY_RT_DAEMON_COMMON_DAEMON_RPC_INT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

#include "daemon_rpc_client.h"

#define DAEMON_RPC_DEFAULT_TIMEOUT_MS 30000
#define DAEMON_RPC_MAX_RESPONSE (16 * 1024 * 1024) /* 16MB */
#define DAEMON_RPC_INITIAL_BUF 4096
#define DAEMON_RPC_CHUNK 4096
#define DAEMON_RPC_POLL_SLICE_MS 200
#define DAEMON_RPC_CANCEL_TIMEOUT_MS 5000

#define RPC_IO_READABLE 0x1
#define RPC_IO_HANGUP 0x2

typedef struct {
    char *data;
    size_t size;
    size_t capacity;
} rpc_buf_t;

/* 单请求预算：一个 deadline 贯穿 connect → send → recv → drain。 */
typedef struct {
    uint64_t end_ms;
} rpc_budget_t;

int rpc_buf_init(rpc_buf_t *buf);
void rpc_buf_free(rpc_buf_t *buf);
int rpc_buf_append(rpc_buf_t *buf, const char *src, size_t len);

void rpc_close_fd(int fd);
int rpc_connect(const char *socket_path);
int rpc_poll(int fd, int timeout_ms);
int rpc_recv(int fd, void *buf, int len);
int rpc_send_raw(int fd, const void *buf, int len);

void rpc_budget_set(rpc_budget_t *bud, uint32_t timeout_ms);
uint32_t rpc_budget_left(const rpc_budget_t *bud);

int rpc_conn_open(const char *path);
int rpc_complete(const rpc_buf_t *buf);
int rpc_cancel(int fd, const char *cancel_socket_path, const char *cancel_method,
               const char *cancel_params_json);
int rpc_send_all(int fd, const char *request_str);
int rpc_conn_send(const char *socket_path, const char *method, const char *params_json);
int rpc_drain(int fd, rpc_buf_t *buf, const rpc_budget_t *bud);
int rpc_recv_resp(int fd, rpc_buf_t *buf, const rpc_budget_t *bud,
                  airy_cancel_token_t *cancel_token, const char *cancel_socket_path,
                  const char *cancel_method, const char *cancel_params_json);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_COMMON_DAEMON_RPC_INT_H */
