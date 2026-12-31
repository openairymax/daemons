// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_spawn_fail.c
 * @brief B6-15：spawn 管道创建失败路径不得泄漏父进程构造的 envp。
 *
 * 通过把 RLIMIT_NOFILE 软上限压到 0 让 pipe() 返回 EMFILE，覆盖
 * agent_spawn_child 分配 py_env 之后、fork 之前的失败清理路径。
 */

#include "service/agent_child_internal.h"

#include <assert.h>
#include <stdio.h>

#ifndef _WIN32
#include <sys/resource.h>
#endif

static void test_pipe_fail_releases_env(void)
{
#ifndef _WIN32
    struct rlimit old;
    assert(getrlimit(RLIMIT_NOFILE, &old) == 0);

    struct rlimit low = old;
    low.rlim_cur = 0;
    assert(setrlimit(RLIMIT_NOFILE, &low) == 0);

    long pid = -1;
    int in_fd = -1;
    int out_fd = -1;
    int rc = agent_spawn_child("{}", "b615_pipe_fail", &pid, &in_fd, &out_fd);
    assert(rc == -1);
    assert(pid == -1 && in_fd == -1 && out_fd == -1);

    assert(setrlimit(RLIMIT_NOFILE, &old) == 0);
#endif
}

int main(void)
{
    printf("=== B6-15 agent spawn pipe failure cleanup ===\n");
    test_pipe_fail_releases_env();
    printf("PASSED\n");
    return 0;
}
