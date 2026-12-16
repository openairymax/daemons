// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file daemon_rpc_io.c
 * @brief daemon RPC 传输域：响应缓冲区、连接关闭、平台连接原语与单请求预算
 *
 * 平台差异收窄为四个连接原语——rpc_connect（POSIX AF_UNIX / Windows TCP
 * 回环）、rpc_poll、rpc_recv、rpc_send_raw；rpc_poll 以就绪掩码统一
 * poll（POSIX）与 select（Windows）。Windows select 无挂断位：对端关闭
 * 天然表现为「可读 + recv()==0」，HANGUP 掩码恒为空，hangup 排空与双
 * 探测路径自动退化为原 Windows 行为。
 *
 * 从 daemon_rpc_client.c 拆出（0.1.21 §45.193），符号经 daemon_rpc_int.h
 * 在机制件间共享，不对外暴露。
 */

#include "daemon_rpc_int.h"
#include "svc_logger.h"

#include "airy_memory.h"
#include "error.h"
#include "platform_misc.h"
#include "daemon_platform_ext.h"

#include <errno.h>
#include <string.h>

#if AIRY_PLATFORM_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#elif AIRY_PLATFORM_POSIX
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

int rpc_buf_init(rpc_buf_t *buf)
{
    buf->capacity = DAEMON_RPC_INITIAL_BUF;
    buf->data = (char *)AIRY_MALLOC(buf->capacity);
    if (!buf->data) {
        buf->capacity = 0;
        buf->size = 0;
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    buf->data[0] = '\0';
    buf->size = 0;
    return AIRY_SUCCESS;
}

void rpc_buf_free(rpc_buf_t *buf)
{
    if (buf->data) {
        AIRY_FREE(buf->data);
        buf->data = NULL;
    }
    buf->size = 0;
    buf->capacity = 0;
}

int rpc_buf_append(rpc_buf_t *buf, const char *src, size_t len)
{
    if (buf->size + len + 1 > DAEMON_RPC_MAX_RESPONSE)
        return AIRY_ERR_OUT_OF_MEMORY;

    if (buf->size + len + 1 > buf->capacity) {
        size_t new_cap = buf->capacity * 2;
        if (new_cap < buf->size + len + 1)
            new_cap = buf->size + len + 1;
        char *p = (char *)AIRY_REALLOC(buf->data, new_cap);
        if (!p)
            return AIRY_ERR_OUT_OF_MEMORY;
        buf->data = p;
        buf->capacity = new_cap;
    }
    __builtin_memcpy(buf->data + buf->size, src, len);
    buf->size += len;
    buf->data[buf->size] = '\0';
    return AIRY_SUCCESS;
}

void rpc_close_fd(int fd)
{
    if (fd < 0)
        return;
#if AIRY_PLATFORM_WINDOWS
    closesocket((SOCKET)fd);
#else
    close(fd);
#endif
}

/* ---- 平台连接原语（平台差异唯一出口） ---- */

#if AIRY_PLATFORM_POSIX

/**
 * @brief Connect to a Unix socket
 * @return fd >= 0 on success; -1 on failure (errno logged; the caller maps
 *         the sentinel to an AIRY_ERR_* code)
 */
int rpc_connect(const char *socket_path)
{
    /* 地址填充与超长判定收敛在 commons/platform；此处只保留日志与哨兵语义。 */
    int fd = (int)airy_sock_conn_unix(socket_path, 0);
    if (fd < 0) {
        if (errno == ENAMETOOLONG) {
            SVC_LOG_ERROR("rpc_connect: socket path too long: %s", socket_path);
        } else {
            /* Return a plain negative sentinel, NOT a negated AIRY_ERR_* code:
             * error codes are already negative (e.g. AIRY_ERR_NOT_FOUND = -6),
             * so negating them yields a positive value that callers misread as
             * a valid fd and send() on it (misleading "send failed" reports). */
            SVC_LOG_ERROR("rpc_connect: connect(%s) failed: %s", socket_path, strerror(errno));
        }
        return -1;
    }
    return fd;
}

/** @brief poll → 就绪掩码。EINTR 内部重试；0 = 超时；-1 = 硬错误
 *  （POLLERR/POLLNVAL 且无可读数据）。 */
int rpc_poll(int fd, int timeout_ms)
{
    for (;;) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0)
            return pr;
        int ev = 0;
        if (pfd.revents & POLLIN)
            ev |= RPC_IO_READABLE;
        if (pfd.revents & POLLHUP)
            ev |= RPC_IO_HANGUP;
        if (ev)
            return ev;
        return -1;
    }
}

int rpc_recv(int fd, void *buf, int len)
{
    return (int)recv(fd, buf, (size_t)len, 0);
}

int rpc_send_raw(int fd, const void *buf, int len)
{
    return (int)send(fd, buf, (size_t)len, 0);
}

#elif AIRY_PLATFORM_WINDOWS

/* Windows daemon IPC：daemon 统一走 TCP 回环（见 daemon_main.h
 * DAEMON_DECLARE_COMMON / parse_args）。socket_path 参数约定为
 * "host:port"（如 "127.0.0.1:8086"），由调用方（CLI 等）在 Windows
 * 下传入 TCP 端点；守护端点契约见 gateway README（不读 AIRY_LLM_*，
 * O-13 文档对齐）。 */

/** @brief 解析 "host:port" 并 TCP connect，返回 SOCKET（int）或 -1。 */
int rpc_connect(const char *socket_path)
{
    airy_sock_t fd = airy_sock_conn_ep(socket_path, 0);

    if (fd == AIRY_INVALID_SOCKET) {
        SVC_LOG_ERROR("rpc_connect: connect(%s) failed: %d", socket_path ? socket_path : "",
                      WSAGetLastError());
        return -1;
    }
    return (int)fd;
}

/** @brief select → 就绪掩码。select 无挂断位：可读即返回 READABLE，
 *  对端关闭由 recv()==0 呈现，HANGUP 恒不置位。 */
int rpc_poll(int fd, int timeout_ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET((SOCKET)fd, &rfds);
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = (long)timeout_ms * 1000;
    int pr = select(0, &rfds, NULL, NULL, &tv);
    if (pr <= 0)
        return pr;
    return RPC_IO_READABLE;
}

int rpc_recv(int fd, void *buf, int len)
{
    return (int)recv((SOCKET)fd, buf, len, 0);
}

int rpc_send_raw(int fd, const void *buf, int len)
{
    return (int)send((SOCKET)fd, buf, len, 0);
}

#endif /* AIRY_PLATFORM_WINDOWS / POSIX */

/* ---- 单请求预算（平台无关，单源） ---- */

/* 超时是「一个 deadline」而非「每阶段各吃满」：以单调时钟为准，慢速
 * 滴流也真实消耗预算；剩余量为 0 即视为到期。 */
void rpc_budget_set(rpc_budget_t *bud, uint32_t timeout_ms)
{
    bud->end_ms = airy_time_ms() + (uint64_t)timeout_ms;
}

uint32_t rpc_budget_left(const rpc_budget_t *bud)
{
    uint64_t now = airy_time_ms();
    return now >= bud->end_ms ? 0u : (uint32_t)(bud->end_ms - now);
}
