// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file os_sandbox.c
// @brief shell_run sandbox policy mapping (config -> commons native sandbox)
//
// Policy layer only: maps AIRY_TOOL_SANDBOX_* environment/configuration to
// airy_native_sandbox_t and delegates the mechanism (Landlock filesystem
// rules + seccomp BPF deny-list) to commons/platform_sandbox (the SSoT,
// §204). This file additionally owns:
// - rlimit shaping (RLIMIT_AS/NOFILE/NPROC/CPU/CORE) - policy knobs absent
//   from the commons mechanism on purpose
// - the cross-platform lexical path confinement for file tools
//   (os_sandbox_fs_confine), which also protects hosts without Landlock
//
// Fail-closed semantics (require_landlock / STRICT without Landlock) are
// decided here before handing control to the mechanism layer.
//
// Platform support: the policy knobs and fail-closed decisions are shared;
// the mechanism is per platform - Landlock + seccomp + rlimits on Linux,
// seatbelt profiles on macOS, a job object on Windows. fs confinement is
// cross-platform and lexical.

#include "os_sandbox_internal.h"
#include "airy_memory.h"
#include "error.h"
#include "svc_logger.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <direct.h>
#include <windows.h>
#define osb_getcwd _getcwd
#else
#include <sys/stat.h>
#include <unistd.h>
#define osb_getcwd getcwd
#endif

int os_fs_realpath(const char *path, char *out, size_t cap);

/* 平台无关的失败关闭判据：STRICT 模式或显式要求 Landlock 时，缺少
 * Landlock 必须拒绝执行，而不是降级为无沙箱。 */
int osb_precheck(int ll_ok, const os_sandbox_cfg_t *cfg)
{
    if (!cfg || cfg->mode == OS_SANDBOX_MODE_OFF)
        return 0;
    if (!ll_ok && (cfg->mode == OS_SANDBOX_MODE_STRICT || cfg->require_landlock))
        return -1;
    return 0;
}

/* 解析正整数环境变量：未设置、非数字、非正或超过上限时返回 0，
 * 保持「0 = 不限制」的默认语义，避免把非法配置当成放行或误设。 */
static uint64_t env_pos(const char *name, uint64_t max)
{
    const char *s = getenv(name);
    if (!s || !s[0]) {
        return 0;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v == 0 || v > max) {
        SVC_LOG_WARN("os_sandbox: ignoring invalid %s='%s'", name, s);
        return 0;
    }
    return (uint64_t)v;
}

void os_sandbox_cfg_from_env(os_sandbox_cfg_t *cfg)
{
    AIRY_MEMSET(cfg, 0, sizeof(*cfg));
    cfg->mode = OS_SANDBOX_MODE_WORKSPACE;
    cfg->net_access = 1;

    const char *mode = getenv("AIRY_TOOL_SANDBOX_MODE");
    if (mode) {
        if (strcmp(mode, "off") == 0) {
            cfg->mode = OS_SANDBOX_MODE_OFF;
        } else if (strcmp(mode, "strict") == 0) {
            cfg->mode = OS_SANDBOX_MODE_STRICT;
            cfg->net_access = 0;
        } else {
            cfg->mode = OS_SANDBOX_MODE_WORKSPACE;
        }
    }

    const char *ws = getenv("AIRY_TOOL_SANDBOX_WORKSPACE");
    if (ws && ws[0]) {
        if (os_fs_realpath(ws, cfg->workspace, sizeof(cfg->workspace)) != 0) {
            snprintf(cfg->workspace, sizeof(cfg->workspace), "%s", ws);
        }
    } else if (osb_getcwd(cfg->workspace, sizeof(cfg->workspace)) == NULL) {
        cfg->workspace[0] = '\0';
    }

    const char *net = getenv("AIRY_TOOL_SANDBOX_NET");
    if (net && cfg->mode == OS_SANDBOX_MODE_STRICT) {
        if (strcmp(net, "0") != 0 && strcmp(net, "false") != 0) {
            SVC_LOG_WARN("os_sandbox: ignoring AIRY_TOOL_SANDBOX_NET=%s under STRICT", net);
        }
    } else if (net) {
        cfg->net_access = (strcmp(net, "0") != 0 && strcmp(net, "false") != 0) ? 1 : 0;
    }

    const char *rq = getenv("AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK");
    if (rq) {
        cfg->require_landlock = (strcmp(rq, "0") != 0 && strcmp(rq, "false") != 0) ? 1 : 0;
    }

    /* 资源上限：0 表示不限制。MB 上限取 1 TiB，避免左移溢出。 */
    cfg->mem_limit_mb = env_pos("AIRY_TOOL_SANDBOX_MEM_MB", 1ULL << 20);
    cfg->nofile_limit = (uint32_t)env_pos("AIRY_TOOL_SANDBOX_NOFILE", UINT32_MAX);
    cfg->nproc_limit = (uint32_t)env_pos("AIRY_TOOL_SANDBOX_NPROC", UINT32_MAX);
    cfg->cpu_limit_sec = (uint32_t)env_pos("AIRY_TOOL_SANDBOX_CPU_SEC", UINT32_MAX);
}

