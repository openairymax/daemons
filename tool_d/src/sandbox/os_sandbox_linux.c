// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file os_sandbox_linux.c
// @brief Linux sandbox mechanism: rlimits + Landlock + seccomp (commons SSoT)
//
// The policy decisions (mode, workspace, network, fail-closed precheck) live
// in os_sandbox.c; this file only maps a resolved policy onto the Linux
// mechanism. rlimits are shaped here because the commons native sandbox
// deliberately owns no resource-limit vocabulary.
//
// Fail-closed: STRICT or require_landlock without Landlock is rejected
// before any partial isolation is applied.

#include "os_sandbox_internal.h"
#include "platform_sandbox.h"
#include "svc_logger.h"

#if defined(__linux__)

/* STRICT 模式只读白名单：系统可执行/库/配置目录 + /dev（设备节点；
 * /dev/null 的写在共用 rw 尾表中单独叠加）。 */
static const char *const k_strict_ro_paths[] = {
    "/bin", "/sbin", "/usr", "/lib", "/lib64", "/lib32", "/libx32", "/etc", "/opt", "/dev", NULL,
};

/* 两模式共用写路径尾表：/tmp（临时文件）+ /dev/null（shell 重定向
 * 常规目标）；workspace 头插在 apply 中，空 workspace 时仅尾表生效。 */
static const char *const k_rw_tail[] = { "/tmp", "/dev/null", NULL };

int osb_apply_linux(const os_sandbox_cfg_t *cfg)
{
    int ll_ok = airy_native_sandbox_landlock_available();
    if (osb_precheck(ll_ok, cfg) != 0) {
        SVC_LOG_ERROR("os_sandbox: mode=%d requires Landlock, unavailable",
                      (int)cfg->mode);
        return -1;
    }

    if (osb_rl_apply(cfg, 1) != 0) {
        SVC_LOG_ERROR("os_sandbox: rlimit apply failed");
        return -1;
    }

    const char *rw[4];
    size_t n = 0;
    if (cfg->workspace[0]) {
        rw[n++] = cfg->workspace;
    }
    for (size_t i = 0; k_rw_tail[i] != NULL; i++) {
        rw[n++] = k_rw_tail[i];
    }
    rw[n] = NULL;

    airy_native_sandbox_t sb;
    airy_native_sandbox_init(&sb);
    sb.enabled = 1;
    sb.deny_network = !cfg->net_access;
    sb.global_read = (cfg->mode == OS_SANDBOX_MODE_WORKSPACE) ? 1 : 0;
    sb.ro_paths = (cfg->mode == OS_SANDBOX_MODE_STRICT) ? k_strict_ro_paths : NULL;
    sb.rw_paths = rw;
    /* precheck 已拒绝“STRICT/require_landlock 且无 Landlock”，能走到这里
     * 说明策略允许降级：内核无 Landlock 时保留 seccomp+rlimit 而不是让
     * 整次 shell 执行失败（Linux 6.6 厂商内核常未启用 Landlock）。 */
    sb.allow_no_landlock = 1;

    if (airy_native_sandbox_apply(&sb) != 0) {
        SVC_LOG_ERROR("os_sandbox: native sandbox apply failed");
        return -1;
    }
    if (!ll_ok) {
        SVC_LOG_WARN("os_sandbox: Landlock unavailable, degraded to "
                     "seccomp-only isolation; set "
                     "AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK=1 to fail closed "
                     "instead");
    }
    return 0;
}

#else

typedef int osb_linux_anchor_t;

#endif /* __linux__ */
