// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file test_os_sandbox.c
// @brief os_sandbox（Landlock + seccomp + rlimit）单元测试
//
// 覆盖：
// - Landlock 可用性探测
// - WORKSPACE 模式：系统目录只读、工作区可写、/tmp 可写
// - STRICT 模式：非白名单路径读/写均被拒绝
// - seccomp：unshare/mount 等特权 syscall 返回 EPERM
// - OFF 模式：不施加限制
// - 环境变量构造配置

#include "sandbox/os_sandbox.h"
#include "platform_sandbox.h"
#include "error.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond, msg)               \
    do {                               \
        if (cond) {                    \
            printf("PASS: %s\n", msg); \
        } else {                       \
            printf("FAIL: %s\n", msg); \
            g_failures++;              \
        }                              \
    } while (0)

#define CHECK_ERRNO(cond, msg)                        \
    do {                                              \
        int _e = errno;                               \
        if (cond) {                                   \
            printf("PASS: %s\n", msg);                \
        } else {                                      \
            printf("FAIL: %s (errno=%d)\n", msg, _e); \
            g_failures++;                             \
        }                                             \
    } while (0)

/* CI-2：PID 隔离，避免 ctest -j 并行互踩 */
static char k_ws[256];

/* 宿主 Landlock ABI 探测结果：机制存在与否决定各用例的期望值分支，
 * 断言不得假定内核配置。 */
static int g_landlock;

static int run_in_sandbox(const os_sandbox_cfg_t *cfg, int (*action)(void))
{
    pid_t pid = fork();
    if (pid < 0) {
        return -999;
    }
    if (pid == 0) {
        if (os_sandbox_apply(cfg) != 0) {
            _exit(126);
        }
        int rc = action();
        _exit(rc);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int act_echo_ok(void)
{
    return system("echo hello > /dev/null") == 0 ? 0 : 1;
}

static int act_write_workspace(void)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/probe.txt", k_ws);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return 1;
    }
    close(fd);
    unlink(path);
    return 0;
}

static int act_write_system(void)
{
    /* 写用户主目录（用户有写权限）应被 Landlock 拒绝（工作区外写禁止）。
     * 用 $HOME 而非 /etc：非 root 下 /etc 本就不可写，无法区分沙箱效果。 */
    const char *home = getenv("HOME");
    if (!home || !home[0]) {
        home = "/root";
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/.airy_sandbox_probe_should_fail", home);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        close(fd);
        unlink(path);
        return 0;
    }
    return 1;
}

static int act_read_system(void)
{

    FILE *f = fopen("/proc/version", "r");
    if (!f) {
        return 1;
    }
    fclose(f);
    return 0;
}

static int act_read_home_ok(void)
{

    FILE *f = fopen("/etc/passwd", "r");
    if (!f) {
        return 1;
    }
    fclose(f);
    return 0;
}

static int act_unshare(void)
{

    return unshare(CLONE_NEWNS) == 0 ? 0 : 1;
}

static int act_mount(void)
{

    return mount("none", "/tmp", "tmpfs", 0, NULL) == 0 ? 0 : 1;
}

static int act_write_tmp(void)
{
    /* CI-2：PID 隔离，避免 ctest -j 并行互踩 */
    char path[128];
    snprintf(path, sizeof(path), "/tmp/airy_sb_tmp_probe_%d", (int)getpid());
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return 1;
    }
    close(fd);
    unlink(path);
    return 0;
}

static int act_ptrace(void)
{

    return ptrace(PTRACE_TRACEME, 0, NULL, NULL) == 0 ? 0 : 1;
}

static void test_landlock_probe(void)
{
    printf("== test_landlock_probe ==\n");
    /* 机制探测归位 commons SSoT（§204）；策略侧只消费其布尔结果。
     * 探测只承诺 0/1，可用性本身随宿主内核而定。 */
    int ll = airy_native_sandbox_landlock_available();
    CHECK(ll == 0 || ll == 1, "landlock probe answers a boolean");
}

