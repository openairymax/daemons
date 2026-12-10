// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file os_sandbox_win.c
// @brief Windows sandbox mechanism: job object with resource and UI limits
//
// Windows has no fork: the shell runner creates the child suspended, attaches
// it to a job object built from the resolved policy, then resumes it. The job
// owns process-count, memory, CPU-time, UI and kill-on-close containment.
// Filesystem and network isolation for arbitrary child programs have no
// equivalent here without AppContainer; file tools still get lexical
// workspace confinement from os_sandbox_fs_confine, and the network policy is
// reported as advisory rather than silently claimed.
//
// Fail-closed: if the job cannot be created, configured or assigned, the
// caller refuses to run the command.

#include "os_sandbox_internal.h"
#include "svc_logger.h"

#if defined(_WIN32)

#include <windows.h>
#include <stdint.h>
#include <string.h>

static int win_job_ui(HANDLE job)
{
    /* UI restrictions live in their own information class; the extended
     * limit structure has no such field (C2039 on every SDK). */
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
    memset(&ui, 0, sizeof(ui));
    ui.UIRestrictionsClass =
        JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
        JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES |
        JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
        JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS;
    return SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui,
                                   sizeof(ui)) ? 0 : -1;
}

static int win_job_set(HANDLE job, const os_sandbox_cfg_t *cfg)
{
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof(li));

    DWORD flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

    if (cfg->nproc_limit > 0) {
        li.BasicLimitInformation.ActiveProcessLimit = cfg->nproc_limit;
        flags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    }
    if (cfg->mem_limit_mb > 0) {
        uint64_t bytes = cfg->mem_limit_mb << 20;
        if (bytes > (uint64_t)SIZE_MAX) {
            return -1;
        }
        li.ProcessMemoryLimit = (SIZE_T)bytes;
        flags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    }
    if (cfg->cpu_limit_sec > 0) {
        li.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart =
            (LONGLONG)cfg->cpu_limit_sec * 10000000LL;
        flags |= JOB_OBJECT_LIMIT_PROCESS_TIME;
    }

    li.BasicLimitInformation.LimitFlags = flags;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li,
                                 sizeof(li))) {
        return -1;
    }
    if (cfg->mode == OS_SANDBOX_MODE_STRICT && win_job_ui(job) != 0) {
        return -1;
    }
    return 0;
}

int osb_job_attach(void *proc, const os_sandbox_cfg_t *cfg, void **job)
{
    if (!job) {
        return -1;
    }
    *job = NULL;
    if (!cfg || cfg->mode == OS_SANDBOX_MODE_OFF) {
        return 0;
    }
    if (!proc) {
        return -1;
    }

    HANDLE h = CreateJobObjectA(NULL, NULL);
    if (!h) {
        SVC_LOG_ERROR("os_sandbox: CreateJobObject failed (%lu)", GetLastError());
        return -1;
    }
    if (win_job_set(h, cfg) != 0 ||
        !AssignProcessToJobObject(h, (HANDLE)proc)) {
        SVC_LOG_ERROR("os_sandbox: job setup or assignment failed (%lu)",
                      GetLastError());
        CloseHandle(h);
        return -1;
    }
    if (cfg->net_access == 0) {
        SVC_LOG_WARN("os_sandbox: job objects do not restrict network; "
                     "network policy is advisory on Windows");
    }
    *job = h;
    return 0;
}

void osb_job_close(void *job)
{
    if (job) {
        CloseHandle((HANDLE)job);
    }
}

int osb_apply_win(const os_sandbox_cfg_t *cfg)
{
    /* The job handle must stay open for the lifetime of the process:
     * JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE would terminate us on close. */
    static HANDLE self_job;

    if (!cfg || cfg->mode == OS_SANDBOX_MODE_OFF || self_job) {
        return 0;
    }
    void *job = NULL;
    if (osb_job_attach(GetCurrentProcess(), cfg, &job) != 0) {
        return -1;
    }
    self_job = (HANDLE)job;
    return 0;
}

#else

typedef int osb_win_anchor_t;

#endif /* _WIN32 */
