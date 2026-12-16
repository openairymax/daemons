// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file daemon_rpc_flow.c
 * @brief daemon RPC 请求流：连接入口、完整度探测、取消 drill-down、
 *        分片发送、hangup 排空与可取消响应接收
 *
 * 机制与策略分离：传输原语与预算在 daemon_rpc_io.c，公开入口与超时
 * 分档在 daemon_rpc_client.c，本件只承载「一次请求从建连到收齐「完整
 * 响应」的流程编排」。POLLIN-before-HANGUP 纪律、单请求预算共享与
 * 负缓存查询/回写是这层的核心语义，调整前须对照原注释约束。
 *
 * 从 daemon_rpc_client.c 拆出（0.1.21 §45.193）。
 */

#include "daemon_rpc_int.h"
#include "daemon_rpc_neg_internal.h"
#include "daemon_rpc_client.h"
#include "svc_logger.h"

#include "airy_memory.h"
#include "error.h"
#include "platform_misc.h"

#include <cjson/cJSON.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/** @brief 唯一连接入口：先查退避，再真连，结果回写缓存。 */
int rpc_conn_open(const char *path)
{
    int fd;

    if (rpc_neg_blocked(path)) {
        SVC_LOG_DEBUG("rpc: skip %s (negative cache)", path);
        return -1;
    }
    fd = rpc_connect(path);
    if (fd < 0) {
        rpc_neg_fail(path);
        return -1;
    }
    rpc_neg_ok(path);
    return fd;
}

/** @brief 已收字节是否构成完整 JSON（EOF / 超时切片共用的完整性探测）。 */
int rpc_complete(const rpc_buf_t *buf)
{
    if (buf->size == 0)
        return 0;
    cJSON *probe = cJSON_Parse(buf->data);
    if (!probe)
        return 0;
    cJSON_Delete(probe);
    return 1;
}

/**
 * @brief 取消 drill-down：丢弃在途响应连接，经新连接转发取消请求。
 * daemons 是「单请求单响应即关闭」，取消必须走独立连接。
 */
int rpc_cancel(int fd, const char *cancel_socket_path, const char *cancel_method,
               const char *cancel_params_json)
{
    rpc_close_fd(fd);
    if (cancel_method && cancel_method[0]) {
        char *cancel_result = NULL;
        int crc = daemon_rpc_call(cancel_socket_path, cancel_method, cancel_params_json,
                                  &cancel_result, DAEMON_RPC_CANCEL_TIMEOUT_MS);
        AIRY_FREE(cancel_result);
        if (crc != AIRY_SUCCESS)
            SVC_LOG_WARN("rpc cancel request failed (method=%s, rc=%d)", cancel_method, crc);
    }
    return AIRY_ERR_CANCELED;
}

/** @brief 分片发送直至完整写出；部分写出不再误报（原 POSIX 单次 send
 *  在请求超过 socket 缓冲时会静默截断，0.1.19 §121 统一为循环发送）。 */
int rpc_send_all(int fd, const char *request_str)
{
    size_t req_len = strlen(request_str);
    size_t sent_total = 0;
    while (sent_total < req_len) {
        int n = rpc_send_raw(fd, request_str + sent_total, (int)(req_len - sent_total));
        if (n <= 0)
            return AIRY_ERR_SYS_SOCKET;
        sent_total += (size_t)n;
    }
    return AIRY_SUCCESS;
}

/**
 * @brief Connect + send a JSON-RPC request, returning the live socket.
 *
 * Shared prefix of daemon_rpc_call_cancelable and daemon_rpc_call_stream:
 * serializes the request via daemon_rpc_json_req (0.1.19 §80 mechanism)
 * and sends it over a freshly connected socket. The caller owns the
 * returned fd (>= 0) and must close it; on failure a negative AIRY_ERR_*
 * code is returned.
 */
