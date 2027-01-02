// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file builtin_git.c
 * @brief Built-in tool git domain: git_exec / git_diff / git_apply atomic
 *        git file-modification capability (over the shared process-capture
 *        engine, supporting stdin data injection).
 */

#ifndef _WIN32
#include <unistd.h>
#endif

#include "builtin/builtin_exec_internal.h"
#include "airy_memory.h"

#ifndef _WIN32
/* ============================================================================
 * git_exec / git_diff / git_apply: atomic git file-modification capability
 * (modeled on Codex patch)
 * - git_exec: whitelisted read-only commands (status/diff/log/branch/show/
 *   ls-files/grep etc.), executing git directly via execvp (argv array, no
 *   shell interpretation, avoiding command injection), with timeout truncation.
 * - git_diff: produce a unified diff for the given path (git diff
 *   [--cached] [path]).
 * - git_apply: apply a unified diff to the workspace (git apply [--check] -,
 *   patch fed via stdin).
 * ============================================================================ */

#define BUILTIN_GIT_MAX_ARGS 32

static const char *const g_git_readonly_cmds[] = {
    "status",   "diff",         "log",          "branch",   "show",          "ls-files",
    "ls-tree",  "grep",         "rev-parse",    "blame",    "describe",      "diff-tree",
    "name-rev", "rev-list",     "for-each-ref", "show-ref", "count-objects", "fsck",
    "shortlog", "symbolic-ref", "var",          "version",  "help",          "whatchanged",
    "remote",   "submodule",    "mergetool",    NULL,
};

/* Child-side setup for the git runners: exec git directly with the argv array
 * (no shell interpretation, avoiding command injection). */
typedef struct {
    char *const     *argv;
    os_sandbox_cfg_t sb;
    char             workdir[1024];
    int              use_sb;
} git_ctx_t;

static void git_spawn(void *ctx)
{
    git_ctx_t *c = (git_ctx_t *)ctx;
    if (c->use_sb) {
        if (c->workdir[0] && chdir(c->workdir) != 0)
            _exit(126);
        if (os_sandbox_apply(&c->sb) != 0)
            _exit(126);
    }
    execvp(c->argv[0], c->argv);
    _exit(127);
}

/**
 * @brief Run a git command with timeout and capture stdout/stderr
 *
 * Thin wrapper over the shared process-capture engine: the fork/pipe/poll/
 * waitpid ritual, timeout and output cap live in builtin_proc_capture, while
 * the child-side setup (execvp of the argv array) is the git_spawn strategy
 * callback. Unlike builtin_shell_run there is no shell interpretation and the
 * child may be fed stdin data (git_apply's patch).
 * @param argv          argv array (argv[0]="git", NULL-terminated)
 * @param stdin_data    Data to write to the child's stdin (may be NULL)
 * @param stdin_len     stdin_data length
 * @param out           Captured output (stdout+stderr merged, AIRY_MALLOC, caller frees)
 * @param exit_code     Process exit code (-1 on timeout)
 * @param out_truncated Whether the output was truncated
 * @return 0 on success, non-zero on failure (fork/pipe/OOM)
 */
static int git_sb_ready(tool_result_t *res)
{
    os_sandbox_cfg_t cfg;
    os_sandbox_plan_t plan;
    os_sandbox_cfg_from_env(&cfg);
    int rc = os_sandbox_plan(&cfg, &plan);
    if (rc != AIRY_SUCCESS)
        return btool_fail(res, rc, "SANDBOX_UNAVAILABLE: sandbox assembly failed");
    return AIRY_SUCCESS;
}

static int builtin_git_run(char *const argv[], const char *stdin_data, size_t stdin_len, char **out,
                           int *exit_code, int *out_truncated, uint32_t timeout_ms)
{
    git_ctx_t c;
    AIRY_MEMSET(&c, 0, sizeof(c));
    c.argv = argv;
    os_sandbox_cfg_from_env(&c.sb);
    if (c.sb.mode != OS_SANDBOX_MODE_OFF) {
        c.use_sb = 1;
        if (c.sb.workspace[0])
            snprintf(c.workdir, sizeof(c.workdir), "%s", c.sb.workspace);
    }
    return builtin_proc_capture(git_spawn, &c, stdin_data, stdin_len,
                                timeout_ms ? timeout_ms : BUILTIN_SHELL_TIMEOUT_MS, out, exit_code,
                                out_truncated, NULL);
}

static int git_cmd_allowed(const char *sub)
{
    for (size_t k = 0; g_git_readonly_cmds[k]; k++) {
        if (strcmp(sub, g_git_readonly_cmds[k]) == 0)
            return 1;
    }
    return 0;
}

static int git_arg_blocked(const char *arg)
{
    if (!arg)
        return 1;
    if (strcmp(arg, "-c") == 0 || strcmp(arg, "--exec-path") == 0 ||
        strcmp(arg, "--config-env") == 0)
        return 1;
    if (strncmp(arg, "--exec-path=", 12) == 0 || strncmp(arg, "--config-env=", 13) == 0)
        return 1;
    return 0;
}

static int git_args_valid(const cJSON *args, int n)
{
    for (int i = 0; i < n; i++) {
        const cJSON *it = cJSON_GetArrayItem(args, i);
        if (!cJSON_IsString(it) || !it->valuestring || git_arg_blocked(it->valuestring))
            return 0;
    }
    return 1;
}

