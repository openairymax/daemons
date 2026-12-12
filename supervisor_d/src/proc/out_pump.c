// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file out_pump.c
 * @brief A-5 输出泵：子进程 stdout/stderr 汇聚，首个字节到达才建 .out。
 *
 * 旧实现由子进程在 exec/CreateProcess 前预开 <name>.out，无任何输出的
 * daemon 也会留下 0 字节文件——审计面上「有日志」与「无输出」不可区分，
 * 且一点日志噪声就永久留痕。改为父进程建管道、子进程把写端接到
 * STDOUT/STDERR，单一 pump 线程汇聚全部读端，首个字节到达时才打开
 * <name>.out 并持续落盘，EOF 即关档回收槽位。AIRY_PREOPEN_OUT=1 回退旧
 * 预开行为（排障与兼容）。
 *
 * 两端同源：判据（首个字节才建文件）在 POSIX 与 Windows 上完全一致，
 * 因此 A-5 可在两平台判红。差异只在等待机制——POSIX 用 poll 等可读，
 * Windows 用 WaitForMultipleObjects 等管道有数据/断开，读前一律
 * PeekNamedPipe 探字节数，避免在同步管道上阻塞而拖住挂锁的主线程。
 *
 * 并发模型：pump 线程与主线程（add/stop）共享槽位，全部经锁串行；事件
 * 循环先在锁内抄一份句柄集合再等，醒后按槽位下标而非等待返回的句柄读
 * 当前槽位，故槽位被新一代接管不会误读无关管道。单轮落盘上限
 * SUP_PUMP_BURST，防止高产 daemon 长期占锁。
 */

#include "supervisor_d_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

#define SUP_PUMP_BUF 4096
#define SUP_PUMP_BURST (256 * 1024)

int sup_preopen_env(void)
{
    const char *v = getenv("AIRY_PREOPEN_OUT");
    return v && v[0] == '1' && v[1] == '\0';
}

#ifdef _WIN32

static void wpump_close(sup_pump_t *pm, int slot)
{
    if (pm->fp[slot]) {
        fclose(pm->fp[slot]);
        pm->fp[slot] = NULL;
    }
    if (pm->rd[slot]) {
        CloseHandle(pm->rd[slot]);
        pm->rd[slot] = NULL;
    }
}

/* 锁内：把一个槽位读到断开/无更多字节。返回本次落盘字节数。
 * PeekNamedPipe 先探可用字节：同步管道上的 ReadFile 会阻塞等数据，而调用
 * 时持锁，一旦阻塞即让 add/stop 无法推进。探到 0 字节即无事可做。
 * 写端全关后 PeekNamedPipe 失败（ERROR_BROKEN_PIPE），此处即 EOF。 */
static long wpump_drain(sup_pump_t *pm, int slot)
{
    char buf[SUP_PUMP_BUF];
    long total = 0;
    while (pm->rd[slot] && total < SUP_PUMP_BURST) {
        DWORD avail = 0, got = 0;
        if (!PeekNamedPipe(pm->rd[slot], NULL, 0, NULL, &avail, NULL)) {
            wpump_close(pm, slot);
            break;
        }
        if (avail == 0)
            break;
        DWORD want = avail < (DWORD)sizeof(buf) ? avail : (DWORD)sizeof(buf);
        if (!ReadFile(pm->rd[slot], buf, want, &got, NULL) || got == 0) {
            wpump_close(pm, slot);
            break;
        }
        if (!pm->fp[slot] && pm->out[slot][0] != '\0')
            pm->fp[slot] = fopen(pm->out[slot], "ab");
        if (pm->fp[slot]) {
            size_t w = fwrite(buf, 1, (size_t)got, pm->fp[slot]);
            if (w != (size_t)got || fflush(pm->fp[slot]) != 0) {
                fclose(pm->fp[slot]);
                pm->fp[slot] = NULL; /* 落盘失败：关档丢本块，下轮重试建文件 */
            }
        }
        total += (long)got;
    }
    return total;
}

static DWORD WINAPI wpump_main(LPVOID arg)
{
    sup_ctx_t *ctx = (sup_ctx_t *)arg;
    sup_pump_t *pm = &ctx->pump;
    HANDLE h[SUP_MAX_DAEMONS + 1];
    int slot_of[SUP_MAX_DAEMONS + 1];

    for (;;) {
        int n = 0;
        EnterCriticalSection(&pm->lock);
        int stop = pm->stop;
        h[0] = pm->wake; /* 自动重置事件：新槽接管与收摊都靠它唤醒 */
        slot_of[0] = -1;
        n = 1;
        for (int i = 0; i < SUP_MAX_DAEMONS; i++) {
            if (!pm->rd[i])
                continue;
            h[n] = pm->rd[i];
            slot_of[n] = i;
            n++;
        }
        if (stop) { /* 收摊：先读空全部槽位再退，避免丢尾部日志 */
            for (int i = 0; i < SUP_MAX_DAEMONS; i++)
                while (pm->rd[i] && wpump_drain(pm, i) >= SUP_PUMP_BURST)
                    ;
            LeaveCriticalSection(&pm->lock);
            break;
        }
        LeaveCriticalSection(&pm->lock);

        DWORD rc = WaitForMultipleObjects((DWORD)n, h, FALSE, 200);
        if (rc == WAIT_TIMEOUT || rc == WAIT_FAILED)
            continue;

        EnterCriticalSection(&pm->lock);
        int k = (int)(rc - WAIT_OBJECT_0);
        int slot = (k >= 0 && k < n) ? slot_of[k] : -1;
        if (slot >= 0 && slot < SUP_MAX_DAEMONS && pm->rd[slot])
            wpump_drain(pm, slot);
        LeaveCriticalSection(&pm->lock);
    }
    return 0;
}