static void test_env_config(void)
{
    printf("== test_env_config ==\n");
    setenv("AIRY_TOOL_SANDBOX_MODE", "strict", 1);
    setenv("AIRY_TOOL_SANDBOX_NET", "0", 1);
    setenv("AIRY_TOOL_SANDBOX_WORKSPACE", k_ws, 1);
    os_sandbox_cfg_t cfg;
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.mode == OS_SANDBOX_MODE_STRICT, "mode parsed as strict");
    CHECK(cfg.net_access == 0, "strict disables net");
    CHECK(strcmp(cfg.workspace, k_ws) == 0, "workspace parsed");
    unsetenv("AIRY_TOOL_SANDBOX_MODE");
    unsetenv("AIRY_TOOL_SANDBOX_NET");
    unsetenv("AIRY_TOOL_SANDBOX_WORKSPACE");

    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.mode == OS_SANDBOX_MODE_WORKSPACE, "default mode workspace");
    CHECK(cfg.net_access == 1, "default net on (workspace)");
}

static void test_require_landlock_env(void)
{
    printf("== test_require_landlock_env ==\n");
    os_sandbox_cfg_t cfg;
    unsetenv("AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK");
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.require_landlock == 0, "require_landlock defaults to off");

    setenv("AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK", "1", 1);
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.require_landlock == 1, "require_landlock=1 parsed");

    setenv("AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK", "true", 1);
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.require_landlock == 1, "require_landlock=true parsed");

    setenv("AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK", "0", 1);
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.require_landlock == 0, "require_landlock=0 parsed");

    setenv("AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK", "false", 1);
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.require_landlock == 0, "require_landlock=false parsed");

    unsetenv("AIRY_TOOL_SANDBOX_REQUIRE_LANDLOCK");
    /* 本用例只覆盖环境装配；失败关闭行为见 test_landlock_gate 与
     * test_strict_mode。 */
}

/* 读取子进程内的 RLIMIT_NOFILE，验证资源上限确实被 apply 落实。 */
static int act_nofile(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return 1;
    }
    return (rl.rlim_cur == 64 && rl.rlim_max == 64) ? 0 : 1;
}

static int act_nofile_high(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return 1;
    }
    return rl.rlim_cur <= rl.rlim_max ? 0 : 1;
}

/* P1-21：四个资源旋钮此前从未由环境填充，rlimit 形同虚设。 */
static void test_rlimit_env(void)
{
    printf("== test_rlimit_env ==\n");
    os_sandbox_cfg_t cfg;
    setenv("AIRY_TOOL_SANDBOX_MEM_MB", "256", 1);
    setenv("AIRY_TOOL_SANDBOX_NOFILE", "64", 1);
    setenv("AIRY_TOOL_SANDBOX_NPROC", "32", 1);
    setenv("AIRY_TOOL_SANDBOX_CPU_SEC", "5", 1);
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.mem_limit_mb == 256, "mem limit parsed");
    CHECK(cfg.nofile_limit == 64, "nofile limit parsed");
    CHECK(cfg.nproc_limit == 32, "nproc limit parsed");
    CHECK(cfg.cpu_limit_sec == 5, "cpu limit parsed");

    setenv("AIRY_TOOL_SANDBOX_MEM_MB", "0", 1);
    setenv("AIRY_TOOL_SANDBOX_NOFILE", "abc", 1);
    setenv("AIRY_TOOL_SANDBOX_NPROC", "-3", 1);
    setenv("AIRY_TOOL_SANDBOX_CPU_SEC", "999999999999999999999", 1);
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.mem_limit_mb == 0, "zero means unlimited");
    CHECK(cfg.nofile_limit == 0, "non-numeric rejected");
    CHECK(cfg.nproc_limit == 0, "negative rejected");
    CHECK(cfg.cpu_limit_sec == 0, "overflow rejected");

    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = OS_SANDBOX_MODE_WORKSPACE;
    cfg.net_access = 1;
    cfg.nofile_limit = 64;
    snprintf(cfg.workspace, sizeof(cfg.workspace), "%s", k_ws);
    CHECK(run_in_sandbox(&cfg, act_nofile) == 0, "rlimit applied to sandboxed child");

    cfg.nofile_limit = 1000000000;
    CHECK(run_in_sandbox(&cfg, act_nofile_high) == 0,
          "limit above hard cap is clamped, not rejected");

    unsetenv("AIRY_TOOL_SANDBOX_MEM_MB");
    unsetenv("AIRY_TOOL_SANDBOX_NOFILE");
    unsetenv("AIRY_TOOL_SANDBOX_NPROC");
    unsetenv("AIRY_TOOL_SANDBOX_CPU_SEC");
}

