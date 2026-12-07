// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file builtin_shell.c
 * @brief Built-in tool shell-execution domain: subprocess command execution
 *        with timeout/output truncation (over the shared process-capture
 *        engine) and the shell_run tool implementation.
 */

#ifndef _WIN32
#include <unistd.h>
#endif

#include <errno.h>
#include <string.h>

#include "builtin/builtin_buf_internal.h"
#include "builtin/builtin_compat_internal.h"
#include "builtin/builtin_envcheck_internal.h"
#include "builtin/builtin_exec_internal.h"
#include "builtin/builtin_priv_internal.h"

void builtin_append_trunc_mark(char *buf, size_t cap, size_t len, const char *mark)
{
    size_t mlen = strlen(mark);
    if (len + mlen + 1 <= cap) {
        AIRY_MEMCPY(buf + len, mark, mlen);
        buf[len + mlen] = '\0';
    } else {
        buf[len] = '\0';
    }
}

int builtin_buf_push(char **buf, size_t *cap, size_t *len, const char *chunk, size_t n,
                     int *truncated)
{
    if (*len + n + 1 > *cap) {
        size_t new_cap = *cap * 2;
        if (new_cap > BUILTIN_OUTPUT_CAP)
            new_cap = BUILTIN_OUTPUT_CAP;
        if (new_cap <= *cap) {
            *truncated = 1;
            return 0;
        }
        char *nb = (char *)AIRY_REALLOC(*buf, new_cap);
        if (!nb) {
            *truncated = 1;
            return 0;
        }
        *buf = nb;
        *cap = new_cap;
    }
    if (*len + n >= *cap) {
        n = *cap - *len - 1;
        *truncated = 1;
    }
    AIRY_MEMCPY(*buf + *len, chunk, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 1;
}

void builtin_buf_mark(char *buf, size_t cap, size_t *len, const char *mark)
{
    builtin_append_trunc_mark(buf, cap, *len, mark);
    *len += strlen(mark);
    if (*len >= cap)
        *len = cap - 1;
    buf[*len] = '\0';
}

#ifndef _WIN32

/* Child-side setup for the shell runner: chdir into the task workspace, apply
 * the OS-level sandbox (fail-closed), then exec /bin/sh -c. Exit codes mirror
 * the shell conventions (127 not found, 126 not executable). */
typedef struct {
    const char *cmd;
    const char *cwd;
    const os_sandbox_cfg_t *sandbox;
} shell_ctx_t;

static void shell_spawn(void *ctx)
{
    shell_ctx_t *c = (shell_ctx_t *)ctx;
    if (c->cwd && c->cwd[0] && chdir(c->cwd) != 0)
        _exit(127);
    if (c->sandbox && c->sandbox->mode != OS_SANDBOX_MODE_OFF) {
        if (os_sandbox_apply(c->sandbox) != 0)
            _exit(126);
    }
    execl("/bin/sh", "sh", "-c", c->cmd, (char *)NULL);
    _exit(127);
}

/**
 * @brief Run a shell command with timeout and capture stdout/stderr
 *
 * Thin wrapper over the shared process-capture engine: the fork/pipe/poll/
 * waitpid ritual, timeout enforcement and output cap live in
 * builtin_proc_capture, while the child-side setup (workspace chdir + sandbox
 * + /bin/sh -c) is the shell_spawn strategy callback. Commands exceeding
 * timeout_ms get SIGKILLed so tool_d never blocks forever.
 * @param cmd           Command string (interpreted by /bin/sh -c)
 * @param cwd           Optional working directory for the child process
 *                      (NULL/empty keeps tool_d's cwd; the child chdir()s
 *                      into it before exec so relative paths in the command
 *                      resolve against the task workspace, mirroring git -C)
 * @param out           Captured output (AIRY_MALLOC, caller frees)
 * @param exit_code     Process exit code (-1 on timeout, 126 on sandbox apply failure)
 * @param timeout_ms    Timeout in ms
 * @param out_truncated Whether the output was truncated
 * @param sandbox       When non-NULL, apply the OS-level sandbox before exec in
 *                      the child (Landlock/seccomp/rlimit, affecting only the
 *                      command process and its descendants, not tool_d itself)
 * @param strict        C-24 POSIX strict semantics: prepend `set -e` and
 *                      `set -o pipefail` so a failing command aborts the
 *                      script and any failing pipeline stage surfaces in the
 *                      exit code. Pass 0 to restore plain `sh -c` semantics
 *                      (per-tool `shell_strict=0`). Ignored on Windows,
 *                      whose cmd.exe has no equivalent (exit code is still
 *                      propagated unchanged).
 * @return 0 on success, non-zero on failure (fork/pipe/OOM)
 */
int builtin_shell_run(const char *cmd, const char *cwd, char **out, int *exit_code,
                      uint32_t timeout_ms, int *out_truncated, int *out_timed_out,
                      const os_sandbox_cfg_t *sandbox, int strict)
{
    /* 注入前缀用独立行，避免与用户命令的分号/换行语义纠缠：
     * - set -e：首个失败命令即终止，sh 不再继续执行后续命令并把最后一条
     *   的 0 当成功；
     * - pipefail：管道中任一环失败都反映到退出码，否则 `false | true` 为 0。
     * 两者都是 POSIX sh 的标准语义，不依赖 bash。 */
    char *wrapped = NULL;
    const char *cmd_use = cmd;
    if (strict) {
        static const char k_strict[] = "set -e\nset -o pipefail\n";
        size_t need = sizeof(k_strict) - 1 + strlen(cmd) + 1;
        wrapped = (char *)AIRY_MALLOC(need);
        if (!wrapped)
            return -1;
        snprintf(wrapped, need, "%s%s", k_strict, cmd);
        cmd_use = wrapped;
    }
    shell_ctx_t c = {cmd_use, cwd, sandbox};
    int rc = builtin_proc_capture(shell_spawn, &c, NULL, 0, timeout_ms, out, exit_code,
                                  out_truncated, out_timed_out);
    AIRY_FREE(wrapped);
    return rc;
}

#else /* _WIN32 */

#include <windows.h>

typedef struct {
    HANDLE rd;
    PROCESS_INFORMATION pi;
    char *buf;
    size_t cap;
    size_t len;
    int truncated;
} sh_win_t;

/* Capture pipe with a non-inheritable read end: descendants of the command
 * process cannot keep the pipe open after the command exits (mirrors the
 * POSIX drain-bound design). */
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

/* Spawn cmd.exe /S /C <cmd>. Returns 0 on success, 1 when the command could
 * not be started (mirrors POSIX sh 127) and -1 on allocation failure. */
static int sh_spawn(const char *cmd, const char *cwd, HANDLE wr, PROCESS_INFORMATION *pi)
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
    /* /S keeps the original quoting of cmd (nested quotes survive), /C runs
     * the command and exits; CREATE_NO_WINDOW keeps the daemon console clean.
     * lpCurrentDirectory runs the child in the task workspace when provided
     * (mirrors the POSIX child chdir) so relative paths resolve against the
     * workspace instead of the daemon's cwd. */
    snprintf(line, cap, "cmd.exe /S /C %s", cmd);
    BOOL spawned = CreateProcessA(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL,
                                  (cwd && cwd[0]) ? cwd : NULL, &si, pi);
    AIRY_FREE(line);
    if (!spawned)
        AIRY_MEMSET(pi, 0, sizeof(*pi));
    return spawned ? 0 : 1;
}