int git_exec_tool(const char *params_json, uint32_t timeout_ms, tool_result_t *res)
{
    BT_JSON_GUARD(root, params_json, res, AIRY_ERR_PARSE_ERROR);
    int sb_rc = git_sb_ready(res);
    if (sb_rc != AIRY_SUCCESS)
        return sb_rc;
    cJSON *args = cJSON_GetObjectItem(root, "command_args");
    if (!cJSON_IsArray(args) || cJSON_GetArraySize(args) < 1)
        return btool_fail(res, AIRY_ERR_INVALID_PARAM, "Missing array parameter: command_args");
    const char *cwd_str = builtin_str_opt(root, "cwd", NULL);

    cJSON *first = cJSON_GetArrayItem(args, 0);
    if (!cJSON_IsString(first) || !first->valuestring || !first->valuestring[0])
        return btool_fail(res, AIRY_ERR_INVALID_PARAM,
                          "command_args[0] must be a non-empty string subcommand");
    if (!git_cmd_allowed(first->valuestring))
        return btool_fail(res, AIRY_ERR_INVALID_PARAM,
                          "git subcommand '%s' is not in the read-only whitelist",
                          first->valuestring);

    int n = cJSON_GetArraySize(args);
    if (n > BUILTIN_GIT_MAX_ARGS)
        return btool_fail(res, AIRY_ERR_INVALID_PARAM, "Too many command_args (max 32)");
    if (!git_args_valid(args, n))
        return btool_fail(res, AIRY_ERR_INVALID_PARAM,
                          "command_args must contain only strings");

    char cwd_buf[1024];
    if (cwd_str) {
        if (os_sandbox_fs_confine(cwd_str, 0, cwd_buf, sizeof(cwd_buf)) != 0)
            return btool_fail(res, AIRY_ERR_PERMISSION_DENIED,
                              "cwd escapes the workspace sandbox");
    }

    char *argv[BUILTIN_GIT_MAX_ARGS + 4];
    int aidx = 0;
    argv[aidx++] = (char *)"git";
    if (cwd_str) {
        argv[aidx++] = (char *)"-C";
        argv[aidx++] = cwd_buf;
    }
    for (int i = 0; i < n; i++)
        argv[aidx++] = cJSON_GetArrayItem(args, i)->valuestring;
    argv[aidx] = NULL;

    char *out = NULL;
    int exit_code = -1;
    int rc = builtin_git_run(argv, NULL, 0, &out, &exit_code, NULL, timeout_ms);
    if (rc != 0)
        return btool_fail(res, AIRY_ERR_EXEC_FAIL, "Failed to execute git (fork/pipe failed)");
    return btool_finish(res, out, exit_code, "git");
}

int git_diff_tool(const char *params_json, uint32_t timeout_ms, tool_result_t *res)
{
    BT_JSON_GUARD(root, params_json, res, AIRY_ERR_PARSE_ERROR);
    int sb_rc = git_sb_ready(res);
    if (sb_rc != AIRY_SUCCESS)
        return sb_rc;
    cJSON *staged = cJSON_GetObjectItem(root, "staged");
    const char *path_str = builtin_str_opt(root, "path", NULL);
    int use_staged = cJSON_IsTrue(staged) ? 1 : 0;
    char path_buf[1024];
    if (path_str) {
        if (os_sandbox_fs_confine(path_str, 0, path_buf, sizeof(path_buf)) != 0)
            return btool_fail(res, AIRY_ERR_PERMISSION_DENIED,
                              "path escapes the workspace sandbox");
        path_str = path_buf;
    }

    char *argv[8];
    int aidx = 0;
    argv[aidx++] = (char *)"git";
    argv[aidx++] = (char *)"diff";
    if (use_staged)
        argv[aidx++] = (char *)"--cached";
    if (path_str)
        argv[aidx++] = (char *)path_str;
    argv[aidx] = NULL;

    char *out = NULL;
    int exit_code = -1;
    int rc = builtin_git_run(argv, NULL, 0, &out, &exit_code, NULL, timeout_ms);
    if (rc != 0)
        return btool_fail(res, AIRY_ERR_EXEC_FAIL, "Failed to execute git diff (fork/pipe failed)");
    return btool_finish(res, out, exit_code, "git diff");
}

int git_apply_tool(const char *params_json, uint32_t timeout_ms, tool_result_t *res)
{
    BT_JSON_GUARD(root, params_json, res, AIRY_ERR_PARSE_ERROR);
    int sb_rc = git_sb_ready(res);
    if (sb_rc != AIRY_SUCCESS)
        return sb_rc;
    cJSON *patch = cJSON_GetObjectItem(root, "patch");
    if (!cJSON_IsString(patch) || !patch->valuestring)
        return btool_fail(res, AIRY_ERR_INVALID_PARAM, "Missing string parameter: patch");
    cJSON *check_only = cJSON_GetObjectItem(root, "check_only");
    int do_check = cJSON_IsTrue(check_only) ? 1 : 0;

    char *argv[8];
    int aidx = 0;
    argv[aidx++] = (char *)"git";
    argv[aidx++] = (char *)"apply";
    if (do_check)
        argv[aidx++] = (char *)"--check";
    argv[aidx++] = (char *)"-";
    argv[aidx] = NULL;

    char *out = NULL;
    int exit_code = -1;
    int rc = builtin_git_run(argv, patch->valuestring, strlen(patch->valuestring), &out, &exit_code,
                             NULL, timeout_ms);
    if (rc != 0)
        return btool_fail(res, AIRY_ERR_EXEC_FAIL, "Failed to execute git apply (fork/pipe failed)");
    return btool_finish(res, out, exit_code, "git apply");
}
#endif /* !_WIN32 */
