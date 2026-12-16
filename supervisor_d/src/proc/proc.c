// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file proc.c
 * @brief 进程域：reap / 指数退避 / 调谐 / 假死探测 / 按需激活 / 收摊。
 *
 * 派生（POSIX fork/exec 与 Windows CreateProcess、输出路由、环境隔离）在
 * proc_spawn.c；输出泵本身在 out_pump.c。本件只持生命周期与调谐。
 * reap：waitpid(WNOHANG) / WaitForSingleObject(0) 收割死因写入
 *       last_death（V13.1 判据）；CORE 死进 BACKOFF，AUX 死回 STOPPED
 *       （仅 activate 复活）。A-9：BACKOFF/WAIT 到期由 sup_next_wake_ms
 *       提前唤醒主循环；AIRY_SUPERVISOR_NO_RESPAWN=1 时转 FAILED 不重建。
 * 调谐：sup_reconcile 每周期比对期望态与实际态；连败超限转 FAILED 并
 *       显式告警，不再自动重启（V13.3 防风暴）；复位 FAILED 的唯一
 *       入口是 sup_activate 显式激活。
 * 探测：双层判定之第二层（sup_health_tick）——进程存活由 reap 层判定，
 *       本层对已存活进程做 sock 可达性探测（机制委托 net.c 的
 *       sup_probe_sock，非阻塞 connect，500ms 超时），STARTING→RUNNING
 *       迁移以此佐证；连续 liveness_ticks 个周期不可达判定假死并强杀，
 *       交由 reap 记录死因进入退避。sock 为空者（Windows 无登记端点的
 *       maths）仅进程存活判定。
 */

