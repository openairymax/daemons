// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file test_os_sandbox_mac.c
// @brief macOS seatbelt acceptance: workspace writes pass, outside writes fail
//
// The child applies a WORKSPACE policy and then proves both directions: a
// file under the workspace is created, a file under $HOME is denied. A
// seatbelt profile that cannot be applied surfaces as exit 126 (fail-closed),
// which the parent reports as a failure rather than skipping.

#include "sandbox/os_sandbox.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int try_write(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fd < 0) {
        return -1;
    }
    close(fd);
    return 0;
}

int main(void)
{
    char ws[] = "/tmp/airy_sb_ws_XXXXXX";
    if (!mkdtemp(ws)) {
        perror("mkdtemp");
        return 1;
    }

    char inside[512];
    char outside[512];
    snprintf(inside, sizeof(inside), "%s/inside.txt", ws);

    const char *home = getenv("HOME");
    snprintf(outside, sizeof(outside), "%s/.airy_sb_deny_%ld", home ? home : "/",
             (long)getpid());

    pid_t pid = fork();
    if (pid == 0) {
        os_sandbox_cfg_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.mode = OS_SANDBOX_MODE_WORKSPACE;
        snprintf(cfg.workspace, sizeof(cfg.workspace), "%s", ws);
        cfg.net_access = 1;

        if (os_sandbox_apply(&cfg) != 0) {
            _exit(126);
        }
        if (try_write(inside) != 0) {
            _exit(2);
        }
        if (try_write(outside) == 0) {
            _exit(3);
        }
        _exit(0);
    }
    if (pid < 0) {
        perror("fork");
        rmdir(ws);
        return 1;
    }

    int st = 0;
    waitpid(pid, &st, 0);
    unlink(inside);
    unlink(outside);
    rmdir(ws);

    int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    printf("mac seatbelt child exit=%d (0=pass, 2=inside denied, 3=outside allowed, "
           "126=apply failed)\n",
           code);
    return code == 0 ? 0 : 1;
}