static void test_workspace_mode(void)
{
    printf("== test_workspace_mode ==\n");
    os_sandbox_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = OS_SANDBOX_MODE_WORKSPACE;
    cfg.net_access = 1;
    snprintf(cfg.workspace, sizeof(cfg.workspace), "%s", k_ws);

    CHECK(run_in_sandbox(&cfg, act_echo_ok) == 0, "echo works in sandbox");
    CHECK(run_in_sandbox(&cfg, act_write_workspace) == 0, "write to workspace allowed");
    CHECK(run_in_sandbox(&cfg, act_write_tmp) == 0, "write to /tmp allowed");
    /* 工作区外写的内核层拦截依赖 Landlock；缺席时该层降级为
     * seccomp+rlimit，词法层仍由 os_sandbox_fs_confine 拦截。 */
    CHECK(run_in_sandbox(&cfg, act_write_system) == (g_landlock ? 1 : 0),
          "out-of-workspace write follows the Landlock ABI");
    CHECK(run_in_sandbox(&cfg, act_read_home_ok) == 0, "read /etc allowed (global read)");
    CHECK(run_in_sandbox(&cfg, act_unshare) == 1, "unshare denied by seccomp");
    CHECK(run_in_sandbox(&cfg, act_mount) == 1, "mount denied by seccomp");
    CHECK(run_in_sandbox(&cfg, act_ptrace) == 1, "ptrace denied by seccomp");
}

static void test_strict_mode(void)
{
    printf("== test_strict_mode ==\n");
    os_sandbox_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = OS_SANDBOX_MODE_STRICT;
    cfg.net_access = 0;
    snprintf(cfg.workspace, sizeof(cfg.workspace), "%s", k_ws);

    if (!g_landlock) {
        /* STRICT 无机制可用时必须在 apply 阶段拒绝，而非降级放行。 */
        CHECK(run_in_sandbox(&cfg, act_echo_ok) == 126,
              "strict mode fails closed without Landlock");
        return;
    }
    CHECK(run_in_sandbox(&cfg, act_echo_ok) == 0, "echo works in strict sandbox");
    CHECK(run_in_sandbox(&cfg, act_write_workspace) == 0, "write to workspace allowed");
    CHECK(run_in_sandbox(&cfg, act_read_system) == 1, "read /proc denied (not whitelisted)");
    CHECK(run_in_sandbox(&cfg, act_write_system) == 1, "write to /etc denied");
    CHECK(run_in_sandbox(&cfg, act_unshare) == 1, "unshare denied by seccomp");
}

static void test_off_mode(void)
{
    printf("== test_off_mode ==\n");
    os_sandbox_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = OS_SANDBOX_MODE_OFF;

    CHECK(run_in_sandbox(&cfg, act_echo_ok) == 0, "echo works without sandbox");
    CHECK(run_in_sandbox(&cfg, act_write_tmp) == 0, "write to /tmp allowed without sandbox");
    CHECK(run_in_sandbox(&cfg, act_ptrace) == 0, "ptrace allowed without sandbox");
}