#include "supervisor_d_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifndef _WIN32
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* 单调毫秒：全户计时唯一钟（墙钟只用于日志时间戳） */
long long sup_now_ms(void)
{
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

/* 墙钟毫秒：仅日志时间戳使用（调谐计时一律走 sup_now_ms 单调钟） */
static long long wall_ms(void)
{
#ifdef _WIN32
    FILETIME ft;
    ULARGE_INTEGER u;
    GetSystemTimeAsFileTime(&ft);
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (long long)(u.QuadPart / 10000ULL) - 11644473600000LL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

void sup_log(const char *level, const char *fmt, ...)
{
    long long ms = wall_ms();
    time_t sec = (time_t)(ms / 1000);
    struct tm tmv;
    char tsbuf[32];
#ifdef _WIN32
    localtime_s(&tmv, &sec);
#else
    localtime_r(&sec, &tmv);
#endif
    strftime(tsbuf, sizeof(tsbuf), "%Y-%m-%dT%H:%M:%S", &tmv);
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s.%03lld [%s] supervisor_d: ", tsbuf, ms % 1000, level);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

void sup_proc_reap(sup_ctx_t *ctx)
{
    for (int i = 0; i < ctx->count; i++) {
        sup_proc_t *p = &ctx->procs[i];
        if (p->pid == SUP_PID_INVALID)
            continue;
        char cause[96];
#ifdef _WIN32
        DWORD code = 0;
        if (WaitForSingleObject(p->pid, 0) != WAIT_OBJECT_0)
            continue;
        if (!GetExitCodeProcess(p->pid, &code))
            snprintf(cause, sizeof(cause), "reap-error=%lu", GetLastError());
        else
            snprintf(cause, sizeof(cause), "exit=%lu", (unsigned long)code);
        CloseHandle(p->pid);
#else
        int st = 0;
        pid_t r = waitpid(p->pid, &st, WNOHANG);
        if (r == 0)
            continue; /* 仍在运行 */
        if (r < 0) {
            if (errno == EINTR)
                continue;
            snprintf(cause, sizeof(cause), "wait-error=%d", errno);
        } else if (WIFEXITED(st)) {
            snprintf(cause, sizeof(cause), "exit=%d", WEXITSTATUS(st));
        } else if (WIFSIGNALED(st)) {
            snprintf(cause, sizeof(cause), "signal=%d", WTERMSIG(st));
        } else {
            snprintf(cause, sizeof(cause), "status=0x%x", st);
        }
#endif
        p->pid = SUP_PID_INVALID;
        p->fail_count++;
        snprintf(p->last_death, sizeof(p->last_death), "%s", cause);
        sup_log("WARN", "%s died: %s (fail=%d)", p->name, cause, p->fail_count);
        if (p->role == SUP_ROLE_CORE) {
            if (ctx->no_respawn) {
                /* A-9 回退开关：只留死因，不自动重建；显式 activate 仍可复活 */
                p->state = SUP_ST_FAILED;
                sup_log("WARN", "%s respawn disabled by AIRY_SUPERVISOR_NO_RESPAWN",
                        p->name);
            } else {
                p->state = SUP_ST_BACKOFF;
                p->next_ms = sup_now_ms() + sup_backoff_ms(ctx, p);
            }
        } else {
            p->state = SUP_ST_STOPPED; /* AUX 死不自动复活 */
        }
    }
}

long long sup_backoff_ms(const sup_ctx_t *ctx, const sup_proc_t *p)
{
    long long ms = ctx->backoff_base_ms;
    for (int i = 1; i < p->fail_count && ms < ctx->backoff_max_ms; i++)
        ms *= 2;
    return ms < ctx->backoff_max_ms ? ms : ctx->backoff_max_ms;
}

static void spawn_or_backoff(sup_ctx_t *ctx, sup_proc_t *p, long long now)
{
    int rc = sup_proc_spawn(ctx, p);

    if (rc == SUP_SPAWN_OK)
        return;
    if (rc == SUP_SPAWN_DEFER) {
        /* WAIT 不是故障：内存回来之前只重判、不重派生，连败计数不增长 */
        p->state = SUP_ST_WAIT;
        p->next_ms = now + ctx->admit_retry_ms;
        return;
    }
    p->state = SUP_ST_BACKOFF;
    p->next_ms = now + sup_backoff_ms(ctx, p);
}

void sup_reconcile(sup_ctx_t *ctx)
{
    long long now = sup_now_ms();
    sup_proc_reap(ctx);
    for (int i = 0; i < ctx->count; i++) {
        sup_proc_t *p = &ctx->procs[i];
        if (p->role != SUP_ROLE_CORE)
            continue; /* AUX 仅 activate 拉起 */
        switch (p->state) {
        case SUP_ST_STOPPED:
            spawn_or_backoff(ctx, p, now);
            break;
        case SUP_ST_BACKOFF:
            if (now >= p->next_ms) {
                if (p->fail_count >= ctx->max_attempts) {
                    p->state = SUP_ST_FAILED;
                    sup_log("ERROR",
                            "%s FAILED after %d attempts, manual activate; out: %s/%s.out",
                            p->name, p->fail_count, ctx->log_dir, p->name);
                } else {
                    sup_log("INFO", "%s respawn after %lldms backoff (fail=%d)",
                            p->name, p->next_ms - now, p->fail_count);
                    spawn_or_backoff(ctx, p, now);
                }
            }
            break;
        case SUP_ST_WAIT:
            if (now >= p->next_ms)
                spawn_or_backoff(ctx, p, now);
            break;
        case SUP_ST_STARTING:
        case SUP_ST_RUNNING:
            sup_health_tick(ctx, p);
            break;
        default:
            break; /* FAILED：等待显式 activate 复位 */
        }
    }
}

/* A-9：下一个待办时刻——取所有 CORE 在 BACKOFF/WAIT 态的到期时间最小值，
 * 上界为常规 tick。主循环据此缩短 poll 超时，使 TERM 单守护后的重建
 * 不再被整拍对齐拖到 2×tick。 */
long long sup_next_wake_ms(const sup_ctx_t *ctx)
{
    long long now = sup_now_ms();
    long long wake = ctx->tick_ms;
    for (int i = 0; i < ctx->count; i++) {
        const sup_proc_t *p = &ctx->procs[i];
        if (p->role != SUP_ROLE_CORE)
            continue;
        if (p->state != SUP_ST_BACKOFF && p->state != SUP_ST_WAIT)
            continue;
        long long d = p->next_ms - now;
        if (d < 0)
            d = 0;
        if (d < wake)
            wake = d;
    }
    return wake < 1 ? 1 : wake;
}

int sup_activate(sup_ctx_t *ctx, const char *name)
{
    int i = sup_proc_find(ctx, name);
    if (i < 0) {
        sup_log("WARN", "activate: unknown daemon '%s'", name ? name : "");
        return -1;
    }
    sup_proc_t *p = &ctx->procs[i];
    if (p->pid != SUP_PID_INVALID)
        return 0; /* 幂等：已在运行 */
    p->fail_count = 0; /* FAILED 复位唯一入口 */
    p->state = SUP_ST_STOPPED;
    long long now = sup_now_ms();
    spawn_or_backoff(ctx, p, now);
    return p->state == SUP_ST_STARTING ? 0 : -1;
}

void sup_shutdown_all(sup_ctx_t *ctx)
{
    sup_log("INFO", "shutdown: stopping %d daemons", ctx->count);
    for (int i = 0; i < ctx->count; i++) {
        sup_proc_t *p = &ctx->procs[i];
        if (p->pid == SUP_PID_INVALID)
            continue;
#ifdef _WIN32
        TerminateProcess(p->pid, 0); /* Windows 无优雅信号等价物 */
#else
        kill(p->pid, SIGTERM);
#endif
    }
    long long deadline = sup_now_ms() + SUP_TERM_GRACE_MS;
    for (;;) {
        int live = 0;
        for (int i = 0; i < ctx->count; i++) {
            sup_proc_t *p = &ctx->procs[i];
            if (p->pid == SUP_PID_INVALID)
                continue;
#ifdef _WIN32
            if (WaitForSingleObject(p->pid, 0) == WAIT_OBJECT_0) {
                CloseHandle(p->pid);
                p->pid = SUP_PID_INVALID;
            } else {
                live++;
            }
#else
            int st = 0;
            pid_t r = waitpid((pid_t)p->pid, &st, WNOHANG);
            if (r == (pid_t)p->pid || (r < 0 && errno == ECHILD))
                p->pid = SUP_PID_INVALID; /* 死透即收割，宽限提前结束 */
            else
                live++;
#endif
        }
        if (live == 0 || sup_now_ms() >= deadline)
            break;
#ifdef _WIN32
        Sleep(100);
#else
        struct timespec ts = {0, 100 * 1000 * 1000};
        nanosleep(&ts, NULL);
#endif
    }
    for (int i = 0; i < ctx->count; i++) {
        sup_proc_t *p = &ctx->procs[i];
        if (p->pid == SUP_PID_INVALID)
            continue;
        sup_log("WARN", "%s grace timeout, kill", p->name);
#ifdef _WIN32
        TerminateProcess(p->pid, 1);
        CloseHandle(p->pid);
        p->pid = SUP_PID_INVALID;
#else
        kill(p->pid, SIGKILL);
#endif
    }
#ifndef _WIN32
    for (int i = 0; i < ctx->count; i++) { /* 收割 KILL 尸体 */
        sup_proc_t *p = &ctx->procs[i];
        if (p->pid == SUP_PID_INVALID)
            continue;
        int st;
        while (waitpid(p->pid, &st, 0) < 0 && errno == EINTR)
            ;
        p->pid = SUP_PID_INVALID;
    }
#endif
    sup_log("INFO", "shutdown complete");
}

static int pid_alive(long pid)
{
    if (pid <= 0)
        return 0;
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                           (DWORD)pid);
    if (!h)
        return 0;
    DWORD code = 0;
    int alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
#endif
}

int sup_pidfile_write(const sup_ctx_t *ctx)
{
    char pf[SUP_PATH_MAX];
    snprintf(pf, sizeof(pf), "%s/supervisor.pid", ctx->runtime_dir);
    FILE *f = fopen(pf, "r");
    if (f) {
        char line[64];
        if (fgets(line, sizeof(line), f)) {
            char *end = NULL;
            long old = strtol(line, &end, 10);
            if (end != line && pid_alive(old)) {
                fclose(f);
                return -1; /* 已有实例（唯一启动路径判据） */
            }
        }
        fclose(f);
    }
    f = fopen(pf, "w");
    if (!f)
        return -1;
    fprintf(f, "%ld\n", (long)getpid());
    fclose(f);
    return 0;
}

void sup_pidfile_clear(const sup_ctx_t *ctx)
{
    char pf[SUP_PATH_MAX];
    snprintf(pf, sizeof(pf), "%s/supervisor.pid", ctx->runtime_dir);
    remove(pf);
}

void sup_health_tick(sup_ctx_t *ctx, sup_proc_t *p)
{
    if (p->pid == SUP_PID_INVALID)
        return; /* 死亡由 reap 层收割 */
    if (p->sock[0] == '\0') { /* 仅进程存活腿（Windows maths） */
        if (p->state == SUP_ST_STARTING) {
            p->state = SUP_ST_RUNNING;
            p->fail_count = 0;
        }
        return;
    }
    if (sup_probe_sock(p->sock) == 0) {
        if (p->state != SUP_ST_RUNNING)
            sup_log("INFO", "%s healthy (sock=%s)", p->name, p->sock);
        p->state = SUP_ST_RUNNING;
        p->dead_ticks = 0;
        p->fail_count = 0;
        return;
    }
    /* 启动宽限：自托管模型（llama.cpp）要先把权重读入内存才监听端口，
     * 期间探活必然失败。宽限窗口内不累计假死，否则 15s 就被 SIGKILL，
     * 大模型永远起不来。窗口过后恢复正常假死判定。 */
    if (p->ready_until > 0 && sup_now_ms() < p->ready_until) {
        if (p->state != SUP_ST_STARTING)
            p->state = SUP_ST_STARTING;
        return;
    }
    p->dead_ticks++;
    if (p->dead_ticks >= ctx->liveness_ticks) {
        sup_log("WARN", "%s liveness lost after %d ticks, kill (sock=%s)",
                p->name, p->dead_ticks, p->sock);
#ifdef _WIN32
        TerminateProcess(p->pid, 1);
#else
        kill(p->pid, SIGKILL);
#endif
        /* reap 下轮收割记录死因并转退避 */
    }
}
