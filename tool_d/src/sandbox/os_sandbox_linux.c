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

int osb_apply_linux(const os_sandbox_cfg_t *cfg)
{
    os_sandbox_plan_t plan;
    if (os_sandbox_plan(cfg, &plan) != 0) {
        return -1;
    }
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

    if (airy_native_sandbox_apply(&plan.native) != 0) {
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