int sup_pump_start(sup_ctx_t *ctx)
{
    sup_pump_t *pm = &ctx->pump;

    if (pm->running)
        return 0;
    for (int i = 0; i < SUP_MAX_DAEMONS; i++) {
        pm->rd[i] = NULL;
        pm->fp[i] = NULL;
        pm->out[i][0] = '\0';
    }
    pm->stop = 0;
    pm->wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!pm->wake)
        return -1;
    InitializeCriticalSection(&pm->lock);
    pm->running = 1; /* 先置位：线程首轮读 stop 需要看到已就绪 */
    pm->tid = CreateThread(NULL, 0, wpump_main, ctx, 0, NULL);
    if (!pm->tid) {
        pm->running = 0;
        DeleteCriticalSection(&pm->lock);
        CloseHandle(pm->wake);
        pm->wake = NULL;
        return -1;
    }
    return 0;
}

void sup_pump_stop(sup_ctx_t *ctx)
{
    sup_pump_t *pm = &ctx->pump;

    if (!pm->running)
        return;
    EnterCriticalSection(&pm->lock);
    pm->stop = 1;
    LeaveCriticalSection(&pm->lock);
    SetEvent(pm->wake);
    WaitForSingleObject(pm->tid, INFINITE);
    CloseHandle(pm->tid);
    for (int i = 0; i < SUP_MAX_DAEMONS; i++)
        wpump_close(pm, i);
    CloseHandle(pm->wake);
    pm->wake = NULL;
    DeleteCriticalSection(&pm->lock);
    pm->stop = 0;
    pm->running = 0;
}

int sup_pump_add(sup_ctx_t *ctx, int slot, HANDLE rd, const char *out)
{
    sup_pump_t *pm = &ctx->pump;

    if (!pm->running || slot < 0 || slot >= SUP_MAX_DAEMONS || !rd)
        return -1;
    EnterCriticalSection(&pm->lock);
    /* 同槽新一代接管：先读空上一代残留（其 pid 已收割，写端通常已关） */
    while (pm->rd[slot] && wpump_drain(pm, slot) >= SUP_PUMP_BURST)
        ;
    wpump_close(pm, slot);
    pm->rd[slot] = rd;
    snprintf(pm->out[slot], SUP_PATH_MAX, "%s", out ? out : "");
    LeaveCriticalSection(&pm->lock);
    SetEvent(pm->wake);
    return 0;
}

#else /* POSIX */

static void pump_close_slot(sup_pump_t *pm, int slot)
{
    if (pm->fp[slot]) {
        fclose(pm->fp[slot]);
        pm->fp[slot] = NULL;
    }
    if (pm->rfd[slot] >= 0) {
        close(pm->rfd[slot]);
        pm->rfd[slot] = -1;
    }
}

