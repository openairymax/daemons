// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file methods_stream.c
 * @brief llm_d RPC 方法域 complete_stream：SSE 流式发送、首 token 观测、
 *        RS 'E'/'U' 帧与取消传播。
 *
 * 2026-12-16 G24 域拆分自 methods.c（787 行 → 四 TU），四文件共享契约见
 * methods_int.h。
 */

#include "methods_int.h"

/* macOS/BSD 无 MSG_NOSIGNAL（Linux 专有 flag）：定义为 0；对端关闭时的
 * SIGPIPE 由 DAEMON_SETUP_SIGNALS 的 signal(SIGPIPE, SIG_IGN) 兜底。 */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* 流式会话上下文：D5 首 token 观测与冷加载上报的端点归属。 */
typedef struct {
    airy_sock_t fd;
    /* D5 首 token 观测：first_ms 于首个 chunk 一次性落定（0 = 未到达）。 */
    uint64_t start_ms;
    uint64_t first_ms;
    char provider[64];
    char model[128];
    /* 对端关闭后置位：后续 chunk 直接拒收，handler 据此不再回写错误帧。 */
    int canceled;
} llm_stream_ctx_t;

#ifndef _WIN32
#include <poll.h>
#include <errno.h>
#include <unistd.h>
#endif

/* 阻塞式全量发送（仅流式）：curl write 回调的推速可超过网关 SSE 拉速，
 * airy_sock_send 的 MSG_DONTWAIT 在缓冲区满时返回 EAGAIN，会让回调失败并
 * 中断流。此处改为 send 循环 + poll(POLLOUT) 等待可写；对端关闭
 * （EPIPE/ECONNRESET）或等待可写超时时返回 -1，由调用方置取消位并让取消
 * 沿 provider → 上游连接逐层传播，避免对已消失的客户端继续生成 token。 */
static int llm_stream_all(airy_sock_t fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
#ifdef _WIN32
        int sent = send(fd, buf + off, (int)(len - off), 0);
#else
        ssize_t sent = send(fd, buf + off, len - off, MSG_NOSIGNAL);
#endif
        if (sent > 0) {
            off += (size_t)sent;
            continue;
        }
        if (sent < 0) {
#ifdef _WIN32
            int e = WSAGetLastError();
            if (e != WSAEWOULDBLOCK && e != WSAEINTR)
                return -1;
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK) {

                struct pollfd pfd = {.fd = (int)fd, .events = POLLOUT};
                if (poll(&pfd, 1, 1000) <= 0)
                    return -1;
                continue;
            }
            if (errno == EINTR)
                continue;
            return -1;
#endif
        } else {
            return -1;
        }
    }
    return 0;
}

static int llm_stream_cb(const char *chunk, void *user_data)
{
    llm_stream_ctx_t *sctx = (llm_stream_ctx_t *)user_data;

    if (sctx->canceled)
        return 1;

    /* D5：首个 chunk 到达即首 token 延迟；冷加载只观测不阻断，阈值判定
     * 归机制件（避免常量双写）。 */
    if (sctx->first_ms == 0 && sctx->start_ms != 0) {
        sctx->first_ms = airy_time_ms() - sctx->start_ms;
        ep_health_cold(g_ep, sctx->provider, sctx->model, (double)sctx->first_ms);
    }

    if (llm_stream_all(sctx->fd, chunk, strlen(chunk)) != 0) {
        sctx->canceled = 1;
        return 1;
    }
    return 0;
}

/* P24（0.1.12）：流式路径的错误必须以 RS 'E' 帧下发——裸 JSON-RPC 信封会被
 * adapter 流解复用器当正文转发给客户端（社区 ubuntu v0.1.11 实证）；旧
 * adapter 不识别 'E' 标签则整帧丢弃（可接受的降级）。帧体由 cJSON 构造，
 * 避免把 message 以 %s 裸拼进 JSON 时转义责任落到各调用点。
 *
 * '\x1e' 必须写成字符字面量：\x 转义会吞掉紧随的十六进制字符（'E' 也是
 * hex digit），"\x1eE{..." 被解析成 0x1EE（clang #132 macOS 实证）。
 *
 * L-8（0.1.21）：信封 code 只能是 JSON-RPC 协议码，真实上游错误码另置
 * error.data.err（ErrorModel v1：class + code）。此前一律折叠成 -32603，
 * 客户端无法区分「上游不可达 / 上游瞬时故障 / 配置错误」，只能把全部失败
 * 归为不可重试的业务错误。帧体用堆缓冲：失败文案最长 640 字节，固定 512
 * 栈缓冲会让超长帧被静默丢弃，客户端只看得到空流。 */