int rpc_conn_send(const char *socket_path, const char *method, const char *params_json)
{
    int fd = rpc_conn_open(socket_path);
    if (fd < 0)
        return AIRY_ERR_SYS_SOCKET;

    char *request_str = daemon_rpc_json_req(method, params_json);
    if (!request_str) {
        rpc_close_fd(fd);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    int rc = rpc_send_all(fd, request_str);
    AIRY_FREE(request_str);
    if (rc != AIRY_SUCCESS) {
        rpc_close_fd(fd);
        SVC_LOG_ERROR("daemon_rpc_call: send failed (method=%s)", method);
        return rc;
    }
    return fd;
}

/**
 * @brief hangup 排空：对端已关闭但响应尚未完整——继续读取 socket 缓冲
 * 中对端关闭前已发出的数据直至 EOF，再做完整性判定，避免大响应被
 * hangup 误判为失败（RPC 时序竞态）。仅 POSIX 可达（HANGUP 掩码）。
 * 排空同样受单请求预算约束：对端半关闭后仍慢速吐数据不得无限拖延。
 */
int rpc_drain(int fd, rpc_buf_t *buf, const rpc_budget_t *bud)
{
    char chunk[DAEMON_RPC_CHUNK];
    for (;;) {
        uint32_t left = rpc_budget_left(bud);
        if (left == 0)
            return AIRY_ERR_TIMEOUT;
        int ev = rpc_poll(fd, (int)(left < DAEMON_RPC_POLL_SLICE_MS ? left
                                                                   : DAEMON_RPC_POLL_SLICE_MS));
        if (ev == 0)
            return rpc_complete(buf) ? AIRY_SUCCESS : AIRY_ERR_TIMEOUT;
        if (ev < 0)
            return AIRY_ERR_SYS_SOCKET;
        if (!(ev & RPC_IO_READABLE))
            break; /* 纯挂断：对端已关闭且缓冲已读尽 */
        int n = rpc_recv(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return AIRY_ERR_SYS_SOCKET;
        }
        if (n == 0)
            break;
        int rc = rpc_buf_append(buf, chunk, (size_t)n);
        if (rc != AIRY_SUCCESS)
            return rc;
        if (rpc_complete(buf))
            return AIRY_SUCCESS;
    }
    if (rpc_complete(buf))
        return AIRY_SUCCESS;
    if (getenv("AIRY_RPC_DIAG"))
        SVC_LOG_ERROR("rpc diag: hangup json-incomplete buf_size=%zu head=%.120s", buf->size,
                      buf->data ? buf->data : "");
    return AIRY_ERR_PROTOCOL;
}

/**
 * @brief Receive with timeout and cancellation: loop recv until a complete
 *        JSON is received or timeout/cancel.
 *
 * Strategy: cJSON completeness probing (rpc_complete); if parsing fails
 * and budget is not exhausted yet, keep receiving. Sufficient for the
 * typical single-packet daemon response, and also handles complex
 * fragmented packets. Budget is the single request deadline
 * (rpc_budget_left), so a slow-drip peer consumes it in real time
 * instead of being counted as 1ms per chunk.
 *
 * Cancellation drill-down: the cancel token is checked after each poll
 * slice; on hit the in-flight connection is dropped and the cancel request
 * rides a NEW connection (rpc_cancel), returning AIRY_ERR_CANCELED.
 *
 * POLLIN-before-HANGUP discipline: daemons are "single-request-single-
 * response-then-close"; poll may return POLLIN and POLLHUP together.
 * Readable data must be consumed first — checking hangup first would
 * discard the already-arrived complete response (RPC timing race). Large
 * responses cannot be read in one recv: even with hangup set, keep
 * recv-ing (bytes sent before close stay readable in the socket buffer),
 * ending with recv()==0 (EOF), then judge completeness (rpc_drain).
 */
int rpc_recv_resp(int fd, rpc_buf_t *buf, const rpc_budget_t *bud,
                  airy_cancel_token_t *cancel_token, const char *cancel_socket_path,
                  const char *cancel_method, const char *cancel_params_json)
{
    for (;;) {
        uint32_t left = rpc_budget_left(bud);
        if (left == 0)
            return AIRY_ERR_TIMEOUT;

        if (cancel_token && airy_cancel_token_is_canceled(cancel_token))
            return rpc_cancel(fd, cancel_socket_path, cancel_method, cancel_params_json);

        int remain = (int)(left < DAEMON_RPC_POLL_SLICE_MS ? left : DAEMON_RPC_POLL_SLICE_MS);
        int ev = rpc_poll(fd, remain);
        if (ev == 0) {
            if (rpc_complete(buf))
                return AIRY_SUCCESS;
            continue;
        }
        if (ev < 0)
            return AIRY_ERR_SYS_SOCKET;

        if (!(ev & RPC_IO_READABLE)) {
            if (getenv("AIRY_RPC_DIAG"))
                SVC_LOG_ERROR("rpc diag: hangup-no-POLLIN revents=0x%x buf_size=%zu", ev,
                              buf->size);
            return AIRY_ERR_SYS_SOCKET;
        }

        char chunk[DAEMON_RPC_CHUNK];
        int n = rpc_recv(fd, chunk, sizeof(chunk));
        if (n < 0) {
#if AIRY_PLATFORM_POSIX
            if (errno == EINTR || errno == EAGAIN)
                continue;
#endif
            if (getenv("AIRY_RPC_DIAG"))
                SVC_LOG_ERROR("rpc diag: recv<0 errno=%d buf_size=%zu", errno, buf->size);
            return AIRY_ERR_SYS_SOCKET;
        }
        if (n == 0) {
            if (rpc_complete(buf))
                return AIRY_SUCCESS;
            if (getenv("AIRY_RPC_DIAG"))
                SVC_LOG_ERROR("rpc diag: EOF buf_size=%zu head=%.120s", buf->size,
                              buf->data ? buf->data : "");
            return AIRY_ERR_PROTOCOL;
        }
        int rc = rpc_buf_append(buf, chunk, (size_t)n);
        if (rc != AIRY_SUCCESS)
            return rc;
        if (rpc_complete(buf))
            return AIRY_SUCCESS;
        if (ev & RPC_IO_HANGUP)
            return rpc_drain(fd, buf, bud);
    }
    return AIRY_ERR_TIMEOUT;
}