/* Move pending child output into the capture buffer. Returns 1 when a chunk
 * was consumed, 0 when the pipe is empty, -1 when the pipe broke. */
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

/* Hand the captured output back with the timeout/truncation marks. */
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

/**
 * @brief Run a shell command with timeout and capture stdout/stderr
 *        (Windows: CreateProcess + anonymous pipe)
 *
 * Semantics match the POSIX version: commands exceeding timeout_ms are
 * terminated so tool_d never blocks forever; output is capped at
 * BUILTIN_OUTPUT_CAP. The command is executed by cmd.exe /S /C (quoting
 * preserved), on Windows the OS-level sandbox is unavailable so
 * os_sandbox_cfg_t is ignored (mode is always OFF).
 */
int builtin_shell_run(const char *cmd, const char *cwd, char **out, int *exit_code,
                      uint32_t timeout_ms, int *out_truncated, int *out_timed_out,
                      const os_sandbox_cfg_t *sandbox, int strict)
{
    (void)sandbox; /* Windows has no OS-level sandbox (mode is always OFF) */
    (void)strict;  /* cmd.exe has no set -e / pipefail equivalent; exit code is propagated
                    * unchanged, and per-tool shell_strict=0 is a no-op here. */
    *out = NULL;
    *exit_code = -1;
    if (out_truncated)
        *out_truncated = 0;

    sh_win_t w;
    AIRY_MEMSET(&w, 0, sizeof(w));
    HANDLE wr = NULL;
    if (sh_pipe(&w.rd, &wr) != 0)
        return -1;
    int rc = sh_spawn(cmd, cwd, wr, &w.pi);
    CloseHandle(wr); /* the child holds the write end */
    if (rc != 0) {
        CloseHandle(w.rd);
        if (rc < 0)
            return -1;
        *exit_code = 127; /* command not runnable (mirrors POSIX sh 127) */
        return 0;
    }

    w.cap = 4096;
    w.buf = (char *)AIRY_MALLOC(w.cap);
    if (!w.buf) {
        TerminateProcess(w.pi.hProcess, 1);
        CloseHandle(w.pi.hThread);
        CloseHandle(w.pi.hProcess);
        CloseHandle(w.rd);
        return -1;
    }
    w.buf[0] = '\0';

    uint64_t deadline_ms = GetTickCount64() + timeout_ms;
    int timed_out = 0;
    while (WaitForSingleObject(w.pi.hProcess, 100) != WAIT_OBJECT_0) {
        if (GetTickCount64() >= deadline_ms) {
            timed_out = 1;
            break;
        }
        while (sh_pump(&w) > 0)
            ;
    }

    DWORD proc_exit = 0;
    if (timed_out) {
        TerminateProcess(w.pi.hProcess, 1);
        WaitForSingleObject(w.pi.hProcess, INFINITE);
        proc_exit = 1;
    } else {
        GetExitCodeProcess(w.pi.hProcess, &proc_exit);
    }

    /* Drain remaining buffered output after exit (bounded by
     * BUILTIN_OUTPUT_DRAIN_MS, mirroring the POSIX flush loop). */
    uint64_t drain_deadline_ms = GetTickCount64() + BUILTIN_OUTPUT_DRAIN_MS;
    while (GetTickCount64() < drain_deadline_ms) {
        int got = sh_pump(&w);
        if (got < 0)
            break;
        if (got == 0)
            Sleep(10);
    }
    CloseHandle(w.rd);
    CloseHandle(w.pi.hThread);
    CloseHandle(w.pi.hProcess);

    sh_out(&w, timed_out, (int)proc_exit, out, exit_code, out_truncated);
    if (out_timed_out)
        *out_timed_out = timed_out;
    return 0;
}
#endif /* _WIN32 */

