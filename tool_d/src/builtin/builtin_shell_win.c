// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * builtin_shell_win.c - Windows 端 shell_run 执行实现
 *
 * 与 builtin_shell.c 的 POSIX 实现同属 shell 执行域，二者共享
 * builtin_shell_run 对外契约（超时终止、输出封顶、退出码透传）。
 * Windows 走 CreateProcess + 匿名管道，与 fork/exec 的实现差异较大，
 * 故单独成编译单元，仅在 _WIN32 下参与构建。
 */

#ifdef _WIN32

#include <windows.h>

#include "builtin/builtin_buf_internal.h"
#include "builtin/builtin_limits_internal.h"
#include "builtin/builtin_shell_internal.h"
#include "sandbox/os_sandbox.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    HANDLE rd;
    PROCESS_INFORMATION pi;
    char *buf;
    size_t cap;
    size_t len;
    int truncated;
} sh_win_t;

/* 读端不可继承：命令退出后其后代无法保持管道打开（与 POSIX 排空设计一致）。 */
static int sh_pipe(HANDLE *rd, HANDLE *wr)
{
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = NULL;
    if (!CreatePipe(rd, wr, &sa, 0))
        return -1;
    if (!SetHandleInformation(*rd, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(*rd);
        CloseHandle(*wr);
        return -1;
    }
    return 0;
}

/* 启动 cmd.exe /S /C <cmd>。成功 0；无法启动返回 1（对应 POSIX sh 127）；
 * 沙箱作业无法建立时返回 2（对应 POSIX 126），子进程终止且不运行命令。 */
static int sh_spawn(const char *cmd, const char *cwd, HANDLE wr, PROCESS_INFORMATION *pi,
                    const os_sandbox_cfg_t *sandbox, void **job)
{
    STARTUPINFOA si;
    AIRY_MEMSET(&si, 0, sizeof(si));
    AIRY_MEMSET(pi, 0, sizeof(*pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    size_t cap = strlen(cmd) + 32;
    char *line = (char *)AIRY_MALLOC(cap);
    if (!line)
        return -1;
    /* /S 保留 cmd 原始引号语义，/C 执行后退出；CREATE_NO_WINDOW 避免弹窗。
     * lpCurrentDirectory 使相对路径按任务工作区解析（对应 POSIX 子进程 chdir）。
     * 启用沙箱时以挂起态创建，作业绑定成功后才恢复执行（fail-closed）。 */
    snprintf(line, cap, "cmd.exe /S /C %s", cmd);
    DWORD flags = CREATE_NO_WINDOW;
    int sandboxed = (sandbox && sandbox->mode != OS_SANDBOX_MODE_OFF);
    if (sandboxed)
        flags |= CREATE_SUSPENDED;
    BOOL spawned = CreateProcessA(NULL, line, NULL, NULL, TRUE, flags, NULL,
                                  (cwd && cwd[0]) ? cwd : NULL, &si, pi);
    AIRY_FREE(line);
    if (!spawned) {
        AIRY_MEMSET(pi, 0, sizeof(*pi));
        return 1;
    }
    if (!sandboxed)
        return 0;

    if (osb_job_attach(pi->hProcess, sandbox, job) != 0 ||
        ResumeThread(pi->hThread) == (DWORD)-1) {
        TerminateProcess(pi->hProcess, 1);
        WaitForSingleObject(pi->hProcess, INFINITE);
        osb_job_close(*job);
        *job = NULL;
        CloseHandle(pi->hThread);
        CloseHandle(pi->hProcess);
        AIRY_MEMSET(pi, 0, sizeof(*pi));
        return 2;
    }
    return 0;
}

/* 搬运子进程待读输出：1 表示消费了一块，0 表示管道暂无数据，-1 表示管道断开。 */
static int sh_pump(sh_win_t *w)
{
    DWORD avail = 0;
    if (!PeekNamedPipe(w->rd, NULL, 0, NULL, &avail, NULL) || avail == 0)
        return 0;
    char chunk[4096];
    DWORD n = (avail < (DWORD)sizeof(chunk)) ? avail : (DWORD)sizeof(chunk);
    if (!ReadFile(w->rd, chunk, n, &n, NULL) || n == 0)
        return -1;
    (void)builtin_buf_push(&w->buf, &w->cap, &w->len, chunk, n, &w->truncated);
    return 1;
}

/* 交回捕获输出并标注超时/截断。 */
static void sh_out(sh_win_t *w, int timed_out, int proc_exit, char **out, int *exit_code,
                   int *out_truncated)
{
    if (timed_out) {
        builtin_buf_mark(w->buf, w->cap, &w->len, "\n[command timed out after 60s]");
        *exit_code = -1;
    } else {
        *exit_code = proc_exit;
    }
    if (w->truncated)
        builtin_buf_mark(w->buf, w->cap, &w->len, "\n[output truncated at 1MB]");
    if (out_truncated)
        *out_truncated = w->truncated;
    *out = w->buf;
}

/* 等待子进程结束：100ms 轮询兼收输出；超时则终止并以 1 作为退出码。 */
static int sh_wait(sh_win_t *w, uint32_t timeout_ms, int *timed_out)
{
    uint64_t deadline_ms = GetTickCount64() + timeout_ms;
    while (WaitForSingleObject(w->pi.hProcess, 100) != WAIT_OBJECT_0) {
        if (GetTickCount64() >= deadline_ms) {
            *timed_out = 1;
            break;
        }
        while (sh_pump(w) > 0)
            ;
    }

    DWORD proc_exit = 0;
    if (*timed_out) {
        TerminateProcess(w->pi.hProcess, 1);
        WaitForSingleObject(w->pi.hProcess, INFINITE);
        proc_exit = 1;
    } else {
        GetExitCodeProcess(w->pi.hProcess, &proc_exit);
    }
    return (int)proc_exit;
}

/* 退出后排空剩余输出（以 BUILTIN_OUTPUT_DRAIN_MS 为界，对应 POSIX 刷尾）。 */
static void sh_drain(sh_win_t *w)
{
    uint64_t deadline_ms = GetTickCount64() + BUILTIN_OUTPUT_DRAIN_MS;
    while (GetTickCount64() < deadline_ms) {
        int got = sh_pump(w);
        if (got < 0)
            break;
        if (got == 0)
            Sleep(10);
    }
}

int builtin_shell_run(const char *cmd, const char *cwd, char **out, int *exit_code,
                      uint32_t timeout_ms, int *out_truncated, int *out_timed_out,
                      const os_sandbox_cfg_t *sandbox, int strict)
{
    (void)strict;  /* cmd.exe 无 set -e / pipefail 语义，退出码原样透传 */
    *out = NULL;
    *exit_code = -1;
    if (out_truncated)
        *out_truncated = 0;
    if (out_timed_out)
        *out_timed_out = 0;

    sh_win_t w;
    AIRY_MEMSET(&w, 0, sizeof(w));
    HANDLE wr = NULL;
    void *job = NULL;
    if (sh_pipe(&w.rd, &wr) != 0)
        return -1;
    int rc = sh_spawn(cmd, cwd, wr, &w.pi, sandbox, &job);
    CloseHandle(wr); /* 写端由子进程持有 */
    if (rc != 0) {
        CloseHandle(w.rd);
        if (rc < 0)
            return -1;
        *exit_code = (rc == 2) ? 126 : 127;
        return 0;
    }

    w.cap = 4096;
    w.buf = (char *)AIRY_MALLOC(w.cap);
    if (!w.buf) {
        TerminateProcess(w.pi.hProcess, 1);
        CloseHandle(w.pi.hThread);
        CloseHandle(w.pi.hProcess);
        osb_job_close(job);
        CloseHandle(w.rd);
        return -1;
    }
    w.buf[0] = '\0';

    int timed_out = 0;
    int proc_exit = sh_wait(&w, timeout_ms, &timed_out);
    sh_drain(&w);
    CloseHandle(w.rd);
    CloseHandle(w.pi.hThread);
    CloseHandle(w.pi.hProcess);
    /* 作业关闭即回收仍存活的后代（KILL_ON_JOB_CLOSE）。 */
    osb_job_close(job);

    sh_out(&w, timed_out, proc_exit, out, exit_code, out_truncated);
    if (out_timed_out)
        *out_timed_out = timed_out;
    return 0;
}

#endif /* _WIN32 */
