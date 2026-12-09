// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_gw_acl_defaults.c
 * @brief gateway 外部身份默认授权回归（0.1.21 §45.23 P0-6）。
 *
 * external 身份未经认证，写盘与命令执行必须默认拒绝：fs_write / fs_edit /
 * shell_run 三条规则缺一即等于把远端请求提升为宿主写权限。本用例直接调用
 * gw_acl_register_defaults()，在真实 ACL 引擎上断言 deny/allow，并验证
 * AIRY_GATEWAY_ACL_ALLOW_EDIT 是唯一的显式放行开关。
 */

#include "gateway_d_internal.h"

#include "daemon_security.h"

#include <stdio.h>
#include <stdlib.h>

static int failed;

#define CHECK(cond, msg)                 \
    do {                                 \
        if (!(cond)) {                   \
            printf("FAIL: %s\n", msg);   \
            failed++;                    \
        }                                \
    } while (0)

#define EXPECT(tool, action, want_ok, msg)                                  \
    do {                                                                    \
        int rc = daemon_check_tool_permission("external", tool, action);    \
        printf("  %-10s %-8s -> %d (want %s)\n", tool, action, rc,          \
               (want_ok) ? "allow" : "deny");                               \
        CHECK(((rc == 0) == (want_ok)), msg);                               \
    } while (0)

int main(void)
{
    daemon_security_config_t cfg;
    airy_err_t err = 0;

    unsetenv("AIRY_GATEWAY_ACL_ALLOW_WRITE");
    unsetenv("AIRY_GATEWAY_ACL_ALLOW_EDIT");
    unsetenv("AIRY_GATEWAY_ACL_ALLOW_SHELL");

    cfg.sanitize_level = SANITIZE_LEVEL_HIGH;
    cfg.sanitizer_rules_path = NULL;
    cfg.permission_rules_path = NULL;
    /* 机制层的权限总开关沿用历史字段名 enable_permission_cache。 */
    cfg.enable_permission_cache = true;
    cfg.enable_vault = false;
    cfg.vault_provider = NULL;
    cfg.enable_audit_logging = false;
    cfg.audit_log_dir = NULL;

    CHECK(daemon_security_init(&cfg, &err) == 0, "security init should succeed");
    gw_acl_register_defaults();

    EXPECT("fs_read", "read", true, "fs_read should be allowed by default");
    EXPECT("fs_list", "list", true, "fs_list should be allowed by default");
    EXPECT("web_fetch", "read", true, "web_fetch should be allowed by default");
    EXPECT("fs_glob", "read", true, "fs_glob should be allowed by default");
    EXPECT("fs_grep", "read", true, "fs_grep should be allowed by default");
    EXPECT("web_search", "query", true, "web_search should be allowed by default");

    EXPECT("fs_write", "write", false, "fs_write must be denied by default");
    EXPECT("fs_edit", "write", false, "fs_edit must be denied by default");
    EXPECT("shell_run", "execute", false, "shell_run must be denied by default");

    setenv("AIRY_GATEWAY_ACL_ALLOW_EDIT", "1", 1);
    gw_acl_register_defaults();
    EXPECT("fs_edit", "write", true, "explicit opt-in should allow fs_edit");
    EXPECT("fs_write", "write", false, "opt-in for edit must not widen fs_write");
    unsetenv("AIRY_GATEWAY_ACL_ALLOW_EDIT");

    daemon_security_shutdown();

    if (failed != 0) {
        printf("gw acl defaults: FAILED (%d)\n", failed);
        return 1;
    }
    printf("gw acl defaults: all checks passed\n");
    return 0;
}
