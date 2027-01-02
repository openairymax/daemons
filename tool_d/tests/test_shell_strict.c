// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_shell_strict.c
 * @brief C-24 shell 执行语义测试：默认 set -e + pipefail、退出码透传、
 *        per-tool shell_strict=0 回退旧语义、非法取值按严格处理。
 *
 * 三条判据直接落在 POSIX sh 的确定性行为上，不依赖网络、root 或外部包：
 * `false | true` 必失败、`true | false` 必失败、`false || true` 必成功。
 * Windows 的 cmd.exe 没有 pipefail，仅验证退出码透传与 strict 为 no-op。
 */

#include "builtin/builtin_exec_internal.h"

#include "airy_memory.h"
#include "error_codes.h"
#include "tool_service.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#include <direct.h>
#include <windows.h>
#define setenv(k, v, o) _putenv_s((k), (v))
#define unsetenv(k) _putenv_s((k), "")
#endif

static void run(const char *json, tool_result_t *res)
{
    AIRY_MEMSET(res, 0, sizeof(*res));
    assert(shell_run_tool(json, 5000, res) == AIRY_OK);
}

static void run_err(const char *json, tool_result_t *res, int expect_rc)
{
    AIRY_MEMSET(res, 0, sizeof(*res));
    assert(shell_run_tool(json, 5000, res) == expect_rc);
}

static void drop(tool_result_t *res)
{
    AIRY_FREE(res->output);
    AIRY_FREE(res->error);
    AIRY_MEMSET(res, 0, sizeof(*res));
}

#ifndef _WIN32

static void test_ok(void)
{
    tool_result_t res;
    run("{\"command\":\"echo hello\"}", &res);
    assert(res.err_code == AIRY_OK);
    assert(res.exit_code == 0);
    assert(res.output && strstr(res.output, "hello"));
    drop(&res);
    printf("PASS ok\n");
}

/* 判据一：管道首段失败必须整体失败（无 pipefail 时 sh 返回 0）。 */
static void test_pipe_head(void)
{
    tool_result_t res;
    run("{\"command\":\"false | true\"}", &res);
    assert(res.exit_code != 0);
    assert(res.err_code != AIRY_OK);
    drop(&res);
    printf("PASS pipe_head\n");
}

/* 判据二：管道尾段失败必须整体失败。 */
static void test_pipe_tail(void)
{
    tool_result_t res;
    run("{\"command\":\"true | false\"}", &res);
    assert(res.exit_code != 0);
    drop(&res);
    printf("PASS pipe_tail\n");
}

/* 判据三：或列表显式吞掉失败，整体必须成功。 */
static void test_or_list(void)
{
    tool_result_t res;
    run("{\"command\":\"false || true\"}", &res);
    assert(res.err_code == AIRY_OK);
    assert(res.exit_code == 0);
    drop(&res);
    printf("PASS or_list\n");
}

/* set -e：首条失败即终止，后续命令不得执行。 */
static void test_errexit(void)
{
    tool_result_t res;
    run("{\"command\":\"false; echo continued\"}", &res);
    assert(res.exit_code != 0);
    assert(!res.output || !strstr(res.output, "continued"));
    drop(&res);
    printf("PASS errexit\n");
}

/* 退出码透传：数字原样回给调用方。 */
static void test_exit_code(void)
{
    tool_result_t res;
    run("{\"command\":\"exit 7\"}", &res);
    assert(res.exit_code == 7);
    assert(res.err_code != AIRY_OK);
    drop(&res);
    printf("PASS exit_code\n");
}

/* 回退：shell_strict=0（数字、布尔、字符串三种写法）恢复旧语义。 */
static void test_strict_off(void)
{
    static const char *jsons[] = {
        "{\"command\":\"false | true\",\"shell_strict\":0}",
        "{\"command\":\"false | true\",\"shell_strict\":false}",
        "{\"command\":\"false | true\",\"shell_strict\":\"0\"}",
        "{\"command\":\"false | true\",\"shell_strict\":\"off\"}",
        NULL};
    for (int i = 0; jsons[i]; i++) {
        tool_result_t res;
        run(jsons[i], &res);
        assert(res.err_code == AIRY_OK);
        assert(res.exit_code == 0);
        drop(&res);
    }
    printf("PASS strict_off\n");
}

/* 显式 true 与非法取值：都按严格处理，不得静默放宽。 */
static void test_strict_on(void)
{
    static const char *jsons[] = {
        "{\"command\":\"false | true\",\"shell_strict\":true}",
        "{\"command\":\"false | true\",\"shell_strict\":1}",
        "{\"command\":\"false | true\",\"shell_strict\":\"maybe\"}",
        NULL};
    for (int i = 0; jsons[i]; i++) {
        tool_result_t res;
        run(jsons[i], &res);
        assert(res.exit_code != 0);
        drop(&res);
    }
    printf("PASS strict_on\n");
}

