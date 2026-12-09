// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file net.c
 * @brief 端点机制件：跨平台 sock 可达性探测 + Windows TCP 回环端点的
 *        唯一装配权威（V13.5 零依赖硬约束下的模块内 SSoT）。
 *
 * 机制/策略分离：本件只提供「端点 → 可连接 fd / 可达判据」的机制，
 * 上层 ctrl.c（控制口装配）与 proc.c（假死探测）只持 fd 与字面量，
 * 不再各自复制 WSA 初始化与端点裁剪。
 *
 * 零依赖：本 target 禁止链接任何项目内库（link-whitelist 为空），故
 * WSA 初始化必须自持，不得委托 commons 的 airy_network_init()。
 *
 * POSIX：UDS（AF_UNIX，路径端点）；Windows：TCP 回环（host:port 字面量）。
 * 外部进程（无 UDS 端点的第三方守护，如推理引擎）经 "tcp:<port>" 端点
 * 声明走 TCP 回环探活，两腿同构（回环主机恒定，无 DNS 语义）。
 */

#include "sup_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

/* ---- 端点字面量裁剪：host:port → 两段（跨平台，可单测） ---- */
int sup_ep_split(const char *ep, char *host, size_t hsz, char *port, size_t psz)
{
    const char *colon;

    if (!ep || !host || !port || hsz == 0 || psz == 0)
        return -1;
    colon = strrchr(ep, ':');
    if (!colon || colon == ep || (size_t)(colon - ep) >= hsz)
        return -1;
    /* %.*s 截取 host 段：边界与终止由 snprintf 保证（BAN-154） */
    snprintf(host, hsz, "%.*s", (int)(colon - ep), ep);
    snprintf(port, psz, "%s", colon + 1);
    return 0;
}

/* ---- 非阻塞 connect + select 超时机制件：成功(0)/失败(-1) ---- */
static int sup_conn_wait(int fd, const struct sockaddr *sa, socklen_t salen,
                         int timeout_ms)
{
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(fd, FIONBIO, &nb);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
    if (connect(fd, sa, salen) == 0)
        return 0;
#ifndef _WIN32
    if (errno != EINPROGRESS)
        return -1;
#endif
    {
        fd_set wset;
        struct timeval tv;
        int err = 0;
        socklen_t elen = sizeof(err);

        FD_ZERO(&wset);
        FD_SET(fd, &wset);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(fd + 1, NULL, &wset, NULL, &tv) <= 0)
            return -1;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&err, &elen) != 0 ||
            err != 0)
            return -1;
    }
    return 0;
}

#ifndef _WIN32
/* ---- UDS 端点装配 SSoT（零项目库依赖下的模块内唯一落点） ----
 * 填充 sun_path 并做 108 字节超长判定：截断会让 bind 与 connect 指向
 * 不同 inode，同机多实例互相踢掉，故超长一律拒绝并置 errno。 */
static int sup_uds_fill(const char *path, struct sockaddr_un *addr)
{
    if (!path || !path[0]) {
        errno = EINVAL;
        return -1;
    }
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr->sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    snprintf(addr->sun_path, sizeof(addr->sun_path), "%s", path);
    return 0;
}

/* 监听装配：清理陈旧节点 → bind →（mode>0 时）chmod → listen。
 * backlog<=0 按 1 兜底，避免各平台 listen(0) 语义差异。 */