/* C-24 严格语义开关：接受 bool / number / 字符串 "0"/"false"/"off"/"no"，
 * 缺省为 1（默认严格）。未知取值一律按严格处理，避免拼错参数时静默放宽
 * 失败传播语义。 */
static int strict_opt(cJSON *root)
{
    cJSON *v = cJSON_GetObjectItem(root, "shell_strict");
    if (cJSON_IsBool(v))
        return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v))
        return v->valueint != 0;
    if (cJSON_IsString(v) && v->valuestring) {
        const char *s = v->valuestring;
        if (strcmp(s, "0") == 0 || strcmp(s, "false") == 0 || strcmp(s, "off") == 0 ||
            strcmp(s, "no") == 0)
            return 0;
    }
    return 1;
}

/* 0.1.21 手册 B：privileged 缺省关闭，只有显式 true 才走特权通道。 */
static int priv_opt(cJSON *root)
{
    cJSON *v = cJSON_GetObjectItem(root, "privileged");
    if (cJSON_IsBool(v))
        return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v))
        return v->valueint != 0;
    if (cJSON_IsString(v) && v->valuestring)
        return strcmp(v->valuestring, "1") == 0 || strcmp(v->valuestring, "true") == 0;
    return 0;
}

#define SHELL_PRIV_CMD_MAX 1024
#define SHELL_PRIV_TOK_MAX (PRIV_MAX_ARGS + 2)