/* 锁内：把一个槽位读到 EAGAIN/EOF/错误。返回本次落盘字节数。 */
static long pump_drain(sup_pump_t *pm, int slot)
{
    char buf[SUP_PUMP_BUF];
    long total = 0;
    while (pm->rfd[slot] >= 0 && total < SUP_PUMP_BURST) {
        ssize_t n = read(pm->rfd[slot], buf, sizeof(buf));
        if (n > 0) {
            if (!pm->fp[slot] && pm->out[slot][0] != '\0')
                pm->fp[slot] = fopen(pm->out[slot], "a");
            if (pm->fp[slot]) {
                size_t w = fwrite(buf, 1, (size_t)n, pm->fp[slot]);
                if (w != (size_t)n) { /* 落盘失败：关档丢本块，下轮重试建文件 */
                    fclose(pm->fp[slot]);
                    pm->fp[slot] = NULL;
                } else if (fflush(pm->fp[slot]) != 0) {
                    fclose(pm->fp[slot]);
                    pm->fp[slot] = NULL;
                }
            }
            total += (long)n;
            continue;
        }
        if (n == 0) { /* EOF：子进程及其后代均已关闭写端 */
            pump_close_slot(pm, slot);
            break;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
        pump_close_slot(pm, slot);
        break;
    }
    return total;
}

static void pump_wakeup(const sup_pump_t *pm)
{
    if (pm->wake[1] >= 0) {
        char c = 1;
        ssize_t ignore = write(pm->wake[1], &c, 1);
        (void)ignore;
    }
}

static void pump_clear_wake(sup_pump_t *pm)
{
    char buf[64];
    while (pm->wake[0] >= 0 && read(pm->wake[0], buf, sizeof(buf)) > 0)
        ;
}

static void *pump_main(void *arg)
{
    sup_ctx_t *ctx = (sup_ctx_t *)arg;
    sup_pump_t *pm = &ctx->pump;
    struct pollfd pfd[SUP_MAX_DAEMONS + 1];
    int slot_of[SUP_MAX_DAEMONS + 1];

    for (;;) {
        int n = 0, stop = 0;
        pthread_mutex_lock(&pm->lock);
        stop = pm->stop;
        pfd[0].fd = pm->wake[0];
        pfd[0].events = POLLIN;
        pfd[0].revents = 0;
        slot_of[0] = -1;
        n = 1;
        for (int i = 0; i < SUP_MAX_DAEMONS; i++) {
            if (pm->rfd[i] < 0)
                continue;
            pfd[n].fd = pm->rfd[i];
            pfd[n].events = POLLIN;
            pfd[n].revents = 0;
            slot_of[n] = i;
            n++;
        }
        if (stop) { /* 收摊：先读空全部槽位再退，避免丢尾部日志 */
            for (int i = 0; i < SUP_MAX_DAEMONS; i++)
                while (pm->rfd[i] >= 0 && pump_drain(pm, i) >= SUP_PUMP_BURST)
                    ;
            pthread_mutex_unlock(&pm->lock);
            break;
        }
        pthread_mutex_unlock(&pm->lock);

        int rc = poll(pfd, (nfds_t)n, 200);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            continue;

        pthread_mutex_lock(&pm->lock);
        if (pfd[0].revents & POLLIN)
            pump_clear_wake(pm);
        for (int k = 1; k < n; k++) {
            if (!(pfd[k].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
                continue;
            int slot = slot_of[k];
            if (slot < 0 || slot >= SUP_MAX_DAEMONS || pm->rfd[slot] < 0)
                continue;
            pump_drain(pm, slot);
        }
        pthread_mutex_unlock(&pm->lock);
    }
    return NULL;
}

int sup_pump_start(sup_ctx_t *ctx)
{
    sup_pump_t *pm = &ctx->pump;

    if (pm->running)
        return 0;
    for (int i = 0; i < SUP_MAX_DAEMONS; i++) {
        pm->rfd[i] = -1;
        pm->fp[i] = NULL;
        pm->out[i][0] = '\0';
    }
    pm->wake[0] = pm->wake[1] = -1;
    pm->stop = 0;
    if (pipe(pm->wake) != 0)
        return -1;
    for (int i = 0; i < 2; i++) {
        fcntl(pm->wake[i], F_SETFL, fcntl(pm->wake[i], F_GETFL, 0) | O_NONBLOCK);
        fcntl(pm->wake[i], F_SETFD, FD_CLOEXEC);
    }
    if (pthread_mutex_init(&pm->lock, NULL) != 0) {
        close(pm->wake[0]);
        close(pm->wake[1]);
        pm->wake[0] = pm->wake[1] = -1;
        return -1;
    }
    pm->running = 1; /* 先置位：线程首轮读 stop 需要看到已就绪 */
    if (pthread_create(&pm->tid, NULL, pump_main, ctx) != 0) {
        pm->running = 0;
        pthread_mutex_destroy(&pm->lock);
        close(pm->wake[0]);
        close(pm->wake[1]);
        pm->wake[0] = pm->wake[1] = -1;
        return -1;
    }
    return 0;
}

void sup_pump_stop(sup_ctx_t *ctx)
{
    sup_pump_t *pm = &ctx->pump;

    if (!pm->running)
        return;
    pthread_mutex_lock(&pm->lock);
    pm->stop = 1;
    pthread_mutex_unlock(&pm->lock);
    pump_wakeup(pm);
    pthread_join(pm->tid, NULL);
    for (int i = 0; i < SUP_MAX_DAEMONS; i++)
        pump_close_slot(pm, i);
    close(pm->wake[0]);
    close(pm->wake[1]);
    pm->wake[0] = pm->wake[1] = -1;
    pthread_mutex_destroy(&pm->lock);
    pm->stop = 0;
    pm->running = 0;
}

int sup_pump_add(sup_ctx_t *ctx, int slot, int rfd, const char *out)
{
    sup_pump_t *pm = &ctx->pump;

    if (!pm->running || slot < 0 || slot >= SUP_MAX_DAEMONS || rfd < 0)
        return -1;
    fcntl(rfd, F_SETFL, fcntl(rfd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(rfd, F_SETFD, FD_CLOEXEC);
    pthread_mutex_lock(&pm->lock);
    /* 同槽新一代接管：先读空上一代残留（其 pid 已收割，写端通常已关） */
    while (pm->rfd[slot] >= 0 && pump_drain(pm, slot) >= SUP_PUMP_BURST)
        ;
    pump_close_slot(pm, slot);
    pm->rfd[slot] = rfd;
    snprintf(pm->out[slot], SUP_PATH_MAX, "%s", out ? out : "");
    pthread_mutex_unlock(&pm->lock);
    pump_wakeup(pm);
    return 0;
}

#endif /* _WIN32 */