static void test_fs_confine(void)
{
    printf("== test_fs_confine ==\n");
    char resolved[4096];
    char path[512];

    /* Prepare probes: a file and a subdirectory inside the workspace,
     * plus a sibling directory sharing the workspace name prefix. */
    snprintf(path, sizeof(path), "%s/sub", k_ws);
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        CHECK(0, "mkdir ws/sub");
    }
    snprintf(path, sizeof(path), "%s/a.txt", k_ws);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL, "create probe file");
    if (f)
        fclose(f);

    /* CI-2：PID 隔离，避免 ctest -j 并行互踩（与工作区同名前缀的兄弟目录） */
    char k_sibling[320];
    snprintf(k_sibling, sizeof(k_sibling), "%s_priv", k_ws);
    if (mkdir(k_sibling, 0755) != 0 && errno != EEXIST) {
        CHECK(0, "mkdir sibling");
    }

    setenv("AIRY_TOOL_SANDBOX_WORKSPACE", k_ws, 1);
    unsetenv("AIRY_TOOL_SANDBOX_MODE");

    snprintf(path, sizeof(path), "%s/a.txt", k_ws);
    CHECK(os_sandbox_fs_confine("a.txt", 0, resolved, sizeof(resolved)) == 0 &&
              strcmp(resolved, path) == 0,
          "relative existing file confined into workspace");

    CHECK(os_sandbox_fs_confine(path, 0, resolved, sizeof(resolved)) == 0 &&
              strcmp(resolved, path) == 0,
          "absolute path inside workspace confined");

    CHECK(os_sandbox_fs_confine("/etc/passwd", 0, resolved, sizeof(resolved)) == -1,
          "absolute path outside workspace rejected");

    CHECK(os_sandbox_fs_confine("../escape.txt", 1, resolved, sizeof(resolved)) == -1,
          "relative '..' escape rejected");

    CHECK(os_sandbox_fs_confine("sub/../../escape.txt", 1, resolved, sizeof(resolved)) == -1,
          "lexical '..' normalization rejects escape");

    snprintf(path, sizeof(path), "%s/newdir/new.txt", k_ws);
    CHECK(os_sandbox_fs_confine(path, 1, resolved, sizeof(resolved)) == 0 &&
              strcmp(resolved, path) == 0,
          "non-existing write target anchored inside workspace");

    snprintf(path, sizeof(path), "%s/missing.txt", k_ws);
    CHECK(os_sandbox_fs_confine(path, 0, resolved, sizeof(resolved)) == 0 &&
              strcmp(resolved, path) == 0,
          "missing read target confined (NOT_FOUND left to I/O)");

    snprintf(path, sizeof(path), "%s_priv/x", k_ws);
    CHECK(os_sandbox_fs_confine(path, 1, resolved, sizeof(resolved)) == -1,
          "sibling directory sharing name prefix rejected");

    CHECK(os_sandbox_fs_confine("", 0, resolved, sizeof(resolved)) == -1,
          "empty path rejected");

    setenv("AIRY_TOOL_SANDBOX_MODE", "off", 1);
    CHECK(os_sandbox_fs_confine("/etc/passwd", 0, resolved, sizeof(resolved)) == 0 &&
              strcmp(resolved, "/etc/passwd") == 0,
          "mode=off passes paths through verbatim");
    unsetenv("AIRY_TOOL_SANDBOX_MODE");

    CHECK(os_sandbox_fs_workspace(resolved, sizeof(resolved)) == 0 &&
              strcmp(resolved, k_ws) == 0,
          "workspace root resolves to the sandbox root");

    snprintf(path, sizeof(path), "%s/a.txt", k_ws);
    unlink(path);
    snprintf(path, sizeof(path), "%s/sub", k_ws);
    rmdir(path);
    rmdir(k_sibling);
    unsetenv("AIRY_TOOL_SANDBOX_WORKSPACE");
}

