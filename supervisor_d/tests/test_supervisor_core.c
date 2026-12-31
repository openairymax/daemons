// SPDX-FileCopyrightText: 2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_supervisor_core.c
 * @brief supervisor_d 核心单元测试：退避曲线 / JSON 提取 / 声明解析 /
 *        健康探测 / 控制口往返。
 *
 * 被测四源件（decl/proc/ctrl/net）直接编入（不含 main.c）。全平台腿
 * 覆盖退避封顶、JSON 字段提取、内置缺省表、空转探测与端点裁剪；POSIX
 * 腿覆盖 profile.env 双遍解析（含 BIN_/EP_ 外部进程托管声明）、env 回
 * 落、UDS/TCP 探活、假死强杀收割链路与控制口 health_check / shutdown
 * 往返。
 */

#include "supervisor_d_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define TEST_OK() \
    do { printf("  %-46s PASS\n", __func__); return 0; } while (0)
#define TEST_FAIL(msg) \
    do { printf("  %-46s FAIL: %s\n", __func__, msg); return -1; } while (0)
#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) TEST_FAIL(msg); } while (0)

#ifndef _WIN32
static char g_dir[160];
static char g_ep[192];

static int mk_tmpdir(void)
{
    snprintf(g_dir, sizeof(g_dir), "/tmp/sup_test_%d", (int)getpid());
    if (mkdir(g_dir, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

static void rm_tmpdir(void)
{
    char p[224];
    snprintf(p, sizeof(p), "%s/config/profile.env", g_dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/config", g_dir);
    rmdir(p);
    snprintf(p, sizeof(p), "%s/sup.sock", g_dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/probe.sock", g_dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/nope.sock", g_dir);
    unlink(p);
    rmdir(g_dir);
}

static void env_clear(void)
{
    unsetenv("AIRY_HOME");
    unsetenv("AIRY_RUNTIME_DIR");
    unsetenv("AIRY_SUPERVISOR_SOCK");
    unsetenv("AIRYRT_SUP_TICK_MS");
    unsetenv("AIRYRT_SUP_BACKOFF_BASE_MS");
    unsetenv("AIRYRT_SUP_BACKOFF_MAX_MS");
    unsetenv("AIRYRT_SUP_MAX_ATTEMPTS");
    unsetenv("AIRYRT_SUP_LIVENESS_TICKS");
    unsetenv("AIRYRT_SUP_ADMIT_RETRY_MS");
    unsetenv("AIRYRT_ADMIT_CMD");
    unsetenv("AIRY_SUPERVISOR_NO_RESPAWN");
}

/* 控制口客户端子进程：连接 g_ep，发单行请求，按断言词判定退出码 */
static void client_roundtrip(const char *req, const char *n1, const char *n2,
                             const char *n3)
{
    int fd = sup_uds_conn(g_ep, -1);
    if (fd < 0)
        _exit(3);
    struct timeval tv = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (write(fd, req, strlen(req)) != (ssize_t)strlen(req))
        _exit(4);
    char buf[512];
    size_t tot = 0;
    for (;;) {
        ssize_t n = read(fd, buf + tot, sizeof(buf) - 1 - tot);
        if (n <= 0)
            break;
        tot += (size_t)n;
        if (memchr(buf, '\n', tot) || tot + 1 >= sizeof(buf))
            break;
    }
    buf[tot] = '\0';
    int ok = (!n1 || strstr(buf, n1)) && (!n2 || strstr(buf, n2)) &&
             (!n3 || strstr(buf, n3));
    _exit(ok ? 0 : 5);
}
#endif /* !_WIN32 */

/* ---- 全平台腿 ---- */

static int t_backoff(void)
{
    sup_ctx_t ctx;
    sup_proc_t p;
    memset(&ctx, 0, sizeof(ctx));
    memset(&p, 0, sizeof(p));
    ctx.backoff_base_ms = 1000;
    ctx.backoff_max_ms = 30000;
    const int fc[] = {1, 2, 3, 4, 5, 6, 20};
    const long long want[] = {1000, 2000, 4000, 8000, 16000, 30000, 30000};
    for (size_t i = 0; i < sizeof(fc) / sizeof(fc[0]); i++) {
        p.fail_count = fc[i];
        if (sup_backoff_ms(&ctx, &p) != want[i])
            TEST_FAIL("default curve");
    }
    ctx.backoff_base_ms = 100;
    ctx.backoff_max_ms = 250;
    const int fc2[] = {1, 2, 3};
    const long long want2[] = {100, 200, 250};
    for (size_t i = 0; i < sizeof(fc2) / sizeof(fc2[0]); i++) {
        p.fail_count = fc2[i];
        if (sup_backoff_ms(&ctx, &p) != want2[i])
            TEST_FAIL("custom cap");
    }
    TEST_OK();
}

static int t_json_basic(void)
{
    char out[64];
    TEST_ASSERT(sup_json_field("{\"name\":\"gateway_d\"}", "name",
                               out, sizeof(out)) == 0 &&
                strcmp(out, "gateway_d") == 0, "plain field");
    TEST_ASSERT(sup_json_field("{\"name\" : \"gateway_d\"}", "name",
                               out, sizeof(out)) == 0 &&
                strcmp(out, "gateway_d") == 0, "colon spacing");
    TEST_ASSERT(sup_json_field("{\"msg\":\"a\\\"b\"}", "msg",
                               out, sizeof(out)) == 0 &&
                strcmp(out, "a\"b") == 0, "escape unquote");
    TEST_OK();
}

static int t_json_errs(void)
{
    char out[64];
    TEST_ASSERT(sup_json_field("{\"other\":\"x\"}", "name",
                               out, sizeof(out)) == -1, "missing key");
    TEST_ASSERT(sup_json_field("{\"name\":7}", "name",
                               out, sizeof(out)) == -1, "non-string");
    TEST_ASSERT(sup_json_field("{\"name\":\"abc", "name",
                               out, sizeof(out)) == -1, "unterminated");
    TEST_ASSERT(sup_json_field("{\"name\":\"gateway_d\"}", "name",
                               out, 4) == 0 && strcmp(out, "gat") == 0,
                "truncation");
    TEST_OK();
}

static int t_decl_defaults(void)
{
    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    TEST_ASSERT(sup_decl_defaults(&ctx) == 0, "defaults failed");
    TEST_ASSERT(ctx.count == 14, "count != 14");
    TEST_ASSERT(strcmp(ctx.procs[0].name, "gateway_d") == 0 &&
                ctx.procs[0].role == SUP_ROLE_CORE, "procs[0] core");
    TEST_ASSERT(strcmp(ctx.procs[12].name, "notify_d") == 0 &&
                ctx.procs[12].role == SUP_ROLE_AUX, "procs[12] aux");
    /* 0.1.21 D3：aux 表补入 maths_d，随 supervisor 调谐拉起 */
    TEST_ASSERT(strcmp(ctx.procs[13].name, "maths_d") == 0 &&
                ctx.procs[13].role == SUP_ROLE_AUX, "procs[13] maths aux");
    TEST_ASSERT(sup_proc_find(&ctx, "cupolas_d") == 9, "cupolas index");
    TEST_ASSERT(sup_proc_find(&ctx, "ghost_d") == -1, "ghost found");
    TEST_ASSERT(sup_proc_find(&ctx, "") == -1, "empty found");
    TEST_ASSERT(sup_proc_find(&ctx, NULL) == -1, "NULL found");
    TEST_OK();
}

static int t_health_noop(void)
{
    sup_ctx_t ctx;
    sup_proc_t p;
    memset(&ctx, 0, sizeof(ctx));
    memset(&p, 0, sizeof(p));
    snprintf(p.name, sizeof(p.name), "noop_d");
    p.pid = SUP_PID_INVALID;
    p.state = SUP_ST_BACKOFF;
    p.dead_ticks = 7;
    ctx.liveness_ticks = 3;
    sup_health_tick(&ctx, &p);
    TEST_ASSERT(p.state == SUP_ST_BACKOFF, "state changed");
    TEST_ASSERT(p.dead_ticks == 7, "dead_ticks changed");
    TEST_OK();
}

/* S-P2-03：就绪 = 全部 CORE 处于 RUNNING（进程活 + 端点可达），AUX 不计数；
 * 边沿只在迁移时记账一次，丢失就绪立即记账、恢复后清除。 */
static int t_ready_core(void)
{
    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    sup_ready_t r = sup_ready_core(&ctx);
    TEST_ASSERT(r.core_total == 0 && r.core_ready == 0, "empty ctx");

    ctx.count = 4;
    ctx.procs[0].role = SUP_ROLE_CORE;
    ctx.procs[0].state = SUP_ST_RUNNING;
    ctx.procs[1].role = SUP_ROLE_CORE;
    ctx.procs[1].state = SUP_ST_STARTING;
    ctx.procs[2].role = SUP_ROLE_AUX;
    ctx.procs[2].state = SUP_ST_RUNNING;
    ctx.procs[3].role = SUP_ROLE_CORE;
    ctx.procs[3].state = SUP_ST_RUNNING;
    r = sup_ready_core(&ctx);
    TEST_ASSERT(r.core_total == 3, "aux counted as startup dependency");
    TEST_ASSERT(r.core_ready == 2, "core_ready");

    ctx.procs[1].state = SUP_ST_RUNNING;
    ctx.ready_deadline = sup_now_ms() + 60000;
    sup_ready_tick(&ctx);
    TEST_ASSERT(ctx.ready_said == 1 && ctx.unready_said == 0, "ready edge");
    sup_ready_tick(&ctx);
    TEST_ASSERT(ctx.ready_said == 1, "edge re-recorded");

    ctx.procs[0].state = SUP_ST_BACKOFF;
    sup_ready_tick(&ctx);
    TEST_ASSERT(ctx.unready_said == 1 && ctx.ready_said == 0, "loss not reported");

    ctx.procs[0].state = SUP_ST_RUNNING;
    sup_ready_tick(&ctx);
    TEST_ASSERT(ctx.ready_said == 1 && ctx.unready_said == 0, "recovery");
    TEST_OK();
}

/* 端点字面量裁剪（net.c 机制件，两腿皆跑） */
static int t_ep_split(void)
{
    char host[128], port[16];

    TEST_ASSERT(sup_ep_split("127.0.0.1:7788", host, sizeof(host), port,
                             sizeof(port)) == 0, "split ok");
    TEST_ASSERT(strcmp(host, "127.0.0.1") == 0, "host seg");
    TEST_ASSERT(strcmp(port, "7788") == 0, "port seg");
    TEST_ASSERT(sup_ep_split("7788", host, sizeof(host), port,
                             sizeof(port)) == -1, "no colon");
    TEST_ASSERT(sup_ep_split(":7788", host, sizeof(host), port,
                             sizeof(port)) == -1, "empty host");
    TEST_ASSERT(sup_ep_split("127.0.0.1:7788", host, 4, port,
                             sizeof(port)) == -1, "host too small");
    TEST_OK();
}

/* ---- POSIX 腿 ---- */

#ifndef _WIN32

static int t_decl_load(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char cfg[192], pf[224], sockp[224];
    snprintf(cfg, sizeof(cfg), "%s/config", g_dir);
    if (mkdir(cfg, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir config");
    snprintf(pf, sizeof(pf), "%s/profile.env", cfg);
    FILE *f = fopen(pf, "w");
    if (!f)
        TEST_FAIL("open profile.env");
    fputs("AIRYRT_LAUNCH_CORE=gateway_d llm_d\n", f);
    fputs("AIRYRT_LAUNCH_AUX=cupolas_d\n", f);
    fputs("AIRYRT_LAUNCH_ARGS_gateway_d=--verbose --port 9000\n", f);
    fputs("AIRYRT_LAUNCH_ARGS_ghost_d=--ignored\n", f);
    fclose(f);

    snprintf(sockp, sizeof(sockp), "%s/sup.sock", g_dir);
    setenv("AIRY_HOME", g_dir, 1);
    setenv("AIRY_RUNTIME_DIR", g_dir, 1);
    setenv("AIRY_SUPERVISOR_SOCK", sockp, 1);
    setenv("AIRYRT_SUP_TICK_MS", "1234", 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    TEST_ASSERT(sup_decl_load(&ctx) == 0, "load failed");
    TEST_ASSERT(ctx.count == 3, "count != 3");
    int gi = sup_proc_find(&ctx, "gateway_d");
    TEST_ASSERT(gi == 0 && ctx.procs[gi].role == SUP_ROLE_CORE,
                "gateway_d core");
    TEST_ASSERT(strcmp(ctx.procs[gi].args, "--verbose --port 9000") == 0,
                "gateway_d args");
    int li = sup_proc_find(&ctx, "llm_d");
    TEST_ASSERT(li == 1 && ctx.procs[li].args[0] == '\0' &&
                ctx.procs[li].role == SUP_ROLE_CORE, "llm_d core/noargs");
    int ci = sup_proc_find(&ctx, "cupolas_d");
    TEST_ASSERT(ci == 2 && ctx.procs[ci].role == SUP_ROLE_AUX,
                "cupolas_d aux");
    TEST_ASSERT(sup_proc_find(&ctx, "ghost_d") == -1, "ghost registered");
    TEST_ASSERT(ctx.tick_ms == 1234, "tick env");
    TEST_ASSERT(strcmp(ctx.ctrl_ep, sockp) == 0, "ctrl_ep env");
    TEST_ASSERT(strcmp(ctx.runtime_dir, g_dir) == 0, "runtime_dir env");

    env_clear();
    rm_tmpdir();
    TEST_OK();
}

static int t_decl_overrides(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char cfg[192], pf[224];
    snprintf(cfg, sizeof(cfg), "%s/config", g_dir);
    if (mkdir(cfg, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir config");
    snprintf(pf, sizeof(pf), "%s/profile.env", cfg);
    FILE *f = fopen(pf, "w");
    if (!f)
        TEST_FAIL("open profile.env");
    fputs("AIRYRT_LAUNCH_CORE=gateway_d llama_server\n", f);
    fputs("AIRYRT_LAUNCH_BIN_llama_server=/opt/ext/llama-server\n", f);
    fputs("AIRYRT_LAUNCH_EP_llama_server=tcp:11435\n", f);
    fputs("AIRYRT_LAUNCH_BIN_ghost_d=/bin/ghost\n", f);
    fputs("AIRYRT_LAUNCH_EP_ghost_d=tcp:99999\n", f);
    fputs("AIRYRT_LAUNCH_EP_gateway_d=tcp:abc\n", f);
    fputs("AIRYRT_LAUNCH_MEM_llama_server=3G\n", f);
    fputs("AIRYRT_LAUNCH_MEM_gateway_d=640K\n", f);
    fputs("AIRYRT_LAUNCH_MEM_ghost_d=1G\n", f);
    fputs("AIRYRT_LAUNCH_READY_llama_server=600\n", f);
    fputs("AIRYRT_LAUNCH_READY_gateway_d=abc\n", f);
    fclose(f);

    setenv("AIRY_HOME", g_dir, 1);
    setenv("AIRY_RUNTIME_DIR", g_dir, 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    TEST_ASSERT(sup_decl_load(&ctx) == 0, "load failed");
    TEST_ASSERT(ctx.count == 2, "ghost must not register");
    int li = sup_proc_find(&ctx, "llama_server");
    TEST_ASSERT(li >= 0, "llama_server missing");
    TEST_ASSERT(strcmp(ctx.procs[li].bin, "/opt/ext/llama-server") == 0,
                "bin override");
    TEST_ASSERT(strcmp(ctx.procs[li].sock, "tcp:11435") == 0, "ep tcp");
    int gi = sup_proc_find(&ctx, "gateway_d");
    TEST_ASSERT(gi >= 0, "gateway_d missing");
    TEST_ASSERT(ctx.procs[gi].sock[0] == '\0', "bad port must be rejected");
    char defbin[224];
    snprintf(defbin, sizeof(defbin), "%s/bin/gateway_d", g_dir);
    TEST_ASSERT(strcmp(ctx.procs[gi].bin, defbin) == 0, "default bin kept");
    TEST_ASSERT(ctx.procs[li].need == 3LL * 1024 * 1024 * 1024, "mem G");
    TEST_ASSERT(ctx.procs[gi].need == 640LL * 1024, "mem K");
    TEST_ASSERT(ctx.procs[li].ready_ms == 600000LL, "ready seconds");
    TEST_ASSERT(ctx.procs[gi].ready_ms == 0, "invalid ready kept default");
    TEST_ASSERT(sup_proc_find(&ctx, "ghost_d") == -1, "ghost mem registered");

    env_clear();
    rm_tmpdir();
    TEST_OK();
}

/* 在临时目录放一个假 airy-rt-cap：原样吐出给定的 admit JSON */
static int fake_admit(const char *body)
{
    char p[224];
    snprintf(p, sizeof(p), "%s/admit", g_dir);
    FILE *f = fopen(p, "w");
    if (!f)
        return -1;
    fprintf(f, "#!/bin/sh\nprintf '%%s' '%s'\n", body);
    fclose(f);
    if (chmod(p, 0755) != 0)
        return -1;
    setenv("AIRYRT_ADMIT_CMD", p, 1);
    return 0;
}

/* 判定映射：refuse 拦下、fit/unknown 放行、工具缺失按无策略放行 */
static int t_admit_verdict(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    sup_proc_t p;
    memset(&p, 0, sizeof(p));
    snprintf(p.name, sizeof(p.name), "%s", "llm_d");
    p.need = 1LL << 30;

    long long short_bytes = -1;
    if (fake_admit("{\"state\":\"refuse\",\"short\":4096}") != 0)
        TEST_FAIL("write admit");
    TEST_ASSERT(sup_admit_room(&p, &short_bytes) == 0, "refuse verdict");
    TEST_ASSERT(short_bytes == 4096, "short bytes");

    if (fake_admit("{\"state\":\"fit\",\"short\":0}") != 0)
        TEST_FAIL("write admit");
    TEST_ASSERT(sup_admit_room(&p, NULL) == 1, "fit verdict");

    if (fake_admit("{\"state\":\"unknown\"}") != 0)
        TEST_FAIL("write admit");
    TEST_ASSERT(sup_admit_room(&p, NULL) == 1, "unknown is not refuse");

    setenv("AIRYRT_ADMIT_CMD", "/nonexistent/airy-rt-cap", 1);
    TEST_ASSERT(sup_admit_room(&p, NULL) == -1, "missing tool");

    if (fake_admit("not-json") != 0)
        TEST_FAIL("write admit");
    TEST_ASSERT(sup_admit_room(&p, NULL) == -1, "unreadable verdict");

    p.need = 0;
    TEST_ASSERT(sup_admit_room(&p, NULL) == 1, "undeclared need");

    env_clear();
    rm_tmpdir();
    TEST_OK();
}

/* 装不下时进 WAIT：不派生、不计连败，到期重判 */
static int t_admit_wait(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    if (fake_admit("{\"state\":\"refuse\",\"short\":8589934592}") != 0)
        TEST_FAIL("write admit");

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.count = 1;
    ctx.max_attempts = 5;
    ctx.admit_retry_ms = 30000;
    snprintf(ctx.procs[0].name, sizeof(ctx.procs[0].name), "%s", "llm_d");
    snprintf(ctx.procs[0].bin, sizeof(ctx.procs[0].bin), "%s", "/bin/true");
    ctx.procs[0].role = SUP_ROLE_CORE;
    ctx.procs[0].need = 16LL << 30;
    ctx.procs[0].pid = SUP_PID_INVALID;

    TEST_ASSERT(sup_activate(&ctx, "llm_d") == -1, "activate must not start");
    TEST_ASSERT(ctx.procs[0].state == SUP_ST_WAIT, "state must be wait");
    TEST_ASSERT(ctx.procs[0].fail_count == 0, "refusal is not a failure");
    TEST_ASSERT(ctx.procs[0].pid == SUP_PID_INVALID, "not spawned");
    TEST_ASSERT(ctx.procs[0].next_ms > sup_now_ms(), "retry scheduled");

    env_clear();
    rm_tmpdir();
    TEST_OK();
}

static int t_env_scrub(void)
{
    sup_proc_t p;
    memset(&p, 0, sizeof(p));
    setenv("LD_LIBRARY_PATH", "/polluted", 1);
    setenv("LD_PRELOAD", "/polluted.so", 1);
    sup_env_scrub(&p);
    TEST_ASSERT(getenv("LD_LIBRARY_PATH") == NULL, "default must scrub path");
    TEST_ASSERT(getenv("LD_PRELOAD") == NULL, "default must scrub preload");

    snprintf(p.keepenv, sizeof(p.keepenv), "%s", "LD_LIBRARY_PATH");
    setenv("LD_LIBRARY_PATH", "/declared", 1);
    setenv("LD_PRELOAD", "/polluted.so", 1);
    sup_env_scrub(&p);
    TEST_ASSERT(getenv("LD_LIBRARY_PATH") != NULL, "declared var must survive");
    TEST_ASSERT(getenv("LD_PRELOAD") == NULL, "undeclared var must scrub");

    snprintf(p.keepenv, sizeof(p.keepenv), "%s", "LD_LIBRARY_PATHX");
    setenv("LD_LIBRARY_PATH", "/declared", 1);
    sup_env_scrub(&p);
    TEST_ASSERT(getenv("LD_LIBRARY_PATH") == NULL, "prefix must not match");

    unsetenv("LD_LIBRARY_PATH");
    unsetenv("LD_PRELOAD");
    TEST_OK();
}

static int t_decl_keepenv(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char cfg[192], pf[224];
    snprintf(cfg, sizeof(cfg), "%s/config", g_dir);
    if (mkdir(cfg, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir config");
    snprintf(pf, sizeof(pf), "%s/profile.env", cfg);
    FILE *f = fopen(pf, "w");
    if (!f)
        TEST_FAIL("open profile.env");
    fputs("AIRYRT_LAUNCH_CORE=gateway_d llama_server\n", f);
    fputs("AIRYRT_LAUNCH_KEEPENV_llama_server=LD_LIBRARY_PATH\n", f);
    fputs("AIRYRT_LAUNCH_KEEPENV_ghost_d=LD_PRELOAD\n", f);
    fclose(f);

    setenv("AIRY_HOME", g_dir, 1);
    setenv("AIRY_RUNTIME_DIR", g_dir, 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    TEST_ASSERT(sup_decl_load(&ctx) == 0, "load failed");
    int li = sup_proc_find(&ctx, "llama_server");
    TEST_ASSERT(li >= 0, "llama_server missing");
    TEST_ASSERT(strcmp(ctx.procs[li].keepenv, "LD_LIBRARY_PATH") == 0, "keepenv apply");
    int gi = sup_proc_find(&ctx, "gateway_d");
    TEST_ASSERT(gi >= 0, "gateway_d missing");
    TEST_ASSERT(ctx.procs[gi].keepenv[0] == '\0', "undeclared keeps default");

    env_clear();
    rm_tmpdir();
    TEST_OK();
}

static int t_decl_fallback(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char cfg[192], pf[224];
    snprintf(cfg, sizeof(cfg), "%s/config", g_dir);
    mkdir(cfg, 0755);
    snprintf(pf, sizeof(pf), "%s/profile.env", cfg);
    FILE *f = fopen(pf, "w");
    if (!f)
        TEST_FAIL("open profile.env");
    fputs("AIRYRT_LAUNCH_ARGS_gateway_d=--orphan\n", f); /* 无 launch 段 */
    fclose(f);
    setenv("AIRY_HOME", g_dir, 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    TEST_ASSERT(sup_decl_load(&ctx) == 0, "load failed");
    TEST_ASSERT(ctx.count == 14, "no-launch must fall back to 14");
    TEST_ASSERT(ctx.tick_ms == SUP_DEFAULT_TICK_MS, "tick default");
    TEST_ASSERT(ctx.backoff_base_ms == SUP_DEFAULT_BACKOFF_BASE_MS,
                "base default");
    TEST_ASSERT(ctx.backoff_max_ms == SUP_DEFAULT_BACKOFF_MAX_MS,
                "max default");
    TEST_ASSERT(ctx.max_attempts == SUP_DEFAULT_MAX_ATTEMPTS,
                "attempts default");
    TEST_ASSERT(ctx.liveness_ticks == SUP_DEFAULT_LIVENESS_TICKS,
                "liveness default");

    unlink(pf); /* 腿2：文件缺失 + 非法 env → 全回落 */
    setenv("AIRYRT_SUP_TICK_MS", "abc", 1);
    setenv("AIRYRT_SUP_MAX_ATTEMPTS", "-5", 1);
    memset(&ctx, 0, sizeof(ctx));
    TEST_ASSERT(sup_decl_load(&ctx) == 0, "load nofile failed");
    TEST_ASSERT(ctx.count == 14, "missing file must fall back");
    TEST_ASSERT(ctx.tick_ms == SUP_DEFAULT_TICK_MS, "bad tick falls back");
    TEST_ASSERT(ctx.max_attempts == SUP_DEFAULT_MAX_ATTEMPTS,
                "bad attempts falls back");
    TEST_ASSERT(strstr(ctx.ctrl_ep, "run/supervisor.sock") != NULL,
                "default ctrl_ep");

    env_clear();
    rm_tmpdir();
    TEST_OK();
}

/* TCP 探活三态（net.c "tcp:" 机制）：bind 未 listen 拒、listen 后通、
 * 归一化回环端点；外部进程（如推理引擎）经此通道纳入假死探测 */
static int t_probe_tcp(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(fd >= 0, "socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT(bind(fd, (const struct sockaddr *)&sa, sizeof(sa)) == 0,
                "bind");
    socklen_t sl = sizeof(sa);
    TEST_ASSERT(getsockname(fd, (struct sockaddr *)&sa, &sl) == 0, "name");
    char ep[32];
    snprintf(ep, sizeof(ep), "tcp:%u", (unsigned)ntohs(sa.sin_port));
    TEST_ASSERT(sup_probe_sock(ep) != 0, "unlistened port must fail");
    TEST_ASSERT(listen(fd, 4) == 0, "listen");
    TEST_ASSERT(sup_probe_sock(ep) == 0, "tcp probe");
    close(fd);
    TEST_OK();
}

static int t_health_sock_up(void)
{
    sup_ctx_t ctx;
    sup_proc_t p;
    memset(&ctx, 0, sizeof(ctx));
    memset(&p, 0, sizeof(p));
    snprintf(p.name, sizeof(p.name), "tool_d");
    p.pid = getpid(); /* 自身进程：真实存活 */
    p.state = SUP_ST_STARTING;
    sup_health_tick(&ctx, &p); /* sock 为空 → 仅进程存活腿 */
    TEST_ASSERT(p.state == SUP_ST_RUNNING, "not promoted");
    TEST_ASSERT(p.fail_count == 0, "fail_count set");
    TEST_OK();
}

static int t_health_probe_ok(void)
{
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    sup_ctx_t ctx;
    sup_proc_t p;
    memset(&ctx, 0, sizeof(ctx));
    memset(&p, 0, sizeof(p));
    snprintf(ctx.ctrl_ep, sizeof(ctx.ctrl_ep), "%s/probe.sock", g_dir);
    int lfd = sup_ctrl_listen(&ctx);
    TEST_ASSERT(lfd >= 0, "listen");
    snprintf(p.name, sizeof(p.name), "gateway_d");
    snprintf(p.sock, sizeof(p.sock), "%s", ctx.ctrl_ep);
    p.pid = getpid();
    p.state = SUP_ST_STARTING;
    p.dead_ticks = 2;
    ctx.liveness_ticks = 2;
    sup_health_tick(&ctx, &p);
    TEST_ASSERT(p.state == SUP_ST_RUNNING, "probe not ok");
    TEST_ASSERT(p.dead_ticks == 0, "dead_ticks not reset");
    TEST_ASSERT(p.fail_count == 0, "fail_count not reset");
    sup_ctrl_close(lfd);
    unlink(ctx.ctrl_ep);
    rm_tmpdir();
    TEST_OK();
}

static int t_health_kill(void)
{
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    pid_t child = fork();
    if (child == 0) {
        for (;;)
            pause();
    }
    TEST_ASSERT(child > 0, "fork");
    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.count = 1;
    ctx.liveness_ticks = 2;
    ctx.backoff_base_ms = 1000;
    ctx.backoff_max_ms = 30000;
    ctx.max_attempts = 5;
    sup_proc_t *p = &ctx.procs[0];
    snprintf(p->name, sizeof(p->name), "llm_d");
    snprintf(p->sock, sizeof(p->sock), "%s/nope.sock", g_dir);
    p->pid = child;
    p->state = SUP_ST_RUNNING;
    p->role = SUP_ROLE_CORE;

    sup_health_tick(&ctx, p);
    TEST_ASSERT(p->dead_ticks == 1, "dead_ticks after tick1");
    TEST_ASSERT(p->pid == child, "pid changed too early");

    sup_health_tick(&ctx, p);
    TEST_ASSERT(p->dead_ticks == 2, "dead_ticks after tick2");

    int reaped = 0;
    for (int i = 0; i < 300; i++) {
        sup_proc_reap(&ctx);
        if (p->state == SUP_ST_BACKOFF) {
            reaped = 1;
            break;
        }
        usleep(10000);
    }
    TEST_ASSERT(reaped, "reap timeout");
    TEST_ASSERT(p->fail_count == 1, "fail_count");
    TEST_ASSERT(strstr(p->last_death, "signal=9") != NULL, "last_death");
    TEST_ASSERT(p->next_ms > 0, "next_ms");
    rm_tmpdir();
    TEST_OK();
}

/* A-9：TERM 单个 CORE 守护 → 退避到期即重建（sup_next_wake_ms 提前唤醒，
 * 不等整拍）。判据：新 PID 出现且与旧 PID 不同，耗时 < 2s（远小于 10s 门限）。 */
static int t_respawn(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char logs[192];
    snprintf(logs, sizeof(logs), "%s/logs", g_dir);
    if (mkdir(logs, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir logs");
    setenv("AIRYRT_ADMIT_CMD", "/nonexistent/airy-rt-cap", 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.count = 1;
    ctx.tick_ms = 3000;
    ctx.backoff_base_ms = 100;
    ctx.backoff_max_ms = 1000;
    ctx.max_attempts = 5;
    snprintf(ctx.log_dir, sizeof(ctx.log_dir), "%s", logs);
    sup_proc_t *p = &ctx.procs[0];
    p->pid = SUP_PID_INVALID;
    snprintf(p->name, sizeof(p->name), "%s", "think_d");
    snprintf(p->bin, sizeof(p->bin), "%s", "/bin/sleep");
    snprintf(p->args, sizeof(p->args), "%s", "30");
    p->role = SUP_ROLE_CORE;

    TEST_ASSERT(sup_activate(&ctx, "think_d") == 0, "activate");
    pid_t first = p->pid;
    TEST_ASSERT(first != SUP_PID_INVALID, "not spawned");
    TEST_ASSERT(sup_next_wake_ms(&ctx) == ctx.tick_ms, "idle wake != tick");

    kill(first, SIGTERM);
    long long t0 = sup_now_ms();
    pid_t second = SUP_PID_INVALID;
    for (int i = 0; i < 300; i++) {
        sup_reconcile(&ctx);
        if (p->pid != SUP_PID_INVALID && p->pid != first) {
            second = p->pid;
            break;
        }
        usleep(20000);
    }
    long long dt = sup_now_ms() - t0;
    TEST_ASSERT(second != SUP_PID_INVALID, "respawn timeout");
    TEST_ASSERT(second != first, "pid must change");
    TEST_ASSERT(dt < 2000, "respawn slower than 2s");
    TEST_ASSERT(strstr(p->last_death, "signal=15") != NULL, "death cause kept");

    kill(second, SIGKILL);
    for (int i = 0; i < 300 && p->pid != SUP_PID_INVALID; i++) {
        sup_proc_reap(&ctx);
        usleep(10000);
    }
    rmdir(logs);
    env_clear();
    rm_tmpdir();
    TEST_OK();
}

/* A-9 回退开关：AIRY_SUPERVISOR_NO_RESPAWN=1 时 CORE 死亡转 FAILED、
 * 不自动重建；死因保留，显式 activate 仍可人工复活。 */
static int t_no_respawn(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char cfg[192], pf[224], logs[192];
    snprintf(cfg, sizeof(cfg), "%s/config", g_dir);
    if (mkdir(cfg, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir config");
    snprintf(pf, sizeof(pf), "%s/profile.env", cfg);
    FILE *f = fopen(pf, "w");
    if (!f)
        TEST_FAIL("open profile.env");
    fputs("AIRYRT_LAUNCH_CORE=think_d\n", f);
    fclose(f);
    snprintf(logs, sizeof(logs), "%s/logs", g_dir);
    if (mkdir(logs, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir logs");

    setenv("AIRY_HOME", g_dir, 1);
    setenv("AIRY_SUPERVISOR_NO_RESPAWN", "1", 1);
    setenv("AIRYRT_ADMIT_CMD", "/nonexistent/airy-rt-cap", 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    TEST_ASSERT(sup_decl_load(&ctx) == 0, "load");
    TEST_ASSERT(ctx.no_respawn == 1, "env not parsed");
    ctx.tick_ms = 100;
    ctx.backoff_base_ms = 100;
    ctx.log_dir[0] = '\0';
    snprintf(ctx.log_dir, sizeof(ctx.log_dir), "%s", logs);
    sup_proc_t *p = &ctx.procs[0];
    p->pid = SUP_PID_INVALID;
    snprintf(p->bin, sizeof(p->bin), "%s", "/bin/sleep");
    snprintf(p->args, sizeof(p->args), "%s", "30");

    TEST_ASSERT(sup_activate(&ctx, "think_d") == 0, "activate");
    pid_t first = p->pid;
    TEST_ASSERT(first != SUP_PID_INVALID, "not spawned");
    kill(first, SIGTERM);
    for (int i = 0; i < 50; i++) {
        sup_reconcile(&ctx);
        usleep(20000);
    }
    TEST_ASSERT(p->pid == SUP_PID_INVALID, "must not respawn");
    TEST_ASSERT(p->state == SUP_ST_FAILED, "state must be FAILED");
    TEST_ASSERT(strstr(p->last_death, "signal=15") != NULL, "death cause kept");

    unsetenv("AIRY_SUPERVISOR_NO_RESPAWN");
    TEST_ASSERT(sup_activate(&ctx, "think_d") == 0, "manual revive");
    pid_t again = p->pid;
    TEST_ASSERT(again != SUP_PID_INVALID && again != first, "revive pid");
    kill(again, SIGKILL);
    for (int i = 0; i < 300 && p->pid != SUP_PID_INVALID; i++) {
        sup_proc_reap(&ctx);
        usleep(10000);
    }
    rmdir(logs);
    env_clear();
    rm_tmpdir();
    TEST_OK();
}

static int t_ctrl_stale(void)
{
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.ctrl_ep, sizeof(ctx.ctrl_ep), "%s/sup.sock", g_dir);
    unlink(ctx.ctrl_ep);
    int fd1 = sup_ctrl_listen(&ctx);
    TEST_ASSERT(fd1 >= 0, "listen 1");
    close(fd1); /* 故意留 stale socket 文件 */
    int fd2 = sup_ctrl_listen(&ctx);
    TEST_ASSERT(fd2 >= 0, "stale rebind");
    struct stat st;
    TEST_ASSERT(stat(ctx.ctrl_ep, &st) == 0, "stat sock");
    TEST_ASSERT((st.st_mode & 0777) == 0600, "perm 0600");
    sup_ctrl_close(fd2);
    unlink(ctx.ctrl_ep);
    rm_tmpdir();
    TEST_OK();
}

static int t_ctrl_serve(void)
{
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(g_ep, sizeof(g_ep), "%s/sup.sock", g_dir);
    snprintf(ctx.ctrl_ep, sizeof(ctx.ctrl_ep), "%s", g_ep);
    ctx.count = 2;
    snprintf(ctx.procs[0].name, sizeof(ctx.procs[0].name), "gateway_d");
    ctx.procs[0].state = SUP_ST_RUNNING;
    ctx.procs[1].state = SUP_ST_BACKOFF;
    ctx.procs[1].fail_count = 2;
    snprintf(ctx.procs[1].name, sizeof(ctx.procs[1].name), "cupolas_d");

    /* 腿1：health_check 往返 */
    int lfd = sup_ctrl_listen(&ctx);
    TEST_ASSERT(lfd >= 0, "listen");
    pid_t c = fork();
    if (c == 0)
        client_roundtrip("{\"method\":\"health_check\",\"id\":5}\n",
                         "\"daemons\"", "gateway_d", "\"id\":5");
    TEST_ASSERT(c > 0, "fork");
    sup_ctrl_serve(&ctx, lfd, 3000);
    int st = 0;
    waitpid(c, &st, 0);
    sup_ctrl_close(lfd);
    TEST_ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "health_check leg");
    TEST_ASSERT(ctx.shutdown == 0, "shutdown leaked");

    /* 腿1b：就绪判据随状态机一并回报（S-P2-03）——两个 CORE 里一个在退避，
     * 聚合 ready 必须为 false，并给出分子分母供定位。 */
    lfd = sup_ctrl_listen(&ctx);
    TEST_ASSERT(lfd >= 0, "listen 1b");
    c = fork();
    if (c == 0)
        client_roundtrip("{\"method\":\"health_check\",\"id\":6}\n",
                         "\"ready\":false", "\"core_ready\":1",
                         "\"core_total\":2");
    TEST_ASSERT(c > 0, "fork 1b");
    sup_ctrl_serve(&ctx, lfd, 3000);
    waitpid(c, &st, 0);
    sup_ctrl_close(lfd);
    TEST_ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "ready leg");

    /* 腿2：supervisor.shutdown 受理 */
    ctx.shutdown = 0;
    lfd = sup_ctrl_listen(&ctx);
    TEST_ASSERT(lfd >= 0, "listen 2");
    c = fork();
    if (c == 0)
        client_roundtrip("{\"method\":\"supervisor.shutdown\",\"id\":7}\n",
                         "\"result\":\"ok\"", "\"id\":7", NULL);
    TEST_ASSERT(c > 0, "fork 2");
    sup_ctrl_serve(&ctx, lfd, 3000);
    waitpid(c, &st, 0);
    sup_ctrl_close(lfd);
    unlink(g_ep);
    rm_tmpdir();
    TEST_ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "shutdown leg");
    TEST_ASSERT(ctx.shutdown == 1, "shutdown not set");
    TEST_OK();
}

/* A-5：输出泵惰性建档——静默 daemon 不留 .out，有输出者文件非空且内容
 * 完整。收摊（pump_stop）读空并 join 后再判定，无时序竞态。 */
static int t_pump_lazy(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char logs[192];
    snprintf(logs, sizeof(logs), "%s/logs", g_dir);
    if (mkdir(logs, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir logs");
    unsetenv("AIRY_PREOPEN_OUT");
    setenv("AIRYRT_ADMIT_CMD", "/nonexistent/airy-rt-cap", 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.count = 2;
    snprintf(ctx.log_dir, sizeof(ctx.log_dir), "%s", logs);
    ctx.procs[0].pid = SUP_PID_INVALID;
    snprintf(ctx.procs[0].name, sizeof(ctx.procs[0].name), "%s", "noout_d");
    snprintf(ctx.procs[0].bin, sizeof(ctx.procs[0].bin), "%s", "/bin/true");
    ctx.procs[0].role = SUP_ROLE_CORE;
    ctx.procs[1].pid = SUP_PID_INVALID;
    snprintf(ctx.procs[1].name, sizeof(ctx.procs[1].name), "%s", "echo_d");
    snprintf(ctx.procs[1].bin, sizeof(ctx.procs[1].bin), "%s", "/bin/echo");
    snprintf(ctx.procs[1].args, sizeof(ctx.procs[1].args), "%s", "hello-pump");
    ctx.procs[1].role = SUP_ROLE_CORE;

    TEST_ASSERT(sup_pump_start(&ctx.pump) == 0, "pump start");
    TEST_ASSERT(sup_activate(&ctx, "noout_d") == 0, "activate noout");
    TEST_ASSERT(sup_activate(&ctx, "echo_d") == 0, "activate echo");
    int reaped = 0;
    for (int i = 0; i < 300; i++) {
        sup_proc_reap(&ctx);
        if (ctx.procs[0].pid == SUP_PID_INVALID &&
            ctx.procs[1].pid == SUP_PID_INVALID) {
            reaped = 1;
            break;
        }
        usleep(10000);
    }
    TEST_ASSERT(reaped, "reap timeout");
    sup_pump_stop(&ctx.pump); /* 读空尾部输出后 join */

    char noout[224], echo[224];
    snprintf(noout, sizeof(noout), "%s/noout_d.out", logs);
    snprintf(echo, sizeof(echo), "%s/echo_d.out", logs);
    struct stat st;
    TEST_ASSERT(stat(noout, &st) != 0, "silent daemon must not create .out");
    TEST_ASSERT(stat(echo, &st) == 0, "talkative daemon must create .out");
    TEST_ASSERT(st.st_size > 0, "echo .out must be non-empty");

    char body[128] = {0};
    FILE *f = fopen(echo, "r");
    TEST_ASSERT(f != NULL, "open echo .out");
    size_t n = fread(body, 1, sizeof(body) - 1, f);
    fclose(f);
    body[n] = '\0';
    TEST_ASSERT(strstr(body, "hello-pump") != NULL, "echo content");

    unlink(echo);
    rmdir(logs);
    env_clear();
    rm_tmpdir();
    TEST_OK();
}

/* A-5 回退开关：AIRY_PREOPEN_OUT=1 恢复旧预开——静默 daemon 也留 0 字节
 * .out（证明回退可用且行为与旧版一致）。 */
static int t_pump_preopen(void)
{
    env_clear();
    if (mk_tmpdir() != 0)
        TEST_FAIL("mkdir tmp");
    char logs[192];
    snprintf(logs, sizeof(logs), "%s/logs", g_dir);
    if (mkdir(logs, 0755) != 0 && errno != EEXIST)
        TEST_FAIL("mkdir logs");
    setenv("AIRY_PREOPEN_OUT", "1", 1);
    setenv("AIRYRT_ADMIT_CMD", "/nonexistent/airy-rt-cap", 1);

    sup_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.count = 1;
    snprintf(ctx.log_dir, sizeof(ctx.log_dir), "%s", logs);
    ctx.procs[0].pid = SUP_PID_INVALID;
    snprintf(ctx.procs[0].name, sizeof(ctx.procs[0].name), "%s", "noout_d");
    snprintf(ctx.procs[0].bin, sizeof(ctx.procs[0].bin), "%s", "/bin/true");
    ctx.procs[0].role = SUP_ROLE_CORE;

    TEST_ASSERT(sup_pump_start(&ctx.pump) == 0, "pump start");
    TEST_ASSERT(sup_activate(&ctx, "noout_d") == 0, "activate");
    int reaped = 0;
    for (int i = 0; i < 300; i++) {
        sup_proc_reap(&ctx);
        if (ctx.procs[0].pid == SUP_PID_INVALID) {
            reaped = 1;
            break;
        }
        usleep(10000);
    }
    TEST_ASSERT(reaped, "reap timeout");
    sup_pump_stop(&ctx.pump);

    char path[224];
    snprintf(path, sizeof(path), "%s/noout_d.out", logs);
    struct stat st;
    TEST_ASSERT(stat(path, &st) == 0, "preopen must create .out");
    TEST_ASSERT(st.st_size == 0, "preopen .out is empty by design");

    unlink(path);
    rmdir(logs);
    env_clear();
    rm_tmpdir();
    TEST_OK();
}

#endif /* !_WIN32 */

int main(void)
{
    int run = 0, pass = 0;
    run++;
    pass += t_backoff() == 0;
    run++;
    pass += t_json_basic() == 0;
    run++;
    pass += t_json_errs() == 0;
    run++;
    pass += t_decl_defaults() == 0;
    run++;
    pass += t_health_noop() == 0;
    run++;
    pass += t_ready_core() == 0;
    run++;
    pass += t_ep_split() == 0;
#ifndef _WIN32
    run++;
    pass += t_decl_load() == 0;
    run++;
    pass += t_decl_overrides() == 0;
    run++;
    pass += t_admit_verdict() == 0;
    run++;
    pass += t_admit_wait() == 0;
    run++;
    pass += t_env_scrub() == 0;
    run++;
    pass += t_decl_keepenv() == 0;
    run++;
    pass += t_decl_fallback() == 0;
    run++;
    pass += t_health_sock_up() == 0;
    run++;
    pass += t_probe_tcp() == 0;
    run++;
    pass += t_health_probe_ok() == 0;
    run++;
    pass += t_health_kill() == 0;
    run++;
    pass += t_respawn() == 0;
    run++;
    pass += t_no_respawn() == 0;
    run++;
    pass += t_ctrl_stale() == 0;
    run++;
    pass += t_ctrl_serve() == 0;
    run++;
    pass += t_pump_lazy() == 0;
    run++;
    pass += t_pump_preopen() == 0;
#endif
    printf("supervisor_core: %d/%d passed\n", pass, run);
    return pass == run ? 0 : 1;
}