/* 特权通道只接受「单条简单命令」的 token 字符集：ASCII 字母数字与
 * . / @ : + - = % _。引号、管道、重定向、串联、通配、$ 展开全部拒绝——
 * 该通道不经 shell，接受后无法保真执行，静默截断会改变命令语义。 */
static int shell_priv_tok_ok(const char *s)
{
    size_t n = 0;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (++n > PRIV_ARG_MAX_LEN)
            return 0;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            continue;
        if (strchr("._/@:+-=%", c))
            continue;
        return 0;
    }
    return n > 0;
}

/* 把 privileged=true 的 command 转成 priv_exec 的 program/args 参数，复用
 * 同一套白名单、参数族校验与审计，不在 shell 侧另开一条无审计的特权路径。
 * 允许可选的 `sudo -n` 前缀（模型常用写法）；其余 sudo 旗标拒绝。 */
static int shell_run_privileged(const char *cmd, uint32_t timeout_ms, tool_result_t *res)
{
    char buf[SHELL_PRIV_CMD_MAX];
    size_t len = strlen(cmd);
    if (len == 0 || len >= sizeof(buf))
        return btool_fail(res, AIRY_ERR_EXEC_ARGS, "Privileged command empty or too long");

    AIRY_MEMCPY(buf, cmd, len + 1);
    char *tok[SHELL_PRIV_TOK_MAX];
    int n = 0;
    char *p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            ++p;
        if (!*p)
            break;
        if (n >= SHELL_PRIV_TOK_MAX)
            return btool_fail(res, AIRY_ERR_EXEC_ARGS, "Too many tokens (max %d)",
                              SHELL_PRIV_TOK_MAX);
        tok[n++] = p;
        while (*p && *p != ' ' && *p != '\t')
            ++p;
        if (*p)
            *p++ = '\0';
    }
    if (n == 0)
        return btool_fail(res, AIRY_ERR_EXEC_ARGS, "Privileged command is empty");

    int i = 0;
    if (strcmp(tok[0], "sudo") == 0) {
        i = 1;
        while (i < n && strcmp(tok[i], "-n") == 0)
            ++i;
        if (i < n && tok[i][0] == '-')
            return btool_fail(res, AIRY_ERR_EXEC_ARGS, "Unsupported sudo option: %s", tok[i]);
    }
    if (i >= n)
        return btool_fail(res, AIRY_ERR_EXEC_ARGS, "Missing program after sudo");
    for (int k = i; k < n; ++k) {
        if (!shell_priv_tok_ok(tok[k]))
            return btool_fail(res, AIRY_ERR_EXEC_ARGS,
                              "Privileged channel accepts one simple command only: %s", tok[k]);
    }

    cJSON *o = cJSON_CreateObject();
    if (!o)
        return btool_fail(res, AIRY_ERR_OUT_OF_MEMORY, "Out of memory");
    cJSON_AddStringToObject(o, "program", tok[i]);
    cJSON *arr = cJSON_AddArrayToObject(o, "args");
    if (!arr) {
        cJSON_Delete(o);
        return btool_fail(res, AIRY_ERR_OUT_OF_MEMORY, "Out of memory");
    }
    for (int k = i + 1; k < n; ++k)
        cJSON_AddItemToArray(arr, cJSON_CreateString(tok[k]));
    char *json = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!json)
        return btool_fail(res, AIRY_ERR_OUT_OF_MEMORY, "Out of memory");
    int rc = priv_exec_tool(json, timeout_ms, res);
    AIRY_FREE(json);
    return rc;
}