int sup_uds_bind(const char *path, int backlog, int mode)
{
    struct sockaddr_un addr;
    int fd;

    if (sup_uds_fill(path, &addr) != 0)
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    /* 控制口监听 fd 不得被 spawn 出的 daemon 继承：否则孙进程持有一份
     * 监听引用，supervisor 重启时 bind 仍被占用，且多实例会共享同一
     * 接受队列造成串话。 */
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    unlink(path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        /* bind 失败时节点不属于本进程：可能是并发接管者刚绑定成功，
         * 此时 unlink 会删掉对方的监听点（手册 D 同源问题）。 */
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    if ((mode > 0 && chmod(path, (mode_t)mode) != 0) ||
        listen(fd, backlog > 0 ? backlog : 1) != 0) {
        int saved = errno;
        close(fd);
        unlink(path);
        errno = saved;
        return -1;
    }
    return fd;
}

/* 连接装配：timeout_ms<0 阻塞 connect，>=0 走 sup_conn_wait 超时机制。 */
int sup_uds_conn(const char *path, int timeout_ms)
{
    struct sockaddr_un addr;
    int fd, rc;

    if (sup_uds_fill(path, &addr) != 0)
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (timeout_ms < 0)
        rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    else
        rc = sup_conn_wait(fd, (struct sockaddr *)&addr, sizeof(addr), timeout_ms);
    if (rc != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}
#endif /* _WIN32 */

#ifdef _WIN32
/* ---- WSA 初始化（幂等）：Windows 专有，POSIX 无需且不暴露 ---- */
static int sup_net_up(void)
{
    static WSADATA wsa;
    static int done = 0;

    if (!done) {
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
            return -1;
        done = 1;
    }
    return 0;
}

/* ---- 端点解析权威：host:port → addrinfo（passive 决定 AI_PASSIVE） ---- */
static int win_resolve(const char *ep, int passive, struct addrinfo **res)
{
    char host[128], port[16];
    struct addrinfo hints;

    if (sup_net_up() != 0)
        return -1;
    if (sup_ep_split(ep, host, sizeof(host), port, sizeof(port)) != 0)
        return -1;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    if (getaddrinfo(host, port, &hints, res) != 0 || !*res)
        return -1;
    return 0;
}

/* ---- TCP 连接装配：ep → 已连接 fd（timeout_ms < 0 用阻塞 connect） ---- */
int sup_tcp_conn(const char *ep, int timeout_ms)
{
    struct addrinfo *res = NULL;
    int fd, rc;

    if (win_resolve(ep, 0, &res) != 0)
        return -1;
    fd = (int)socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }
    if (timeout_ms < 0)
        rc = connect(fd, res->ai_addr, (socklen_t)res->ai_addrlen);
    else
        rc = sup_conn_wait(fd, res->ai_addr, (socklen_t)res->ai_addrlen,
                           timeout_ms);
    freeaddrinfo(res);
    if (rc != 0) {
        closesocket(fd);
        return -1;
    }
    return fd;
}

/* ---- TCP 监听装配：ep → 已 listen fd（SO_REUSEADDR + backlog 4） ---- */
int sup_tcp_bind(const char *ep)
{
    struct addrinfo *res = NULL;
    BOOL reuse = TRUE;
    int fd;

    if (win_resolve(ep, 1, &res) != 0)
        return -1;
    fd = (int)socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (char *)&reuse, sizeof(reuse));
    if (bind(fd, res->ai_addr, (socklen_t)res->ai_addrlen) != 0 ||
        listen(fd, 4) != 0) {
        closesocket(fd);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int probe_tcp(const char *ep)
{
    int fd = sup_tcp_conn(ep, SUP_PROBE_TIMEOUT_MS);

    if (fd < 0)
        return -1;
    closesocket(fd);
    return 0;
}
#else
static int probe_unix(const char *path)
{
    int fd = sup_uds_conn(path, SUP_PROBE_TIMEOUT_MS);

    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

/* TCP 回环探活（与 probe_unix 同构；主机恒 127.0.0.1，直构 sockaddr_in） */
static int probe_tcp(const char *ep)
{
    char host[128], port[16];
    struct sockaddr_in sa;
    int fd, rc;

    if (sup_ep_split(ep, host, sizeof(host), port, sizeof(port)) != 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)strtol(port, NULL, 10));
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1)
        return -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    rc = sup_conn_wait(fd, (const struct sockaddr *)&sa, sizeof(sa),
                       SUP_PROBE_TIMEOUT_MS);
    close(fd);
    return rc;
}
#endif

/* ---- sock 可达性判据：无登记端点返回 -1（调用方须走进程存活腿）；
 *      "tcp:<port>" 前缀归一化为回环 TCP 探活（外部进程声明端点） ---- */
int sup_probe_sock(const char *sock)
{
    char norm[64];
    int tcp = 0;

    if (!sock || sock[0] == '\0')
        return -1;
    if (strncmp(sock, "tcp:", 4) == 0) {
        snprintf(norm, sizeof(norm), "127.0.0.1:%s", sock + 4);
        sock = norm;
        tcp = 1;
    }
#ifdef _WIN32
    (void)tcp;
    return probe_tcp(sock);
#else
    return tcp ? probe_tcp(sock) : probe_unix(sock);
#endif
}