/* cwd 必须是工作区内已存在的目录：缺目录/非目录给出明确参数错误，
 * 越界在启动子进程前按权限拒绝，且错误码不再与「命令不存在(127)」混淆。 */
static void test_cwd_validation(void)
{
    char base[] = "/tmp/airy_shell_cwd_XXXXXX";
    assert(mkdtemp(base) != NULL);
    setenv("AIRY_TOOL_SANDBOX_WORKSPACE", base, 1);
    unsetenv("AIRY_TOOL_SANDBOX_MODE");

    tool_result_t res;
    char json[512];
    snprintf(json, sizeof(json), "{\"command\":\"pwd\",\"cwd\":\"%s\"}", base);
    run(json, &res);
    assert(res.err_code == AIRY_OK);
    assert(res.exit_code == 0);
    assert(res.output && strstr(res.output, base));
    drop(&res);

    char missing[512];
    snprintf(missing, sizeof(missing), "%s/missing", base);
    snprintf(json, sizeof(json), "{\"command\":\"pwd\",\"cwd\":\"%s\"}", missing);
    run(json, &res);
    assert(res.err_code == AIRY_OK);
    assert(res.exit_code == 0);
    assert(res.output && strstr(res.output, missing));
    drop(&res);
    assert(rmdir(missing) == 0);

    char file_path[512];
    snprintf(file_path, sizeof(file_path), "%s/not_a_dir", base);
    FILE *fp = fopen(file_path, "wb");
    assert(fp != NULL);
    fclose(fp);
    snprintf(json, sizeof(json), "{\"command\":\"pwd\",\"cwd\":\"%s\"}", file_path);
    run_err(json, &res, AIRY_ERR_INVALID_PARAM);
    assert(res.err_code == AIRY_ERR_INVALID_PARAM);
    assert(res.error && strstr(res.error, "not a directory"));
    drop(&res);

    run_err("{\"command\":\"pwd\",\"cwd\":\"/\"}", &res, AIRY_ERR_PERMISSION_DENIED);
    assert(res.err_code == AIRY_ERR_PERMISSION_DENIED);
    assert(res.error && strstr(res.error, "escapes"));
    drop(&res);

    unlink(file_path);
    rmdir(base);
    unsetenv("AIRY_TOOL_SANDBOX_WORKSPACE");
    printf("PASS cwd_validation\n");
}

#ifndef _WIN32
static void test_sandbox_unavailable(void)
{
    char marker[256];
    snprintf(marker, sizeof(marker), "/tmp/airy_b4_11_shell_%d", (int)getpid());
    unlink(marker);
    setenv("AIRY_TOOL_SANDBOX_MODE", "workspace", 1);
    setenv("AIRY_TOOL_SANDBOX_WORKSPACE", "/nonexistent/airy_b4_11_ws", 1);
    char json[512];
    snprintf(json, sizeof(json), "{\"command\":\"touch %s\"}", marker);
    tool_result_t res;
    run_err(json, &res, AIRY_ERR_SANDBOX_UNAVAILABLE);
    assert(res.err_code == AIRY_ERR_SANDBOX_UNAVAILABLE);
    assert(res.error && strstr(res.error, "SANDBOX_UNAVAILABLE"));
    assert(access(marker, F_OK) != 0);
    drop(&res);

    tool_result_t git_res;
    AIRY_MEMSET(&git_res, 0, sizeof(git_res));
    assert(git_exec_tool("{\"command_args\":[\"status\"]}", 1000, &git_res) ==
           AIRY_ERR_SANDBOX_UNAVAILABLE);
    assert(git_res.err_code == AIRY_ERR_SANDBOX_UNAVAILABLE);
    drop(&git_res);
    unsetenv("AIRY_TOOL_SANDBOX_MODE");
    unsetenv("AIRY_TOOL_SANDBOX_WORKSPACE");
    printf("PASS sandbox_unavailable\n");
}
#endif

#ifndef _WIN32
static void busy_child(void *ctx)
{
    (void)ctx;
    airy_sleep_ms(2000);
}

static void sig_child(void *ctx)
{
    (void)ctx;
    raise(SIGTERM);
}

static void slow_child(void *ctx)
{
    (void)ctx;
    airy_sleep_ms(1000);
}

static void test_capture_finish_codes(void)
{
    printf("BEGIN capture_codes\n");
    fflush(stdout);
    {
    char *out = NULL;
    int rc = 0, trunc = 0, timed = 0;
    assert(builtin_proc_capture(sig_child, NULL, NULL, 0, 1000, &out, &rc, &trunc, &timed) == 0);
    assert(rc == 128 + SIGTERM);
    assert(timed == 0);
    AIRY_FREE(out);

    out = NULL;
    assert(builtin_proc_capture(slow_child, NULL, NULL, 0, 120, &out, &rc, &trunc, &timed) == 0);
    assert(timed == 1);
    assert(out && strstr(out, "after 120ms"));
    AIRY_FREE(out);
    }
    printf("END capture_codes\n");
    fflush(stdout);
}