int shell_run_tool(const char *params_json, uint32_t timeout_ms, tool_result_t *res)
{
    CJSON_PARSE_GUARD(root, params_json, {
        return btool_fail(res, AIRY_ERR_PARSE_ERROR, "Invalid params JSON");
    });
    cJSON *cmd = cJSON_GetObjectItem(root, "command");
    if (!cJSON_IsString(cmd) || !cmd->valuestring || !cmd->valuestring[0])
        return btool_fail(res, AIRY_ERR_INVALID_PARAM, "Missing string parameter: command");
    /* Optional working directory: when set, the child process chdir()s into
     * it before executing so relative paths in the command resolve against
     * the task workspace (base.py injects the runner workspace_dir). */
    const char *cwd = builtin_str_opt(root, "cwd", NULL);
    /* C-24 默认严格；per-tool shell_strict=0 回退旧语义（主要供确实要用
     * 「最后一条命令决定退出码」的脚本场景）。 */
    int strict = strict_opt(root);
    /* 手册 B：privileged=true 走审计过的特权通道（不套沙箱）。cwd 在该通道
     * 没有语义（execv 不经 shell，包管理器不读工作目录），显式拒绝避免
     * 「传了 cwd 却静默忽略」。 */
    if (priv_opt(root)) {
        if (cwd && cwd[0])
            return btool_fail(res, AIRY_ERR_EXEC_ARGS,
                              "Privileged channel does not support cwd");
        return shell_run_privileged(cmd->valuestring,
                                    timeout_ms ? timeout_ms : BUILTIN_SHELL_TIMEOUT_MS, res);
    }
    /* P2 OS-level sandbox: shell_run is enabled by default per environment
     * config (Landlock/seccomp/rlimit on Linux; Windows/macOS resolve to
     * OS_SANDBOX_MODE_OFF, keeping the identical call path). */
    os_sandbox_cfg_t sandbox_cfg;
    os_sandbox_cfg_from_env(&sandbox_cfg);
    char *out = NULL;
    int exit_code = -1;
    int timed_out = 0;
    int rc = builtin_shell_run(cmd->valuestring, cwd, &out, &exit_code,
                               timeout_ms ? timeout_ms : BUILTIN_SHELL_TIMEOUT_MS, NULL,
                               &timed_out, &sandbox_cfg, strict);
    if (rc != 0) {
        /* 创建/管道/内存失败的 errno 必须如实转述，不能一律归为同一句话。 */
        int err = errno;
        return btool_fail(res, AIRY_ERR_EXEC_FAIL, "Failed to execute command: %s",
                          err ? strerror(err) : "resource unavailable");
    }
    if (timed_out) {
        /* C-11：超时不是「命令非零退出」。保留已捕获的部分输出，以
         * AIRY_ETIMEDOUT 上报，作业句柄据此映射 timed_out。 */
        res->output = out ? out : AIRY_STRDUP("");
        res->err_code = AIRY_ETIMEDOUT;
        res->exit_code = -1;
        res->error = AIRY_STRDUP("Command timed out");
        return AIRY_OK;
    }
    if (exit_code == -1) {
        /* 非超时的 -1 只可能来自 wait 失败或信号死亡，按执行失败上报，
         * 与超时严格区分。 */
        AIRY_FREE(out);
        return btool_fail(res, AIRY_ERR_EXEC_FAIL, "Command terminated abnormally");
    }
    if (exit_code == BUILTIN_RC_CANCELED) {
        /* O-1：取消已真正终止子进程；取消语义统一由 btool_finish 收口。 */
        return btool_finish(res, out, exit_code, "Command");
    }
    if (exit_code != 0) {
        /* C-26 环境可行性归因：确定的「包/命令/仓库不可达」改判
         * ERR_EXEC_ENV 并附探针事实，避免同一命令继续盲试。 */
        if (env_precheck_enabled()) {
            env_probe_t probe;
            char reason[ENV_REASON_MAX];
            (void)env_probe_collect(&probe);
            if (env_classify(exit_code, out, &probe, reason, sizeof(reason)) != AIRY_OK) {
                AIRY_FREE(out);
                return btool_fail(res, AIRY_ERR_EXEC_ENV, "%s", reason);
            }
        }
        /* C-27 兼容归因：LSM / 可执行栈拒绝与程序崩溃分开说明。
         * 超时（-1）与信号死亡不读内核日志，避免历史拒绝误配。 */
        if (exit_code > 0) {
            char klog[COMPAT_KLOG_MAX];
            char note[COMPAT_NOTE_MAX];
            if (compat_klog(klog, sizeof(klog)) < 0)
                klog[0] = '\0';
            if (compat_note(exit_code, out, klog, note, sizeof(note)) == 1) {
                char *merged = compat_append(out, note);
                if (merged)
                    out = merged;
            }
        }
    }
    return btool_finish(res, out, exit_code, "Command");
}
