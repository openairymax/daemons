// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file daemon_rpc_client.c
 * @brief Daemon JSON-RPC 轻量客户端（L1 socket 通道）公开入口与超时分档
 *
 * 机制与策略分离（0.1.19 §121）：平台差异收窄为四个连接原语——
 * rpc_connect（POSIX AF_UNIX / Windows TCP 回环）、rpc_poll、rpc_recv、
 * rpc_send_raw；机制层（超时步进、取消 drill-down、EOF 完整性探测、
 * hangup 排空、分片发送）单源共享，两平台不再各持双轨实现。
 *
 * rpc_poll 以就绪掩码统一 poll（POSIX）与 select（Windows）。Windows
 * select 无挂断位：对端关闭天然表现为「可读 + recv()==0」，HANGUP
 * 掩码在 Windows 恒为空，hangup 排空与双探测路径自动退化为原 Windows
 * 行为，无需平台分支。EINTR/EAGAIN 重试是 POSIX 真实语义（Windows
 * 的 errno 不由 winsock 设置），以平台条件收窄在 recv 失败路径。
 *
 * Phase-3: the airy_sys_memory_* / airy_sys_agent_* syscalls extracted
 * from syscall_router.c are forwarded through this helper to the
 * mem_d / agent_d daemons.
 *
 * 0.1.20 D2-1/D2-4：未显式指定超时的调用按方法分档（rpc_timeout_for）。
 * 「曾经连通过、现在连不上」的目标走负缓存退避，该缓存自成一件，见
 * daemon_rpc_neg.c；连接复用（同目标缓存 fd）在本协议下不可实现：服务端
 * daemon_handle_client 严格「单请求单响应即关闭」，缓存的 fd 在响应返回
 * 后已被对端关闭。
 *
 * 0.1.20 P0-4（单请求预算闭环）：超时是「一个 deadline」而非「每阶段各吃满」。
 * rpc_budget_set 在进入调用时取单调时钟截止点，connect/send/多轮 recv/hangup
 * 排空共享同一剩余预算。此前以「poll 切片累加 + 每收到一片计 1ms」估算已用
 * 时间，慢速滴流响应下墙钟可远超声明预算（A1 实测 366.3s > 300s 且被误判为
 * 协议错误）；改读真实时间后，超时即中断并归入 AIRY_ERR_TIMEOUT。
 *
 * 0.1.21 §45.193：单文件超限拆件——传输原语/缓冲区/预算迁 daemon_rpc_io.c，
 * 连接编排与收发回路迁 daemon_rpc_flow.c，跨件契约收拢在 daemon_rpc_int.h；
 * 本件仅保留对外公开入口（daemon_rpc_call* / rpc_stream_idle）、方法超时
 * 分档表与 JSON-RPC 错误码映射，公共 API 与行为不变。
 */

#include "daemon_rpc_int.h"
#include "daemon_rpc_client.h"
#include "svc_logger.h"

#include "airy_memory.h"
#include "error.h"
#include "platform_misc.h"

#include <cjson/cJSON.h>

#include <errno.h>
#include <string.h>

/* D2-1 按方法分档超时表：只覆盖「单次调用合法地长于默认 30s」的方法。
 * 调用方显式传入的非 0 超时永远优先，本表仅在传 0 时生效；表外方法回落
 * DAEMON_RPC_DEFAULT_TIMEOUT_MS，保持既有语义。 */
typedef struct {
    const char *method;
    uint32_t timeout_ms;
} rpc_tmo_entry_t;

static const rpc_tmo_entry_t g_rpc_tmo[] = {
    {"complete_stream", 300000u}, /* LLM 流式：长回答实测 p99 已超 120s */
    {"complete", 180000u},        /* LLM 非流式：含工具轮次回灌 */
    {"invoke", 180000u},          /* agent 全轮调用（多步工具链） */
    {"think", 120000u},           /* 三段式 B/C 审议 */
    {"execute_tool", 90000u},     /* 单次工具执行（含外部命令） */
};

uint32_t rpc_timeout_for(const char *method)
{
    size_t i;

    if (method) {
        for (i = 0; i < sizeof(g_rpc_tmo) / sizeof(g_rpc_tmo[0]); i++) {
            if (strcmp(g_rpc_tmo[i].method, method) == 0)
                return g_rpc_tmo[i].timeout_ms;
        }
    }
    return DAEMON_RPC_DEFAULT_TIMEOUT_MS;
}

