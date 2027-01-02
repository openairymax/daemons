/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/* @file os_sandbox.h */


#ifndef AIRY_RT_TOOL_OS_SANDBOX_H
#define AIRY_RT_TOOL_OS_SANDBOX_H

#include <stddef.h>
#include <stdint.h>

#include "os_fs.h"
#include "platform_sandbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Sandbox modes (mirroring the Landlock filesystem sandbox of Codex
 * linux-sandbox):
 * - OFF: no OS-level isolation (only existing timeout/output truncation),
 *   for platforms without a sandbox-capable kernel
 * - WORKSPACE: global read-only + workspace writable (default; shell
 *   commands can read the system and the workspace, but any write/delete
 *   to system dirs is denied by Landlock)
 * - STRICT: only system base paths + workspace readable/executable,
 *   workspace writable; network disabled by default */
typedef enum {
    OS_SANDBOX_MODE_OFF = 0,
    OS_SANDBOX_MODE_WORKSPACE = 1,
    OS_SANDBOX_MODE_STRICT = 2,
} os_sandbox_mode_t;

typedef struct os_sandbox_cfg {
    os_sandbox_mode_t mode;
    char workspace[1024];
    int net_access;
    int require_landlock;
    uint64_t mem_limit_mb;
    uint32_t nofile_limit;
    uint32_t nproc_limit;
    uint32_t cpu_limit_sec;
} os_sandbox_cfg_t;

/* Landlock availability probe: airy_native_sandbox_landlock_available()
 * (commons/platform_sandbox, the mechanism SSoT, §204). */

/* Build a default config from environment variables:
 *   AIRY_TOOL_SANDBOX_MODE=off|workspace|strict (default workspace)
 *   AIRY_TOOL_SANDBOX_WORKSPACE=<absolute path> (default getcwd)
 *   AIRY_TOOL_SANDBOX_NET=0|1                   (overrides net_access)
 *   AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK=0|1      (fail closed when Landlock
 *       is unavailable instead of degrading to rlimit+seccomp only)
 *   AIRY_TOOL_SANDBOX_MEM_MB=<0..1048576>       (RLIMIT_AS, 0 = unlimited)
 *   AIRY_TOOL_SANDBOX_NOFILE=<count>            (RLIMIT_NOFILE, 0 = unlimited)
 *   AIRY_TOOL_SANDBOX_NPROC=<count>             (RLIMIT_NPROC, 0 = unlimited)
 *   AIRY_TOOL_SANDBOX_CPU_SEC=<seconds>         (RLIMIT_CPU, 0 = unlimited)
 * Invalid or out-of-range values are logged and treated as 0 (unlimited). */
void os_sandbox_cfg_from_env(os_sandbox_cfg_t *cfg);

/* Unified policy-to-mechanism plan shared by built-in shell/git and external
 * executor paths. Validates the workspace (mode != OFF requires an existing
 * canonicalizable workspace) and fills the native sandbox policy once, so the
 * two execution paths cannot drift. Returns 0 on success, or
 * AIRY_ERR_SANDBOX_UNAVAILABLE when assembly cannot be honoured. */
typedef struct os_sandbox_plan {
    airy_native_sandbox_t native;
    char workspace[1024];
    const char *rw_paths[4];
} os_sandbox_plan_t;

int os_sandbox_plan(const os_sandbox_cfg_t *cfg, os_sandbox_plan_t *plan);

/* Call before executing the sandboxed command.
 * Linux: applied in the child after fork, before exec - rlimit + seccomp +
 * Landlock. macOS: seatbelt profile applied in the child before exec.
 * Windows: the calling process is attached to a job object (the parent
 * shell runner attaches the created child instead, see osb_job_attach).
 * Returns 0 on success; negative on failure (fail-closed: the caller
 * should refuse to execute).
 * Note: mode==STRICT returns failure when Landlock is unavailable (strict
 * mode does not allow degradation); mode==WORKSPACE degrades gracefully
 * when Landlock is unavailable (returns 0, logs a warning) unless
 * cfg->require_landlock is set, in which case it fails closed. The same
 * knob applies to the no-Landlock-support builds. */
int os_sandbox_apply(const os_sandbox_cfg_t *cfg);

#ifdef _WIN32
/* Windows mechanism: create a job object holding the resolved resource and
 * UI limits, then assign `proc` to it. `proc` must be a suspended process
 * handle; the caller resumes it after a successful attach. On success
 * `*job` receives the job handle and must be released with osb_job_close()
 * once the child exits. mode==OFF leaves `*job` NULL and returns 0.
 * Returns 0 on success, -1 when the job cannot be created, configured or
 * assigned (fail-closed). */
int osb_job_attach(void *proc, const os_sandbox_cfg_t *cfg, void **job);
void osb_job_close(void *job);
#endif

/* Pure fail-closed gate: with ll_ok describing the Landlock probe, returns
 * -1 when the requested policy cannot be honoured without Landlock (STRICT
 * mode or require_landlock set), 0 otherwise. Kept separate from
 * os_sandbox_apply() so the decision is testable on hosts where Landlock
 * happens to be available. */
int osb_precheck(int ll_ok, const os_sandbox_cfg_t *cfg);

/* Resolve a tool-supplied path against the workspace sandbox and write the
 * canonical result into `resolved`. Unlike os_sandbox_apply() (which only
 * confines shell subprocesses via Landlock), this confines individual file
 * tool operations lexically, so it also works on platforms without
 * Landlock (macOS, Windows, kernels without Landlock).
 *
 * Behavior:
 * - AIRY_TOOL_SANDBOX_MODE=off: `resolved` receives `path` verbatim,
 *   return 0 (sandboxing disabled).
 * - Otherwise the workspace is taken from AIRY_TOOL_SANDBOX_WORKSPACE
 *   (canonicalized), falling back to the current working directory.
 * - for_write == 0: `path` must resolve inside the workspace; a missing
 *   path is confined normally and its absence is reported by the
 *   subsequent I/O (e.g. fs_read returns NOT_FOUND, not a permission
 *   error).
 * - for_write == 1: same confinement; `for_write` documents the access
 *   intent (the deepest existing ancestor is canonicalized and the
 *   non-existing tail re-appended, so creating new files inside the
 *   workspace works; the joined result is lexically normalized and must
 *   stay inside the workspace).
 *
 * Returns 0 on success (path confined, `resolved` filled); -1 when the
 * path escapes the workspace or resolution fails (fail-closed). */
int os_sandbox_fs_confine(const char *path, int for_write, char *resolved,
                          size_t resolved_cap);

/* Resolve the canonical workspace root used by fs confinement (the
 * AIRY_TOOL_SANDBOX_WORKSPACE entry canonicalized, or the current
 * working directory when unset). Same resolution rules as
 * os_sandbox_fs_confine(); returns 0 on success, -1 on failure.
 * Fail-closed on `cap`: a root that does not fit yields -1, never a
 * truncated result. */
int os_sandbox_fs_workspace(char *ws, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_TOOL_OS_SANDBOX_H */
