// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file gw_acl.c
 * @brief gateway_d ACL 域：外部协议默认授权策略。
 *
 * 策略与机制分离：ACL 引擎（daemon_security）只提供机制，本域集中登记
 * gateway 对 "external" 身份的默认策略；主装配域只负责在 PEP 初始化后
 * 触发一次登记。
 */

#include "gateway_d_internal.h"

#include "daemon_security.h"
#include "svc_logger.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief Register default ACL rules for external protocols (fail-closed
 *        requires explicit authorization)
 *
 * External protocol requests use the unified identity "external" (see
 * gateway_business_handler.c). 只读/低风险能力默认放行，写文件与执行命令
 * 默认拒绝：external 身份未经认证，默认授予 fs_write/shell_run 等于把
 * 任意远端请求提升为宿主写入与命令执行。需要时由部署方显式打开：
 *   - AIRY_GATEWAY_ACL_ALLOW_WRITE=true|1
 *   - AIRY_GATEWAY_ACL_ALLOW_SHELL=true|1
 *
 * Must run after daemon_security initialization (daemon_dome_init_pep).
 */

static bool gw_acl_env_enabled(const char *name)
{
    const char *v = getenv(name);
    return v && (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
}

void gw_acl_register_defaults(void)
{
    daemon_security_add_acl_rule("external", "fs_read", true);
    daemon_security_add_acl_rule("external", "fs_list", true);

    daemon_security_add_acl_rule("external", "web_fetch", true);
    /* fs_glob/fs_grep read-only search, fs_edit controlled replacement,
     * web_search read-only web search — same trust level as the fs_* basic
     * tools, allowed by default (otherwise the LLM is ACL-blocked as soon as
     * it calls them via MCP) */
    daemon_security_add_acl_rule("external", "fs_glob", true);
    daemon_security_add_acl_rule("external", "fs_grep", true);
    daemon_security_add_acl_rule("external", "fs_edit", true);
    daemon_security_add_acl_rule("external", "web_search", true);

    /* 写文件/执行命令默认拒绝（fail-closed），仅在部署方显式开启时放行。 */
    bool write_allowed = gw_acl_env_enabled("AIRY_GATEWAY_ACL_ALLOW_WRITE");
    bool shell_allowed = gw_acl_env_enabled("AIRY_GATEWAY_ACL_ALLOW_SHELL");
    daemon_security_add_acl_rule("external", "fs_write", write_allowed);
    daemon_security_add_acl_rule("external", "shell_run", shell_allowed);

    SVC_LOG_INFO("Phase 3: Gateway ACL defaults registered "
                 "(external: fs_read/fs_list ALLOW, fs_write=%s, shell_run=%s)",
                 write_allowed ? "ALLOW" : "DENY", shell_allowed ? "ALLOW" : "DENY");
}