/* L1 传输层只标记自身成败，不改写内层语义（0.1.19 §3.7.2 N1）：对端已
 * 应答即证明链路可达，JSON-RPC 错误对象必须按其码转发业务/参数语义，
 * 不得折叠成传输类错误（那会让上层误报"服务不可达"）。 */
static airy_err_t rpc_json_err(int code)
{
    switch (code) {
    case -32700: /* parse error */
        return AIRY_ERR_PROTOCOL;
    case -32600: /* invalid request */
    case -32602: /* invalid params */
        return AIRY_ERR_INVALID_PARAM;
    case -32601: /* method not found */
        return AIRY_ERR_NOT_SUPPORTED;
    default: /* -32603 internal / -32000..-32099 server error */
        return AIRY_ERR_GENERIC_FAIL;
    }
}

int daemon_rpc_call(const char *socket_path, const char *method, const char *params_json,
                    char **out_result_json, uint32_t timeout_ms)
{
    return daemon_rpc_call_cancelable(socket_path, method, params_json, out_result_json,
                                      timeout_ms, NULL, NULL, NULL);
}

int daemon_rpc_call_stream(const char *socket_path, const char *method, const char *params_json,
                           daemon_rpc_stream_cb_t on_chunk, void *user_data, uint32_t timeout_ms)
{
    /* 兼容入口维持原契约：timeout_ms 是整条流的墙钟上限（idle 与之相等，
     * 永不先于 total 触发）。需要长产出直通时用 rpc_stream_idle 显式分离两窗口。 */
    return rpc_stream_idle(socket_path, method, params_json, on_chunk, user_data, 0, timeout_ms);
}

int rpc_stream_idle(const char *socket_path, const char *method, const char *params_json,
                    daemon_rpc_stream_cb_t on_chunk, void *user_data, uint32_t idle_ms,
                    uint32_t total_ms)
{
    if (!socket_path || !method)
        return AIRY_ERR_INVALID_PARAM;
    if (total_ms == 0)
        total_ms = rpc_timeout_for(method);
    if (idle_ms == 0 || idle_ms > total_ms)
        idle_ms = total_ms;

    /* 双窗口：total 是整条流的硬上限（慢速滴流拖不垮调用），idle 是相邻两段
     * 数据之间的最大沉默时间，每收到数据即重置。只看 total 会把持续吐 token
     * 的长推理在窗口处腰斩；只看 idle 则允许对端以滴流无限拉长调用。 */
    rpc_budget_t bud, idle;
    rpc_budget_set(&bud, total_ms);
    rpc_budget_set(&idle, idle_ms);

    int fd = rpc_conn_send(socket_path, method, params_json);
    if (fd < 0)
        return fd;

    /* Streaming read loop: every recv() payload is delivered to the callback
     * as it arrives; recv() == 0 (peer closed the connection) marks the end
     * of the stream (daemons are single-request-single-response-then-close).
     * Slices keep the loop responsive and share the two windows above; the
     * caller gets a partial prefix via the callback when it fires. */
    int rc = AIRY_ERR_TIMEOUT;

    for (;;) {
        uint32_t left = rpc_budget_left(&bud);
        uint32_t idle_left = rpc_budget_left(&idle);
        if (idle_left < left)
            left = idle_left;
        if (left == 0)
            break;
        int remain = (int)(left < DAEMON_RPC_POLL_SLICE_MS ? left : DAEMON_RPC_POLL_SLICE_MS);
        int ev = rpc_poll(fd, remain);
        if (ev == 0)
            continue;
        if (ev < 0) {
            rc = AIRY_ERR_SYS_SOCKET;
            break;
        }
        if (!(ev & RPC_IO_READABLE)) {
            /* HUP without readable data: treat as end of stream only if the
             * server already finished writing (EOF). Without data we cannot
             * distinguish an early hangup from a finished stream; the daemon
             * writes the final chunk before closing, so a clean completion is
             * reported as readable+EOF in the same poll cycle. */
            rc = (ev & RPC_IO_HANGUP) ? AIRY_SUCCESS : AIRY_ERR_SYS_SOCKET;
            break;
        }

        char chunk[DAEMON_RPC_CHUNK];
        int n = rpc_recv(fd, chunk, sizeof(chunk));
        if (n < 0) {
#if AIRY_PLATFORM_POSIX
            if (errno == EINTR || errno == EAGAIN)
                continue;
#endif
            rc = AIRY_ERR_SYS_SOCKET;
            break;
        }
        if (n == 0) {
            /* EOF: the server finished the stream and closed the connection. */
            rc = AIRY_SUCCESS;
            break;
        }
        if (on_chunk)
            on_chunk(chunk, (size_t)n, user_data);
        rpc_budget_set(&idle, idle_ms);
    }

    rpc_close_fd(fd);
    if (rc != AIRY_SUCCESS)
        SVC_LOG_ERROR("daemon_rpc_call_stream: stream ended rc=%d (method=%s, idle=%u, total=%u)",
                      rc, method, idle_ms, total_ms);
    return rc;
}

