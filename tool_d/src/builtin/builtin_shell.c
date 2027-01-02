// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file builtin_shell.c
 * @brief Built-in tool shell-execution domain: subprocess command execution
 *        with timeout/output truncation (over the shared process-capture
 *        engine) and the shell_run tool implementation.
 */

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#include <windows.h>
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
    if (!buf || !len || !mark || cap == 0)
        return;
    if (*len >= cap) {
        *len = cap - 1;
        buf[*len] = '\0';
        return;
    }
    size_t room = cap - 1 - *len;
    if (room == 0)
        return;
    size_t mlen = strlen(mark);
    size_t n = mlen < room ? mlen : room;
    if (n > 0)
        AIRY_MEMCPY(buf + *len, mark, n);
    *len += n;
    buf[*len] = '\0';
}

#ifndef _WIN32

/* Child-side setup for the shell runner: chdir into the task workspace, apply
 * the OS-level sandbox (fail-closed), then exec /bin/sh -c. Exit codes mirror
 * the shell conventions (127 not found, 126 not executable); 125 marks a
 * workspace/chdir setup failure so it is never misattributed to the command. */
typedef struct {
    const char *cmd;
    const char *cwd;
    const os_sandbox_cfg_t *sandbox;
    const char *sh;
} shell_ctx_t;

static void shell_spawn(void *ctx)
{
    shell_ctx_t *c = (shell_ctx_t *)ctx;
    if (c->cwd && c->cwd[0] && chdir(c->cwd) != 0)
        _exit(125);
    if (c->sandbox && c->sandbox->mode != OS_SANDBOX_MODE_OFF) {
        if (os_sandbox_apply(c->sandbox) != 0)
            _exit(126);
    }
    execl(c->sh, c->sh, "-c", c->cmd, (char *)NULL);
    _exit(127);
}

/* 严格语义需要 pipefail，而 pipefail 并非 POSIX：Ubuntu 24.04 的 dash
 * 0.5.12-6 把 `set -o pipefail` 当非法选项，sh 立即以状态 2 退出——整条
 * 命令连同输出全部丢失（不是命令失败，是解释器拒绝执行）。故严格模式
 * 改由 bash 承载（pipefail 完整且各发行版普遍预装）；确实没有 bash 的
 * 最小系统退回 sh 并只保留 set -e，同时告警一次，不把「不支持」伪装成
 * 「命令失败」。 */
static const char *strict_shell(int *has_pipefail)
{
    static const char *cached_path;
    static int cached_pf = -1;

    if (cached_pf < 0) {
        static const char *const kBashPaths[] = {"/bin/bash", "/usr/bin/bash"};
        size_t i;
        cached_path = NULL;
        for (i = 0; i < sizeof(kBashPaths) / sizeof(kBashPaths[0]); i++) {
            if (access(kBashPaths[i], X_OK) == 0) {
                cached_path = kBashPaths[i];
                cached_pf = 1;
                break;
            }
        }
        if (!cached_path) {
            cached_path = "/bin/sh";
            cached_pf = 0;
            SVC_LOG_WARN("shell strict: bash not found; strict mode degrades to "
                         "set -e without pipefail");
        }
    }
    *has_pipefail = cached_pf;
    return cached_path;
}

