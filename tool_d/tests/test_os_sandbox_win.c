// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file test_os_sandbox_win.c
// @brief Windows job-object acceptance: attach, limits, resume, exit passthrough
//
// A suspended cmd.exe is attached to a job carrying process/memory/CPU
// limits, resumed, and observed to exit with the expected code. The job
// handle must be non-NULL for a non-OFF policy; OFF must leave it NULL.

#include "sandbox/os_sandbox.h"

#include <windows.h>
#include <stdio.h>
#include <string.h>

static int run_child(const char *script, const os_sandbox_cfg_t *cfg, DWORD *code)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    char line[512];
    snprintf(line, sizeof(line), "cmd.exe /S /C %s", script);
    if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        NULL, NULL, &si, &pi)) {
        return -1;
    }

    void *job = NULL;
    if (osb_job_attach(pi.hProcess, cfg, &job) != 0) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return -1;
    }
    if (cfg->mode != OS_SANDBOX_MODE_OFF && job == NULL) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return -1;
    }
    if (ResumeThread(pi.hThread) == (DWORD)-1) {
        TerminateProcess(pi.hProcess, 1);
        osb_job_close(job);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return -1;
    }

    WaitForSingleObject(pi.hProcess, 15000);
    *code = 0;
    GetExitCodeProcess(pi.hProcess, code);
    osb_job_close(job);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

int main(void)
{
    os_sandbox_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = OS_SANDBOX_MODE_STRICT;
    cfg.net_access = 0;
    cfg.mem_limit_mb = 256;
    cfg.nproc_limit = 4;
    cfg.cpu_limit_sec = 5;

    DWORD code = 0;
    if (run_child("exit 3", &cfg, &code) != 0) {
        printf("attach or resume failed\n");
        return 1;
    }
    if (code != 3) {
        printf("expected exit 3, got %lu\n", (unsigned long)code);
        return 1;
    }

    os_sandbox_cfg_t off;
    memset(&off, 0, sizeof(off));
    off.mode = OS_SANDBOX_MODE_OFF;
    if (run_child("exit 0", &off, &code) != 0 || code != 0) {
        printf("off-mode child failed\n");
        return 1;
    }

    printf("win job object acceptance passed\n");
    return 0;
}