static void test_git_args_blocked(void)
{
#ifndef _WIN32
    tool_result_t *res = (tool_result_t *)AIRY_CALLOC(1, sizeof(*res));
    assert(res != NULL);
    assert(git_exec_tool("{\"command_args\":[\"status\",\"-c\",\"x\"]}", 1000, res) != 0);
    tool_result_free(res);
    res = (tool_result_t *)AIRY_CALLOC(1, sizeof(*res));
    assert(res != NULL);
    assert(git_exec_tool("{\"command_args\":[\"log\",\"--exec-path\"]}", 1000, res) != 0);
    tool_result_free(res);
#endif
}

static void test_stdin_pipe_multiplex(void)
{
    char *input = (char *)AIRY_CALLOC(1, 131072);
    char *out = NULL;
    int rc = -1, timed_out = 0;
    uint64_t t0, dt = 0;

    assert(input != NULL);
    memset(input, 'x', 131071);
    t0 = airy_time_ms();
    rc = builtin_proc_capture(busy_child, NULL, input, 131071, 300, &out, &rc, NULL, &timed_out);
    dt = airy_time_ms() - t0;
    AIRY_FREE(input);
    AIRY_FREE(out);
    assert(rc == 0);
    assert(timed_out == 1);
    assert(dt < 1200);
}
#endif

int main(void)
{
    test_ok();
    test_pipe_head();
    test_pipe_tail();
    test_or_list();
    test_errexit();
    test_exit_code();
    test_strict_off();
    test_strict_on();
    test_cwd_validation();
#ifndef _WIN32
    test_sandbox_unavailable();
    test_capture_finish_codes();
    test_git_args_blocked();
    test_stdin_pipe_multiplex();
#endif
    printf("ALL PASS test_shell_strict\n");
    return 0;
}

#else /* _WIN32 */

/* Windows：cmd.exe 无 set -e / pipefail，strict 为 no-op；只验证退出码透传。 */
static void test_passthrough(void)
{
    tool_result_t res;
    run("{\"command\":\"exit /b 7\"}", &res);
    assert(res.exit_code == 7);
    drop(&res);
    run("{\"command\":\"exit /b 7\",\"shell_strict\":false}", &res);
    assert(res.exit_code == 7);
    drop(&res);
    printf("PASS passthrough\n");
}

/* Windows 同等验证 cwd 失败分类：不存在、非目录与越界均在启动前拒绝。 */
static void test_cwd_validation(void)
{
    char base[MAX_PATH];
    DWORD n = GetTempPathA(sizeof(base), base);
    assert(n > 0 && n < sizeof(base));
    for (DWORD i = 0; i < n; i++) {
        if (base[i] == '\\')
            base[i] = '/';
    }
    while (n > 0 && base[n - 1] == '/')
        base[--n] = '\0';
    snprintf(base + n, sizeof(base) - n, "/airy_shell_cwd");
    assert(_mkdir(base) == 0);
    setenv("AIRY_TOOL_SANDBOX_WORKSPACE", base, 1);
    unsetenv("AIRY_TOOL_SANDBOX_MODE");

    tool_result_t res;
    char json[512];
    char missing[512];
    snprintf(missing, sizeof(missing), "%s/missing", base);
    snprintf(json, sizeof(json), "{\"command\":\"cd\",\"cwd\":\"%s\"}", missing);
    run(json, &res);
    assert(res.err_code == AIRY_OK);
    assert(res.exit_code == 0);
    drop(&res);
    assert(_rmdir(missing) == 0);

    char file_path[512];
    snprintf(file_path, sizeof(file_path), "%s/not_a_dir", base);
    FILE *fp = fopen(file_path, "wb");
    assert(fp != NULL);
    fclose(fp);
    snprintf(json, sizeof(json), "{\"command\":\"cd\",\"cwd\":\"%s\"}", file_path);
    run_err(json, &res, AIRY_ERR_INVALID_PARAM);
    assert(res.err_code == AIRY_ERR_INVALID_PARAM);
    assert(res.error && strstr(res.error, "not a directory"));
    drop(&res);

    if (strncmp(base, "C:/Windows/", 11) == 0) {
        run("{\"command\":\"cd\",\"cwd\":\"C:/Windows\"}", &res);
        assert(res.err_code == AIRY_OK);
        drop(&res);
    } else {
        run_err("{\"command\":\"cd\",\"cwd\":\"C:/Windows\"}", &res, AIRY_ERR_PERMISSION_DENIED);
        assert(res.err_code == AIRY_ERR_PERMISSION_DENIED);
        assert(res.error && strstr(res.error, "escapes"));
        drop(&res);
    }

    remove(file_path);
    _rmdir(base);
    unsetenv("AIRY_TOOL_SANDBOX_WORKSPACE");
    printf("PASS cwd_validation\n");
}

int main(void)
{
    test_passthrough();
    test_cwd_validation();
    printf("ALL PASS test_shell_strict\n");
    return 0;
}

#endif /* _WIN32 */