/* STRICT 模式只读白名单：系统可执行/库/配置目录 + /dev（设备节点；
 * /dev/null 的写在共用 rw 尾表中单独叠加）。 */
static const char *const k_strict_ro_paths[] = {
    "/bin", "/sbin", "/usr", "/lib", "/lib64", "/lib32", "/libx32", "/etc", "/opt", "/dev", NULL,
};

static int osb_workspace_ok(const char *path)
{
#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? 0 : -1;
#else
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
#endif
}

int os_sandbox_plan(const os_sandbox_cfg_t *cfg, os_sandbox_plan_t *plan)
{
    if (!cfg || !plan) {
        return AIRY_ERR_SANDBOX_UNAVAILABLE;
    }
    AIRY_MEMSET(plan, 0, sizeof(*plan));
    airy_native_sandbox_init(&plan->native);
    if (cfg->mode == OS_SANDBOX_MODE_OFF) {
        return 0;
    }
    if (cfg->mode != OS_SANDBOX_MODE_WORKSPACE && cfg->mode != OS_SANDBOX_MODE_STRICT) {
        SVC_LOG_ERROR("os_sandbox: invalid mode=%d — refusing to run", (int)cfg->mode);
        return AIRY_ERR_SANDBOX_UNAVAILABLE;
    }
    if (cfg->workspace[0] == '\0' ||
        os_fs_realpath(cfg->workspace, plan->workspace, sizeof(plan->workspace)) != 0 ||
        osb_workspace_ok(plan->workspace) != 0) {
        SVC_LOG_ERROR("os_sandbox: workspace unavailable — refusing unsandboxed run");
        return AIRY_ERR_SANDBOX_UNAVAILABLE;
    }

    /* 平台无关装配：外部工具与内置 shell/git 共用同一份策略，避免
     * allow_no_landlock/读写路径在不同入口漂移。 */
    plan->native.enabled = 1;
    plan->native.deny_network = cfg->net_access ? 0 : 1;
    plan->native.global_read = (cfg->mode == OS_SANDBOX_MODE_WORKSPACE) ? 1 : 0;
    plan->native.ro_paths = (cfg->mode == OS_SANDBOX_MODE_STRICT) ? k_strict_ro_paths : NULL;
    /* WORKSPACE 允许无 Landlock 时降级 seccomp+rlimit；STRICT 或显式
     * require_landlock 时由机制层失败关闭。 */
    plan->native.allow_no_landlock =
        (cfg->mode == OS_SANDBOX_MODE_WORKSPACE && !cfg->require_landlock) ? 1 : 0;
    plan->rw_paths[0] = plan->workspace;
#ifndef _WIN32
    /* 外部工具与 shell 重定向普遍依赖临时目录与 /dev/null。 */
    plan->rw_paths[1] = "/tmp";
    plan->rw_paths[2] = "/dev/null";
#endif
    plan->native.rw_paths = plan->rw_paths;
    return 0;
}

int os_sandbox_apply(const os_sandbox_cfg_t *cfg)
{
    if (!cfg || cfg->mode == OS_SANDBOX_MODE_OFF) {
        return 0;
    }
    os_sandbox_plan_t plan;
    int prc = os_sandbox_plan(cfg, &plan);
    if (prc != 0) {
        return prc;
    }
#if defined(__linux__)
    return osb_apply_linux(cfg);
#elif defined(__APPLE__)
    return osb_apply_mac(cfg);
#elif defined(_WIN32)
    return osb_apply_win(cfg);
#else
    SVC_LOG_ERROR("os_sandbox: mode=%d has no mechanism on this platform, refusing to run",
                  (int)cfg->mode);
    return AIRY_ERR_SANDBOX_UNAVAILABLE;
#endif
}