/**
 * @brief Run a shell command with timeout and capture stdout/stderr
 *
 * Thin wrapper over the shared process-capture engine: the fork/pipe/poll/
 * waitpid ritual, timeout enforcement and output cap live in
 * builtin_proc_capture, while the child-side setup (workspace chdir + sandbox
 * + shell -c) is the shell_spawn strategy callback. Commands exceeding
 * timeout_ms get SIGKILLed so tool_d never blocks forever.
 * @param cmd           Command string (interpreted by `sh -c`, or `bash -c`
 *                      when strict semantics need pipefail)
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
 * @param strict        C-24 strict semantics: prepend `set -e` and (when the
 *                      interpreter supports it) `set -o pipefail` so a failing
 *                      command aborts the script and any failing pipeline stage
 *                      surfaces in the exit code. Pass 0 to restore plain
 *                      `sh -c` semantics (per-tool `shell_strict=0`). Ignored
 *                      on Windows, whose cmd.exe has no equivalent (exit code
 *                      is still propagated unchanged).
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
     * pipefail 不是 POSIX（dash 旧版直接拒绝），故严格模式由 strict_shell
     * 选定能承载它的解释器，前缀随解释器能力裁剪。 */
    const char *sh = "/bin/sh";
    char *wrapped = NULL;
    const char *cmd_use = cmd;
    if (strict) {
        static const char k_base[] = "set -e\n";
        static const char k_pf[] = "set -o pipefail\n";
        int has_pf = 0;
        sh = strict_shell(&has_pf);
        size_t need = sizeof(k_base) - 1 + (has_pf ? sizeof(k_pf) - 1 : 0) +
                      strlen(cmd) + 1;
        wrapped = (char *)AIRY_MALLOC(need);
        if (!wrapped)
            return -1;
        snprintf(wrapped, need, "%s%s%s", k_base, has_pf ? k_pf : "", cmd);
        cmd_use = wrapped;
    }
    shell_ctx_t c = {cmd_use, cwd, sandbox, sh};
    int rc = builtin_proc_capture(shell_spawn, &c, NULL, 0, timeout_ms, out, exit_code,
                                  out_truncated, out_timed_out);
    AIRY_FREE(wrapped);
    return rc;
}

#endif /* !_WIN32 */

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

/* Resolve and validate an optional working directory before spawning:
 * 0 = empty/valid, -1 = missing, -2 = outside workspace, -3 = not a directory. */
static int shell_cwd_check(const char *cwd, char *resolved, size_t cap)
{
    if (!cwd || !cwd[0]) {
        resolved[0] = '\0';
        return 0;
    }
    if (os_sandbox_fs_confine(cwd, 0, resolved, cap) != 0)
        return -2;
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(resolved);
    if (attr == INVALID_FILE_ATTRIBUTES)
        return -1;
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
        return -3;
#else
    struct stat st;
    if (stat(resolved, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode))
        return -3;
#endif
    return 0;
}

static int shell_cwd_ready(const char *cwd, char *buf, size_t cap)
{
    int rc = shell_cwd_check(cwd, buf, cap);
    if (rc == -1 && airy_mkdir_p(buf) == 0)
        return shell_cwd_check(cwd, buf, cap);
    return rc;
}

int shell_run_tool(const char *params_json, uint32_t timeout_ms, tool_result_t *res)
{
    BT_JSON_GUARD(root, params_json, res, AIRY_ERR_PARSE_ERROR);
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
    /* OS 级沙箱按平台选择机制：Linux 为 Landlock/seccomp，macOS 为
     * seatbelt，Windows 为作业对象；策略与调用路径三端一致。 */
    char cwd_buf[1024];
    int cwd_rc = shell_cwd_ready(cwd, cwd_buf, sizeof(cwd_buf));
    if (cwd_rc == -2)
        return btool_fail(res, AIRY_ERR_PERMISSION_DENIED,
                          "cwd escapes the workspace sandbox: %s", cwd);
    if (cwd_rc == -1)
        return btool_fail(res, AIRY_ERR_INVALID_PARAM,
                          "Working directory does not exist: %s", cwd);
    if (cwd_rc == -3)
        return btool_fail(res, AIRY_ERR_INVALID_PARAM,
                          "Working directory is not a directory: %s", cwd);
    const char *cwd_use = (cwd && cwd[0]) ? cwd_buf : NULL;
    os_sandbox_cfg_t sandbox_cfg;
    os_sandbox_cfg_from_env(&sandbox_cfg);
    os_sandbox_plan_t sandbox_plan;
    int plan_rc = os_sandbox_plan(&sandbox_cfg, &sandbox_plan);
    if (plan_rc != AIRY_SUCCESS)
        return btool_fail(res, plan_rc, "SANDBOX_UNAVAILABLE: sandbox assembly failed");
    char *out = NULL;
    int exit_code = -1;
    int timed_out = 0;
    int rc = builtin_shell_run(cmd->valuestring, cwd_use, &out, &exit_code,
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