int daemon_rpc_call_cancelable(const char *socket_path, const char *method, const char *params_json,
                               char **out_result_json, uint32_t timeout_ms,
                               airy_cancel_token_t *cancel_token, const char *cancel_method,
                               const char *cancel_params_json)
{
    if (!socket_path || !method || !out_result_json)
        return AIRY_ERR_INVALID_PARAM;

    *out_result_json = NULL;
    if (timeout_ms == 0)
        timeout_ms = rpc_timeout_for(method);

    /* 预算从进入调用起算：connect 与请求发送同样计入同一 deadline。 */
    rpc_budget_t bud;
    rpc_budget_set(&bud, timeout_ms);

    int fd = rpc_conn_send(socket_path, method, params_json);
    if (fd < 0)
        return fd;

    rpc_buf_t buf;
    int rc = rpc_buf_init(&buf);
    if (rc != AIRY_SUCCESS) {
        rpc_close_fd(fd);
        return rc;
    }

    rc = rpc_recv_resp(fd, &buf, &bud, cancel_token, socket_path, cancel_method,
                       cancel_params_json);
    rpc_close_fd(fd);
    if (rc != AIRY_SUCCESS) {
        if (rc != AIRY_ERR_CANCELED)
            SVC_LOG_ERROR("daemon_rpc_call: recv failed (method=%s, rc=%d, timeout=%u)", method, rc,
                          timeout_ms);
        rpc_buf_free(&buf);
        return rc;
    }

    cJSON *resp = cJSON_Parse(buf.data);
    rpc_buf_free(&buf);
    if (!resp) {
        SVC_LOG_ERROR("daemon_rpc_call: response parse failed (method=%s)", method);
        return AIRY_ERR_PROTOCOL;
    }

    cJSON *err_obj = cJSON_GetObjectItem(resp, "error");
    if (err_obj) {
        cJSON *err_msg = cJSON_GetObjectItem(err_obj, "message");
        const char *msg = (err_msg && cJSON_IsString(err_msg)) ? err_msg->valuestring : "unknown";
        cJSON *err_code = cJSON_GetObjectItem(err_obj, "code");
        int code = (err_code && cJSON_IsNumber(err_code)) ? err_code->valueint : -32000;
        SVC_LOG_WARN("daemon_rpc_call: daemon returned error (method=%s, code=%d, msg=%s)", method,
                     code, msg);
        cJSON_Delete(resp);
        return rpc_json_err(code);
    }

    cJSON *result = cJSON_GetObjectItem(resp, "result");
    if (!result) {
        SVC_LOG_ERROR("daemon_rpc_call: missing result field (method=%s)", method);
        cJSON_Delete(resp);
        return AIRY_ERR_PROTOCOL;
    }

    char *result_str = cJSON_PrintUnformatted(result);
    cJSON_Delete(resp);
    if (!result_str)
        return AIRY_ERR_OUT_OF_MEMORY;

    *out_result_json = AIRY_STRDUP(result_str);
    /* cJSON_PrintUnformatted uses the cJSON default allocator (malloc);
     * AIRY_FREE is compatible with the default cJSON allocator */
    AIRY_FREE(result_str);
    if (!*out_result_json)
        return AIRY_ERR_OUT_OF_MEMORY;

    return AIRY_SUCCESS;
}