/* Landlock 缺失时的失败关闭矩阵：本机通常具备 Landlock，直接跑
 * os_sandbox_apply 无法覆盖 ll_ok=0，故对纯判据做参数化验证。 */
static void test_landlock_gate(void)
{
    printf("== test_landlock_gate ==\n");
    os_sandbox_cfg_t cfg = {0};

    cfg.mode = OS_SANDBOX_MODE_STRICT;
    CHECK(osb_precheck(0, &cfg) == -1, "strict without Landlock fails closed");
    CHECK(osb_precheck(1, &cfg) == 0, "strict with Landlock is allowed");

    cfg.mode = OS_SANDBOX_MODE_WORKSPACE;
    cfg.require_landlock = 1;
    CHECK(osb_precheck(0, &cfg) == -1, "require_landlock without Landlock fails closed");
    CHECK(osb_precheck(1, &cfg) == 0, "require_landlock with Landlock is allowed");
    cfg.require_landlock = 0;
    CHECK(osb_precheck(0, &cfg) == 0, "workspace degrades without Landlock");

    cfg.mode = OS_SANDBOX_MODE_OFF;
    cfg.require_landlock = 1;
    CHECK(osb_precheck(0, &cfg) == 0, "off mode never refuses");
}

static void test_plan_unified(void)
{
    printf("== test_plan_unified ==\n");
    os_sandbox_cfg_t cfg;
    os_sandbox_plan_t plan;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = OS_SANDBOX_MODE_WORKSPACE;
    CHECK(os_sandbox_plan(&cfg, &plan) == AIRY_ERR_SANDBOX_UNAVAILABLE,
          "empty workspace fails assembly");
    snprintf(cfg.workspace, sizeof(cfg.workspace), "/nonexistent/airy_ws_%d", (int)getpid());
    CHECK(os_sandbox_plan(&cfg, &plan) == AIRY_ERR_SANDBOX_UNAVAILABLE,
          "missing workspace fails assembly");
    snprintf(cfg.workspace, sizeof(cfg.workspace), "%s", k_ws);
    CHECK(os_sandbox_plan(&cfg, &plan) == 0 && plan.native.enabled &&
              plan.native.allow_no_landlock == 1, "workspace allows fallback");
    cfg.mode = OS_SANDBOX_MODE_STRICT;
    CHECK(os_sandbox_plan(&cfg, &plan) == 0 && plan.native.allow_no_landlock == 0,
          "strict forbids fallback");
    cfg.mode = OS_SANDBOX_MODE_OFF;
    CHECK(os_sandbox_plan(&cfg, &plan) == 0 && !plan.native.enabled, "off disables native");
    setenv("AIRY_TOOL_SANDBOX_MODE", "strict", 1);
    setenv("AIRY_TOOL_SANDBOX_NET", "1", 1);
    os_sandbox_cfg_from_env(&cfg);
    CHECK(cfg.net_access == 0, "strict ignores network override");
    unsetenv("AIRY_TOOL_SANDBOX_MODE");
    unsetenv("AIRY_TOOL_SANDBOX_NET");
}

int main(void)
{
    /* CI-2：PID 隔离，避免 ctest -j 并行互踩 */
    snprintf(k_ws, sizeof(k_ws), "/tmp/airy_os_sandbox_ws_%d", (int)getpid());

    mkdir(k_ws, 0755);

    g_landlock = airy_native_sandbox_landlock_available();

    test_landlock_probe();
    test_landlock_gate();
    test_plan_unified();
    test_env_config();
    test_require_landlock_env();
    test_rlimit_env();
    test_workspace_mode();
    test_strict_mode();
    test_off_mode();
    test_fs_confine();

    rmdir(k_ws);

    printf("\n%s: %d failures\n", g_failures ? "FAILED" : "OK", g_failures);
    return g_failures ? 1 : 0;
}