static void llm_stream_err(airy_sock_t fd, int id, int code, int upstream,
                           const char *message)
{
    cJSON *idj;
    cJSON *data = NULL;
    char *body;
    char *frame;
    size_t blen;

    if (upstream != 0) {
        data = cJSON_CreateObject();
        if (data) {
            (void)airy_err_json_put(data, airy_err_class_of((airy_err_t)upstream),
                                    (airy_err_t)upstream, message, NULL);
        }
    }
    idj = cJSON_CreateNumber(id);
    body = jsonrpc_create_error_response(idj, code, message ? message : "", data);
    cJSON_Delete(idj);
    if (!body)
        return;

    blen = strlen(body);
    frame = (char *)AIRY_MALLOC(blen + 3);
    if (frame) {
        frame[0] = '\x1e';
        frame[1] = 'E';
        AIRY_MEMCPY(frame + 2, body, blen);
        frame[blen + 2] = '\x1e';
        (void)llm_stream_all(fd, frame, blen + 3);
        AIRY_FREE(frame);
    }
    AIRY_FREE(body);
}

/* usage 控制帧（RS 'U'）：帧体由 resp_usage_json 单点产出，与非流式共用
 * 同一序列化实现；RS 在运行期拼装——'\x1e' 与后续字符写成相邻字面量时，
 * \x 转义会把该字符按十六进制吞掉。 */
static void send_usage(airy_sock_t fd, const llm_response_t *resp)
{
    static const char head[2] = {'\x1e', 'U'};
    char *body = resp_usage_json(resp);

    if (!body) {
        SVC_LOG_WARN("complete_stream: usage frame body build failed");
        return;
    }
    llm_stream_all(fd, head, sizeof(head));
    llm_stream_all(fd, body, strlen(body));
    llm_stream_all(fd, "\x1e", 1);
    AIRY_FREE(body);
}

static void h_complete(cJSON *params, int id, airy_sock_t fd)
{
    request_context_t *ctx = request_context_create();
    if (!ctx) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }

    llm_request_config_t cfg;
    if (parse_params(params, ctx, &cfg, PARSE_F_STREAM) != 0) {
        /* 流协议只认 RS 帧：错误走 'E' 帧，不回文本响应。 */
        const char *reason = (ctx && ctx->fail_reason[0]) ? ctx->fail_reason
                                                          : "request params rejected";
        char rbuf[200];
        snprintf(rbuf, sizeof(rbuf), "Invalid params: %s", reason);
        SVC_LOG_ERROR("complete_stream: %s", rbuf);
        llm_stream_err(fd, id, JSONRPC_INVALID_PARAMS, 0, rbuf);
        request_context_destroy(ctx);
        return;
    }

    cfg.stream = 1;

    llm_stream_ctx_t stream_ctx = {.fd = fd, .start_ms = airy_time_ms()};

    /* D5：解析本请求归属端点（模型 → provider）供首 token 冷加载上报；
     * 未命中留空，机制件仅记日志不新增记录（口径与 filter 一致）。 */
    const provider_t *prov =
        cfg.model ? provider_registry_find(llm_svc_reg(g_service), cfg.model) : NULL;
    if (prov && prov->name)
        AIRY_STRNCPY_TERM(stream_ctx.provider, prov->name, sizeof(stream_ctx.provider));
    if (cfg.model)
        AIRY_STRNCPY_TERM(stream_ctx.model, cfg.model, sizeof(stream_ctx.model));

    prov_diag_clear();

    llm_response_t *resp = NULL;
    int ret = llm_service_complete_stream(g_service, &cfg, llm_stream_cb, &stream_ctx, &resp);

    if (ret != 0) {
        AIRY_FREE((void *)cfg.model);
        request_context_destroy(ctx);
        /* 取消不是失败：对端已关闭，回写 'E' 帧只会再产生一次 EPIPE，
         * 且日志不应把用户主动中止记成服务错误。 */
        if (stream_ctx.canceled || ret == AIRY_ERR_CANCELED) {
            SVC_LOG_INFO("complete_stream: client disconnected, upstream canceled (id=%d)", id);
            llm_response_free(resp);
            return;
        }
        /* 与 parse_params 失败路径同因同治：错误只能走 RS 'E' 帧。 */
        char ebuf[640];
        const char *msg = llm_fail_msg(ret, ebuf, sizeof(ebuf));
        SVC_LOG_ERROR("complete_stream: %s", msg);
        llm_stream_err(fd, id, JSONRPC_INTERNAL_ERROR, ret, msg);
        return;
    }

    if (resp) {
        /* 流式结束发 usage 控制帧（RS 'U'）：携带真实 token、回填后的
         * cost_usd、C11 的 finish_reason、D2-9 的容量回显与分项耗时。帧体
         * 由 rpc/response.c 单点产出——此前手搓 snprintf 与非流式各走一条
         * 通道，timings 只补了 cJSON 那条，流式终帧长期缺这段。 */
        send_usage(fd, resp);
        llm_response_free(resp);
    }

    AIRY_FREE((void *)cfg.model);
    request_context_destroy(ctx);
}

/* RPC 蹦床：壳体经 DAEMON_RPC_SHELL 单点生成；调用点行尾不加分号。 */
DAEMON_RPC_SHELL(complete_stream, h_complete)