/* ------------------------------------------------------------------
 * File-tool path confinement (cross-platform).
 *
 * Unlike os_sandbox_apply() (which confines shell subprocesses through
 * Landlock on Linux), this confines individual file-tool operations
 * lexically so it also protects hosts without Landlock: macOS, Windows
 * and Linux kernels without Landlock all get workspace confinement for
 * fs_read/fs_write/fs_edit/fs_list/fs_delete/fs_glob/fs_grep.
 * ------------------------------------------------------------------ */

#ifndef OS_FS_PATH_MAX
#ifdef PATH_MAX
#define OS_FS_PATH_MAX PATH_MAX
#else
#define OS_FS_PATH_MAX 4096
#endif
#endif

/* Confine depth cap for the strip-segment loop (deepest existing
 * ancestor search); also bounds the number of remembered tail segments. */
#define OS_FS_CONFINE_MAX_DEPTH 128

int os_fs_realpath(const char *path, char *out, size_t cap)
{
#if defined(_WIN32)
    return _fullpath(out, path, cap) != NULL ? 0 : -1;
#else
    /* POSIX realpath() requires a caller buffer of at least PATH_MAX
     * bytes; glibc fortify aborts the process on smaller ones (observed
     * with a 512-byte workspace buffer). Resolve into an
     * implementation-allocated buffer instead and fail - never
     * truncate - when the canonical path does not fit: a truncated
     * path would defeat the sandbox prefix check. */
    char *real = realpath(path, NULL);
    if (!real) {
        return -1;
    }
    size_t len = strlen(real);
    if (len >= cap) {
        AIRY_FREE(real);
        return -1;
    }
    AIRY_MEMCPY(out, real, len + 1);
    AIRY_FREE(real);
    return 0;
#endif
}

/* Canonical workspace for file-tool confinement. Same environment inputs
 * as os_sandbox_cfg_from_env(), read independently so non-Linux hosts
 * (where cfg_from_env pins mode to OFF) still get confinement. */
static int fs_confine_workspace(char *ws, size_t cap)
{
    const char *env = getenv("AIRY_TOOL_SANDBOX_WORKSPACE");
    if (env && env[0] != '\0') {
        if (os_fs_realpath(env, ws, cap) == 0) {
            return 0;
        }
        /* Not canonicalizable (e.g. dangling path): use verbatim, the
         * prefix check below then fails closed for anything that does
         * not literally live underneath it. */
        int pr = snprintf(ws, cap, "%s", env);
        return (pr >= 0 && (size_t)pr < cap) ? 0 : -1;
    }
    if (osb_getcwd(ws, cap) == NULL) {
        return -1;
    }
    return 0;
}

