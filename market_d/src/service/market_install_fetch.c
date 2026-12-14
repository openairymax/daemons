// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file market_install_fetch.c
 * @brief 安装包拉取与解包：curl/tar 的平台分支与子进程装载。
 *
 * 与安装状态机分离：本件只回答“包拿到了没有”，不触碰 agent 登记、
 * 元数据与结果对象，返回码语义由安装域翻译。
 */

#include "market_service_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <unistd.h>
#include <sys/wait.h>
#endif

#ifdef _WIN32
/* Windows 等价实现：win_run_command（CreateProcess）替代 fork/execlp/waitpid。 */
static int mkt_fetch_win(const char *repo, const char *dir, const char *dl, const char *id)
{
    const char *const curl_args[] = {"-sfL", "-o", dl, repo, NULL};
    if (win_run_command("curl", curl_args) != 0) {
        SVC_LOG_WARN("Download failed for agent %s from %s", id, repo);
        return -1;
    }
    const char *const tar_args[] = {"-xzf", dl, "-C", dir, NULL};
    int xr = win_run_command("tar", tar_args);
    remove(dl);
    if (xr != 0) {
        SVC_LOG_WARN("Unpack failed for agent %s from %s (tar_ret=%d)", id, repo, xr);
        return -1;
    }
    return 0;
}
#else
/* 执行外部命令并等待退出：返回退出码；-1 表示 fork 失败或非正常终止。 */
static int mkt_run(const char *cmd, const char *a1, const char *a2, const char *a3,
                   const char *a4)
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execlp(cmd, cmd, a1, a2, a3, a4, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int mkt_fetch_posix(const char *repo, const char *dir, const char *dl, const char *id)
{
    int ret = mkt_run("curl", "-sfL", "-o", dl, repo);
    if (ret < 0) {
        SVC_LOG_WARN("fork failed for agent %s download: %s", id, strerror(errno));
        return -1;
    }
    if (ret > 0) {
        SVC_LOG_WARN("Download failed for agent %s from %s (curl_ret=%d)", id, repo, ret);
        return -1;
    }
    int xr = mkt_run("tar", "-xzf", dl, "-C", dir);
    remove(dl);
    if (xr != 0) {
        SVC_LOG_WARN("Unpack failed for agent %s from %s (tar_ret=%d)", id, repo, xr);
        return -1;
    }
    return 0;
}
#endif

/* 拉取并解包：0=成功，1=无包源（仅登记元数据），-1=下载或解包失败。
 * 返回值决定 install 的 success，不再由日志承担失败语义。 */
int mkt_fetch_pkg(const char *repo, const char *dir, const char *id)
{
    if (!repo || !repo[0] || !is_valid_url(repo))
        return 1;

    /* 容量按安装目录上限推导，编译期可证不截断。 */
    char dl[1088];
    int n = snprintf(dl, sizeof(dl), "%s/package.tar.gz", dir);
    if (n < 0 || (size_t)n >= sizeof(dl))
        return -1;

#ifdef _WIN32
    return mkt_fetch_win(repo, dir, dl, id);
#else
    return mkt_fetch_posix(repo, dir, dl, id);
#endif
}
