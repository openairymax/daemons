// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file proc_spawn.c
 * @brief 派生域：POSIX fork/exec 与 Windows CreateProcess、输出路由与环境隔离。
 *
 * spawn：POSIX fork/exec + setsid + PR_SET_PDEATHSIG（防孤儿）+ 输出经
 *        pipe 交给 pump 线程惰性落盘到 $AIRY_HOME/logs/<name>.out（首个
 *        字节才建文件，A-5；AIRY_PREOPEN_OUT=1 回退预开）；Windows
 *        (CREATE_SUSPENDED) + Job Object KILL_ON_JOB_CLOSE，输出同样经
 *        管道交 out_pump.c 的 pump（判据两端一致）。
 *        POSIX 子进程分支先做 LD_ 与 DYLD_ 前缀变量清洗（隔离格）：宿主注入的
 *        LD_LIBRARY_PATH / LD_PRELOAD / LD_AUDIT 与 macOS 的
 *        DYLD_LIBRARY_PATH / DYLD_FRAMEWORK_PATH / DYLD_INSERT_LIBRARIES
 *        一律不继承，仅当画像声明 AIRYRT_LAUNCH_KEEPENV_<NAME> 显式列出时保留。
 * 准入：sup_proc_spawn 先向 sup_admit_room 询问内存准入，仅明确放行时
 *       才派生；装不下或无判定一律 DEFER，不计连败。
 */

#include "sup_proc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

#define SUP_ARGV_MAX 64

#ifdef _WIN32
static HANDLE g_job = NULL;

int sup_proc_job_init(void)
{
    g_job = CreateJobObjectA(NULL, "airymaxrt-supervisor");
    if (!g_job)
        return -1;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof(li));
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li,
                                 sizeof(li))) {
        CloseHandle(g_job);
        g_job = NULL;
        return -1;
    }
    return 0;
}
#endif

#ifdef _WIN32
static void open_win_log(sup_ctx_t *ctx, sup_proc_t *p, SECURITY_ATTRIBUTES *sa,
                         STARTUPINFOA *si)
{
    char out[SUP_PATH_MAX];
    snprintf(out, sizeof(out), "%s\\%s.out", ctx->log_dir, p->name);
    HANDLE h = CreateFileA(out, FILE_APPEND_DATA, FILE_SHARE_READ, sa,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    si->dwFlags = STARTF_USESTDHANDLES;
    si->hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si->hStdOutput = h;
    si->hStdError = h;
}

/* 输出路由（两平台同判据）：能走泵就走泵——首个字节才建 .out，无输出
 * daemon 不留 0 字节文件；泵未起或 AIRY_PREOPEN_OUT=1 时回退预开。
 * 任一环节失败都退回预开：丢隔离好过丢日志。 */
static int win_route(sup_ctx_t *ctx, sup_proc_t *p, int routed, HANDLE *rd,
                     HANDLE *wr, STARTUPINFOA *si, SECURITY_ATTRIBUTES *sa)
{
    *rd = *wr = NULL;
    if (routed) {
        if (!CreatePipe(rd, wr, sa, 0)) {
            sup_log("WARN", "%s pipe failed: %lu, preopen fallback", p->name,
                    GetLastError());
        } else if (!SetHandleInformation(*rd, HANDLE_FLAG_INHERIT, 0)) {
            CloseHandle(*rd);
            CloseHandle(*wr);
            *rd = *wr = NULL;
        } else {
            si->dwFlags = STARTF_USESTDHANDLES;
            si->hStdInput = GetStdHandle(STD_INPUT_HANDLE);
            si->hStdOutput = *wr;
            si->hStdError = *wr;
            return 1;
        }
    }
    open_win_log(ctx, p, sa, si);
    return 0;
}

static int spawn_win(sup_ctx_t *ctx, sup_proc_t *p, int slot)
{
    char cmd[SUP_ARGS_MAX + SUP_PATH_MAX];
    if (p->args[0])
        snprintf(cmd, sizeof(cmd), "\"%s\" %s", p->bin, p->args);
    else
        snprintf(cmd, sizeof(cmd), "\"%s\"", p->bin);

    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));

    int routed = (!sup_preopen_env() && ctx->pump.running) ? 1 : 0;
    HANDLE rd = NULL, wr = NULL;
    routed = win_route(ctx, p, routed, &rd, &wr, &si, &sa);

    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si,
                        &pi)) {
        if (routed) {
            CloseHandle(rd);
            CloseHandle(wr);
        }
        sup_log("ERROR", "spawn %s failed: %lu", p->name, GetLastError());
        return -1;
    }
    if (routed) {
        CloseHandle(wr); /* 写端仅子进程持有，父端不留则永无 EOF */
        char out[SUP_PATH_MAX];
        snprintf(out, sizeof(out), "%s\\%s.out", ctx->log_dir, p->name);
        if (sup_pump_add(&ctx->pump, slot, rd, out) != 0) {
            CloseHandle(rd);
            sup_log("WARN", "%s pump attach failed, output dropped", p->name);
        }
    } else if (si.hStdOutput && (si.dwFlags & STARTF_USESTDHANDLES)) {
        CloseHandle(si.hStdOutput);
    }
    if (g_job && !AssignProcessToJobObject(g_job, pi.hProcess))
        sup_log("WARN", "%s job attach failed: %lu", p->name, GetLastError());
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p->pid = pi.hProcess;
    sup_log("INFO", "spawn %s pid=%lu attempt=%d", p->name,
            (unsigned long)(uintptr_t)p->pid, p->fail_count + 1);
    return 0;
}
#else
static int env_keep(const char *list, const char *var)
{
    size_t n = strlen(var);
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        const char *e = p;
        while (*e && *e != ' ' && *e != '\t')
            e++;
        if ((size_t)(e - p) == n && strncmp(p, var, n) == 0)
            return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}