/* Candidate must be the workspace itself or live underneath it. */
static int fs_confine_check_prefix(const char *cand, const char *ws, const char *orig_path,
                                   char *resolved, size_t resolved_cap)
{
    size_t n = strlen(ws);
#if defined(_WIN32)
    if (_strnicmp(cand, ws, n) != 0) {
#else
    if (strncmp(cand, ws, n) != 0) {
#endif
        SVC_LOG_WARN("os_sandbox: path escapes workspace sandbox: '%s'", orig_path);
        return -1;
    }
    char next = cand[n];
    if (next != '\0' && next != '/'
#if defined(_WIN32)
        && next != '\\'
#endif
    ) {
        /* Sibling name sharing a prefix (e.g. /ws vs /ws-private). */
        SVC_LOG_WARN("os_sandbox: path escapes workspace sandbox: '%s'", orig_path);
        return -1;
    }
    int pr = snprintf(resolved, resolved_cap, "%s", cand);
    if (pr < 0 || (size_t)pr >= resolved_cap) {
        return -1;
    }
    return 0;
}

int os_sandbox_fs_confine(const char *path, int for_write, char *resolved, size_t resolved_cap)
{
    if (!path || path[0] == '\0' || !resolved || resolved_cap == 0) {
        return -1;
    }

    const char *mode_env = getenv("AIRY_TOOL_SANDBOX_MODE");
    if (mode_env && strcmp(mode_env, "off") == 0) {
        int pr = snprintf(resolved, resolved_cap, "%s", path);
        return (pr >= 0 && (size_t)pr < resolved_cap) ? 0 : -1;
    }

    char ws[OS_FS_PATH_MAX];
    if (fs_confine_workspace(ws, sizeof(ws)) != 0 || ws[0] == '\0') {
        SVC_LOG_WARN("os_sandbox: cannot resolve workspace, refusing path '%s'", path);
        return -1;
    }

    int is_abs = (path[0] == '/');
#if defined(_WIN32)
    if ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z')) {
        if (path[1] == ':' || path[1] == '/' || path[1] == '\\') {
            is_abs = 1;
        }
    }
#endif

    char work[OS_FS_PATH_MAX];
    int pr;
    if (is_abs) {
        pr = snprintf(work, sizeof(work), "%s", path);
    } else {
        pr = snprintf(work, sizeof(work), "%s/%s", ws, path);
    }
    if (pr < 0 || (size_t)pr >= sizeof(work)) {
        return -1;
    }

    /* Strip trailing separators so realpath sees the real leaf. */
    size_t wl = strlen(work);
    while (wl > 1 && (work[wl - 1] == '/'
#if defined(_WIN32)
                      || work[wl - 1] == '\\'
#endif
                      )) {
        work[--wl] = '\0';
    }

    /* Fast path: the full path already exists - realpath canonicalizes
     * it (resolving any symlink) and the prefix check confines it. */
    char base[OS_FS_PATH_MAX];
    if (os_fs_realpath(work, base, sizeof(base)) == 0) {
        return fs_confine_check_prefix(base, ws, path, resolved, resolved_cap);
    }

    /* The path does not exist (yet). For reads this is not an error at
     * this layer: confinement only decides *where* access is allowed;
     * existence is reported by the subsequent I/O (a read of a missing
     * file yields ENOENT -> NOT_FOUND instead of a misleading permission
     * error). Canonicalize the deepest existing ancestor, remember the
     * stripped tail, then re-join lexically. */
    char *segs[OS_FS_CONFINE_MAX_DEPTH];
    size_t seg_count = 0;

    for (int depth = 0; depth < OS_FS_CONFINE_MAX_DEPTH; depth++) {
        if (os_fs_realpath(work, base, sizeof(base)) == 0) {
            break;
        }
        if (errno != ENOENT && errno != ENOTDIR) {
            SVC_LOG_WARN("os_sandbox: cannot resolve path '%s' (errno=%d)", path, errno);
            return -1;
        }
        char *cut = strrchr(work, '/');
#if defined(_WIN32)
        char *cut_bk = strrchr(work, '\\');
        if (cut_bk > cut) {
            cut = cut_bk;
        }
#endif
        if (!cut) {
            SVC_LOG_WARN("os_sandbox: cannot anchor path '%s' inside workspace", path);
            return -1;
        }
        if (seg_count >= OS_FS_CONFINE_MAX_DEPTH) {
            return -1;
        }
        segs[seg_count++] = cut + 1;
        if (cut == work) {
            work[1] = '\0'; /* keep the root itself ("/") */
        } else {
            *cut = '\0';
        }
        if (work[0] == '\0') {
            return -1;
        }
    }
    if (seg_count >= OS_FS_CONFINE_MAX_DEPTH) {
        SVC_LOG_WARN("os_sandbox: path '%s' too deep to confine", path);
        return -1;
    }

    /* Lexical normalization of base + tail: "." dropped, ".." pops one
     * segment, popping past the root means escape. Without this step a
     * tail containing ".." could re-form a string that passes the
     * textual prefix check while actually resolving outside. */
    char norm[OS_FS_PATH_MAX];
    pr = snprintf(norm, sizeof(norm), "%s", base);
    if (pr < 0 || (size_t)pr >= sizeof(norm)) {
        return -1;
    }
    for (size_t i = seg_count; i-- > 0;) {
        const char *s = segs[i];
        if (s[0] == '\0' || strcmp(s, ".") == 0) {
            continue;
        }
        if (strcmp(s, "..") == 0) {
            char *p = strrchr(norm, '/');
            if (!p) {
                SVC_LOG_WARN("os_sandbox: path escapes workspace sandbox: '%s'", path);
                return -1;
            }
            if (p == norm) {
                norm[1] = '\0'; /* "/.." stays at the root */
            } else {
                *p = '\0';
            }
            continue;
        }
        {
            /* snprintf must not alias source and destination. */
            char joined[OS_FS_PATH_MAX];
            pr = snprintf(joined, sizeof(joined), "%s/%s", norm, s);
            if (pr < 0 || (size_t)pr >= sizeof(joined)) {
                return -1;
            }
            AIRY_MEMCPY(norm, joined, (size_t)pr + 1);
        }
    }

    return fs_confine_check_prefix(norm, ws, path, resolved, resolved_cap);
}

int os_sandbox_fs_workspace(char *ws, size_t cap)
{
    if (!ws || cap == 0) {
        return -1;
    }
    return fs_confine_workspace(ws, cap);
}
