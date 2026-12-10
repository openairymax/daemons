// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file os_sandbox_mac.c
// @brief macOS sandbox mechanism: seatbelt profile + resource limits
//
// The policy decisions (mode, workspace, network, fail-closed precheck) live
// in os_sandbox.c; this file renders the resolved policy into a seatbelt
// profile and applies it to the calling process, which the shell child then
// inherits across exec.
//
// Fail-closed: a profile that cannot be applied rejects the execution instead
// of falling back to an unsandboxed child.

#include "os_sandbox.h"
#include "svc_logger.h"

#if defined(__APPLE__)

#include <sandbox.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif

#define MAC_PROFILE_CAP 4096

static int mac_append(char *buf, size_t cap, size_t *off, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *off) {
        return -1;
    }
    *off += (size_t)n;
    return 0;
}

/* Seatbelt string literals use double quotes; escape the two characters
 * that would otherwise terminate or corrupt the profile. */
static int mac_quote(char *buf, size_t cap, size_t *off, const char *path)
{
    if (mac_append(buf, cap, off, "\"") != 0) {
        return -1;
    }
    for (const char *p = path; *p; p++) {
        if (*p == '"' || *p == '\\') {
            if (mac_append(buf, cap, off, "\\%c", *p) != 0) {
                return -1;
            }
        } else if (mac_append(buf, cap, off, "%c", *p) != 0) {
            return -1;
        }
    }
    return mac_append(buf, cap, off, "\"");
}

static int mac_rlimit(const os_sandbox_cfg_t *cfg)
{
    struct rlimit rl;

    rl.rlim_cur = 0;
    rl.rlim_max = 0;
    (void)setrlimit(RLIMIT_CORE, &rl);

    if (cfg->nofile_limit > 0) {
        rl.rlim_cur = cfg->nofile_limit;
        rl.rlim_max = cfg->nofile_limit;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            return -1;
        }
    }
    if (cfg->nproc_limit > 0) {
        rl.rlim_cur = cfg->nproc_limit;
        rl.rlim_max = cfg->nproc_limit;
        if (setrlimit(RLIMIT_NPROC, &rl) != 0) {
            return -1;
        }
    }
    if (cfg->cpu_limit_sec > 0) {
        rl.rlim_cur = cfg->cpu_limit_sec;
        rl.rlim_max = cfg->cpu_limit_sec;
        if (setrlimit(RLIMIT_CPU, &rl) != 0) {
            return -1;
        }
    }
    return 0;
}

static const char *const k_mac_ro[] = {
    "/usr", "/bin", "/sbin", "/System", "/Library", "/etc", "/private/etc",
    "/opt", "/dev", "/private/var/db/dyld", NULL,
};

static int mac_reads(char *buf, size_t cap, size_t *off, const os_sandbox_cfg_t *cfg)
{
    if (cfg->mode == OS_SANDBOX_MODE_WORKSPACE) {
        return mac_append(buf, cap, off, "(allow file-read*)\n");
    }
    if (mac_append(buf, cap, off, "(allow file-read*") != 0) {
        return -1;
    }
    for (size_t i = 0; k_mac_ro[i] != NULL; i++) {
        if (mac_append(buf, cap, off, " (subpath ") != 0 ||
            mac_quote(buf, cap, off, k_mac_ro[i]) != 0 ||
            mac_append(buf, cap, off, ")") != 0) {
            return -1;
        }
    }
    if (cfg->workspace[0] &&
        (mac_append(buf, cap, off, " (subpath ") != 0 ||
         mac_quote(buf, cap, off, cfg->workspace) != 0 ||
         mac_append(buf, cap, off, ")") != 0)) {
        return -1;
    }
    return mac_append(buf, cap, off, " (literal \"/\") (literal \"/tmp\"))\n");
}

static int mac_writes(char *buf, size_t cap, size_t *off, const os_sandbox_cfg_t *cfg)
{
    if (mac_append(buf, cap, off, "(allow file-write*") != 0) {
        return -1;
    }
    if (cfg->workspace[0] &&
        (mac_append(buf, cap, off, " (subpath ") != 0 ||
         mac_quote(buf, cap, off, cfg->workspace) != 0 ||
         mac_append(buf, cap, off, ")") != 0)) {
        return -1;
    }
    return mac_append(buf, cap, off,
                      " (subpath \"/tmp\") (subpath \"/private/tmp\")"
                      " (subpath \"/private/var/folders\")"
                      " (literal \"/dev/null\") (literal \"/dev/stdout\")"
                      " (literal \"/dev/stderr\") (literal \"/dev/tty\"))\n");
}

static int mac_profile(char *buf, size_t cap, const os_sandbox_cfg_t *cfg)
{
    size_t off = 0;
    if (mac_append(buf, cap, &off,
                   "(version 1)\n(deny default)\n"
                   "(allow process-fork)\n(allow process-exec*)\n"
                   "(allow signal (target self))\n"
                   "(allow sysctl-read)\n(allow mach-lookup)\n") != 0 ||
        mac_reads(buf, cap, &off, cfg) != 0 ||
        mac_writes(buf, cap, &off, cfg) != 0) {
        return -1;
    }
    if (cfg->net_access &&
        mac_append(buf, cap, &off, "(allow network*)\n") != 0) {
        return -1;
    }
    return 0;
}

int osb_apply_mac(const os_sandbox_cfg_t *cfg)
{
    if (osb_precheck(1, cfg) != 0) {
        return -1;
    }
    if (mac_rlimit(cfg) != 0) {
        SVC_LOG_ERROR("os_sandbox: rlimit apply failed");
        return -1;
    }
    if (cfg->mem_limit_mb > 0) {
        SVC_LOG_WARN("os_sandbox: macOS has no address-space rlimit; "
                     "memory ceiling not enforced");
    }

    char profile[MAC_PROFILE_CAP];
    if (mac_profile(profile, sizeof(profile), cfg) != 0) {
        SVC_LOG_ERROR("os_sandbox: seatbelt profile overflow");
        return -1;
    }

    char *err = NULL;
    if (sandbox_init(profile, 0, &err) != 0) {
        SVC_LOG_ERROR("os_sandbox: seatbelt init failed: %s",
                      err ? err : "unknown");
        if (err) {
            sandbox_free_error(err);
        }
        return -1;
    }
    return 0;
}

#else

typedef int osb_mac_anchor_t;

#endif /* __APPLE__ */