void sup_env_scrub(const sup_proc_t *p)
{
    static const char *const dyn[] = {
        "LD_LIBRARY_PATH", "LD_PRELOAD", "LD_AUDIT",
#if AIRY_PLATFORM_MACOS
        /* dyld 用独立变量注入；Linux 的 LD_* 在 macOS 上无效果，二者都要清。 */
        "DYLD_LIBRARY_PATH", "DYLD_FRAMEWORK_PATH", "DYLD_INSERT_LIBRARIES",
#endif
    };
    for (size_t i = 0; i < sizeof(dyn) / sizeof(dyn[0]); i++) {
        if (!getenv(dyn[i]))
            continue;
        if (p && env_keep(p->keepenv, dyn[i]))
            continue;
        unsetenv(dyn[i]);
    }
}

static int spawn_posix(sup_ctx_t *ctx, sup_proc_t *p, int slot)
{
    char *argv[SUP_ARGV_MAX];
    int argc = 0;
    argv[argc++] = p->bin;
    char argbuf[SUP_ARGS_MAX];
    snprintf(argbuf, sizeof(argbuf), "%s", p->args);
    char *save = NULL;
    for (char *tok = strtok_r(argbuf, " \t", &save); tok;
         tok = strtok_r(NULL, " \t", &save)) {
        if (argc >= SUP_ARGV_MAX - 1) {
            sup_log("ERROR", "%s args too many (cap %d)", p->name, SUP_ARGV_MAX);
            return -1;
        }
        argv[argc++] = tok;
    }
    argv[argc] = NULL;

    char out[SUP_PATH_MAX];
    snprintf(out, sizeof(out), "%s/%s.out", ctx->log_dir, p->name);

    /* A-5：优先经输出泵（惰性建文件）；泵未起或显式回退时走旧预开路径 */
    int pfd[2] = {-1, -1};
    int routed = (!sup_preopen_env() && ctx->pump.running) ? 1 : 0;
    if (routed && pipe(pfd) != 0) {
        sup_log("WARN", "%s pipe failed: %s, preopen fallback", p->name,
                strerror(errno));
        routed = 0;
    }

#ifdef __linux__
    /* PDEATHSIG race 检查仅 Linux 可用，ppid 须在 fork 前采样 */
    pid_t ppid = getpid();
#endif
    pid_t pid = fork();
    if (pid < 0) {
        if (routed) {
            close(pfd[0]);
            close(pfd[1]);
        }
        sup_log("ERROR", "fork %s: %s", p->name, strerror(errno));
        return -1;
    }
    if (pid == 0) {
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGTERM); /* 防孤儿：supervisor 死则 TERM */
        if (getppid() != ppid)
            _exit(127); /* race：父进程已先死 */
#endif
        setsid();
        /* 撤销继承自 supervisor 的忽略处置，保 shutdown 信号语义 */
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        if (routed) {
            dup2(pfd[1], STDOUT_FILENO);
            dup2(pfd[1], STDERR_FILENO);
            if (pfd[0] > STDERR_FILENO)
                close(pfd[0]);
            if (pfd[1] > STDERR_FILENO)
                close(pfd[1]);
        } else {
            int fd = open(out, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd >= 0) {
                dup2(fd, STDOUT_FILENO);
                dup2(fd, STDERR_FILENO);
                if (fd > STDERR_FILENO)
                    close(fd);
            }
        }
        sup_env_scrub(p);
        execv(p->bin, argv);
        _exit(127);
    }
    if (routed) {
        close(pfd[1]); /* 写端仅子进程持有，父端必须关，否则永无 EOF */
        if (sup_pump_add(&ctx->pump, slot, pfd[0], out) != 0) {
            close(pfd[0]);
            sup_log("WARN", "%s pump attach failed, output dropped", p->name);
        }
    }
    p->pid = pid;
    sup_log("INFO", "spawn %s pid=%d attempt=%d", p->name, (int)p->pid,
            p->fail_count + 1);
    return 0;
}
#endif

int sup_proc_spawn(sup_ctx_t *ctx, sup_proc_t *p)
{
    int rc;
    int adm;

    if (p->pid != SUP_PID_INVALID)
        return SUP_SPAWN_OK;
    /* 准入 fail-closed：只有策略明确放行（1）才派生；装不下（0）或
     * 无策略/判定不可读（-1）一律 DEFER，由调用方按 WAIT 处理，不计连败。 */
    adm = sup_admit_room(p, NULL);
    if (adm != 1) {
        if (adm < 0)
            sup_log("WARN", "%s admit: no policy -> fail-closed (defer)", p->name);
        return SUP_SPAWN_DEFER;
    }
#ifdef _WIN32
    rc = spawn_win(ctx, p, (int)(p - ctx->procs));
#else
    /* 泵槽位按 procs 下标固定（p 恒指向 ctx->procs 数组内元素） */
    rc = spawn_posix(ctx, p, (int)(p - ctx->procs));
#endif
    if (rc != 0) {
        p->fail_count++;
        return SUP_SPAWN_FAIL;
    }
    p->state = SUP_ST_STARTING;
    p->dead_ticks = 0;
    p->ready_until = sup_now_ms() + (p->ready_ms > 0 ? p->ready_ms : ctx->startup_grace_ms);
    return SUP_SPAWN_OK;
}
