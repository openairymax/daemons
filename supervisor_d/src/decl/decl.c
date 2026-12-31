// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file decl.c
 * @brief 期望态声明解析：画像 launch 段（profile.env）→ 进程表。
 *
 * profile.env 期望形态（launcher 写入，supervisor 只读）：
 *   AIRY_PROFILE=full
 *   AIRYRT_LAUNCH_CORE="gateway_d llm_d think_d agent_d tool_d"
 *   AIRYRT_LAUNCH_AUX="monit_d ... notify_d"
 *   AIRYRT_LAUNCH_ARGS_llm_d="--manager /path/model.yaml"
 *   AIRYRT_LAUNCH_BIN_llama_server=$AIRY_HOME/local/llama/bin/llama-server
 *   AIRYRT_LAUNCH_EP_llama_server=tcp:11435
 *
 * BIN_/EP_ 键为外部进程托管扩展（0.1.20 B-A7）：BIN_ 覆盖缺省可执行
 * 路径（$AIRY_HOME/bin/<name>），EP_ 声明探活通道（"tcp:<port>" 回环
 * TCP 或 UDS 路径）。三者一律 fail-closed：名字未在名单登记即拒绝，
 * EP_ 的 tcp 端口非 1..65535 纯数字即拒绝；声明与机制零特判，具体
 * 进程语义（如推理引擎端口约定）属 launcher 策略层。
 *
 * 声明缺失时回落内置缺省表（仅升级兼容兜底；SSoT 仍是 launch 声明，
 * launcher 每次写画像时一并写入 launch 段，缺省表不构成第二套清单）。
 */

#include "supervisor_d_internal.h"

#include "airy_defaults.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef _WIN32
/* Windows 回环端点表：Windows 无命名管道可接入 WSAEventSelect 事件循环，
 * daemon_main.h 平台分支无条件走 TCP 回环，故全部 daemon（含 notify_d /
 * supervisor_d 本体）在 Windows 上均占固定 TCP 口。主机恒为 127.0.0.1，
 * 端口取自 airy_defaults.h 私有端口带 SSoT（唯一权威定义，此处禁止复刻
 * 字面量）。gateway_d 素无 L2 端点，由 resolve_ep 置空走进程存活腿。 */
static const struct {
    const char *ns;
    unsigned port;
} SUP_WIN_TCP[] = {
    {"llm", AIRY_PORT_LLM_D},         {"tool", AIRY_PORT_TOOL_D},
    {"market", AIRY_PORT_MARKET_D},   {"sched", AIRY_PORT_SCHED_D},
    {"mem", AIRY_PORT_MEM_D},         {"agent", AIRY_PORT_AGENT_D},
    {"a2a", AIRY_PORT_A2A_D},         {"maths", AIRY_PORT_MATHS_D},
    {"cupolas", AIRY_PORT_CUPOLAS_D}, {"think", AIRY_PORT_THINK_D},
    {"hook", AIRY_PORT_HOOK},         {"channel", AIRY_PORT_CHANNEL_D},
    {"monit", AIRY_PORT_MONIT_D},     {"notify", AIRY_PORT_NOTIFY_D},
};
#endif

static void path_join(char *out, size_t sz, const char *a, const char *b)
{
    snprintf(out, sz, "%s/%s", a, b);
}

static void mkdir_p(const char *path)
{
    char tmp[SUP_PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
#ifdef _WIN32
    for (char *q = tmp + 1; *q; q++) {
        if (*q == '\\') {
            *q = '\0';
            CreateDirectoryA(tmp, NULL);
            *q = '\\';
        }
    }
    CreateDirectoryA(tmp, NULL);
#else
    for (char *q = tmp + 1; *q; q++) {
        if (*q == '/') {
            *q = '\0';
            mkdir(tmp, 0755);
            *q = '/';
        }
    }
    mkdir(tmp, 0755);
#endif
}

void ensure_dirs(const sup_ctx_t *ctx)
{
    char d[SUP_PATH_MAX];
    snprintf(d, sizeof(d), "%s/config", ctx->airy_home);
    mkdir_p(d);
    snprintf(d, sizeof(d), "%s", ctx->runtime_dir);
    mkdir_p(d);
    snprintf(d, sizeof(d), "%s", ctx->log_dir);
    mkdir_p(d);
}

/* 安装根优先取启动器导出的 AIRY_HOME（agentrt-bootstrap 解析 install.env
 * 后导出，跨前缀安装以此为准）。supervisor 是零项目内库的常驻层（V13.5
 * 链接白名单为空），不能链 platform_paths；仅在缺失时按 OS 用户数据库
 * 回落缺省根。不读 HOME 环境变量：sudo/systemd 下它常被改写或清空，
 * pw_dir 才能与启动器落在同一用户根。 */
static void home_default(char *out, size_t sz)
{
    const char *env = getenv("AIRY_HOME");
    if (env && *env) {
        snprintf(out, sz, "%s", env);
        return;
    }
#ifdef _WIN32
    const char *up = getenv("USERPROFILE");
    snprintf(out, sz, "%s\\.airymaxrt", up ? up : "C:");
#else
    struct passwd *pw = getpwuid(getuid());
    const char *up = (pw && pw->pw_dir) ? pw->pw_dir : ".";
    snprintf(out, sz, "%s/.airymaxrt", up);
#endif
}

/* name "notify_d" -> ns "notify"（去 _d 尾缀） */
static void ns_of(const char *name, char *out, size_t sz)
{
    size_t n = strlen(name);
    if (n > 2 && strcmp(name + n - 2, "_d") == 0)
        n -= 2;
    if (n >= sz)
        n = sz - 1;
    /* %.*s 截断：边界与终止由 snprintf 保证（BAN-154） */
    snprintf(out, sz, "%.*s", (int)n, name);
}

static void resolve_ep(sup_ctx_t *ctx, sup_proc_t *p)
{
    char ns[SUP_NAME_MAX];
    ns_of(p->name, ns, sizeof(ns));

    /* env 覆盖：AIRY_<NS>_SOCK（与 gateway 端点覆盖约定一致） */
    char env_key[64];
    snprintf(env_key, sizeof(env_key), "AIRY_%s_SOCK", ns);
    for (char *q = env_key; *q; q++)
        *q = (char)toupper((unsigned char)*q);
    const char *ov = getenv(env_key);
    if (ov && *ov) {
        snprintf(p->sock, sizeof(p->sock), "%s", ov);
        return;
    }
    /* gateway_d 为 HTTP/WS 入口面，素无 L2 登记端点（launcher 诊断与
     * sock 等待历来跳过 gateway）：盲目合成 gateway.sock 会使假死探测
     * 永不通过而误杀，故置空走进程存活腿（同 Windows maths 模式）；
     * 运维经 AIRY_GATEWAY_SOCK 显式登记端点时仍生效。 */
    if (strcmp(ns, "gateway") == 0) {
        p->sock[0] = '\0';
        return;
    }
#ifndef _WIN32
    path_join(p->sock, sizeof(p->sock), ctx->runtime_dir, ns);
    strncat(p->sock, ".sock", sizeof(p->sock) - strlen(p->sock) - 1);
#else
    for (size_t i = 0; i < sizeof(SUP_WIN_TCP) / sizeof(SUP_WIN_TCP[0]); i++) {
        if (strcmp(ns, SUP_WIN_TCP[i].ns) == 0) {
            snprintf(p->sock, sizeof(p->sock), "127.0.0.1:%u", SUP_WIN_TCP[i].port);
            return;
        }
    }
    /* 未登记端点（gateway_d / 未知户）：仅进程存活判定，跳过假死探测 */
    p->sock[0] = '\0';
#endif
}

static void add_proc(sup_ctx_t *ctx, const char *name, sup_role_t role)
{
    if (ctx->count >= SUP_MAX_DAEMONS || !*name)
        return;
    if (sup_proc_find(ctx, name) >= 0)
        return; /* CORE/AUX 重复登记以先到为准 */
    sup_proc_t *p = &ctx->procs[ctx->count++];
    memset(p, 0, sizeof(*p));
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->role = role;
    p->state = SUP_ST_STOPPED;
    p->pid = SUP_PID_INVALID;
    path_join(p->bin, sizeof(p->bin), ctx->airy_home, "bin");
    strncat(p->bin, "/", sizeof(p->bin) - strlen(p->bin) - 1);
    strncat(p->bin, name, sizeof(p->bin) - strlen(p->bin) - 1);
    resolve_ep(ctx, p);
}

static void split_names(sup_ctx_t *ctx, const char *val, sup_role_t role)
{
    char buf[SUP_ARGS_MAX];
    snprintf(buf, sizeof(buf), "%s", val);
    char *save = NULL;
    for (char *tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save))
        add_proc(ctx, tok, role);
}

/* 去首尾空白与成对引号 */
static char *trim_val(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) {
        s[n - 1] = '\0';
        s++;
    }
    return s;
}

static long env_long(const char *key, long dflt)
{
    const char *v = getenv(key);
    if (!v || !*v)
        return dflt;
    char *end = NULL;
    long r = strtol(v, &end, 10);
    return (end && *end == '\0' && r > 0) ? r : dflt;
}

static void apply_args_line(sup_ctx_t *ctx, const char *key, const char *val)
{
    /* AIRYRT_LAUNCH_ARGS_<NAME> -> 声明注入 argv */
    static const char pfx[] = "AIRYRT_LAUNCH_ARGS_";
    size_t pl = sizeof(pfx) - 1;
    if (strncmp(key, pfx, pl) != 0)
        return;
    int i = sup_proc_find(ctx, key + pl);
    if (i < 0)
        return; /* 未登记的 args 声明拒绝（fail-closed） */
    snprintf(ctx->procs[i].args, sizeof(ctx->procs[i].args), "%s", val);
}

static void apply_bin_line(sup_ctx_t *ctx, const char *key, const char *val)
{
    /* AIRYRT_LAUNCH_BIN_<NAME> -> 可执行路径覆盖（外部进程托管） */
    static const char pfx[] = "AIRYRT_LAUNCH_BIN_";
    size_t pl = sizeof(pfx) - 1;
    if (strncmp(key, pfx, pl) != 0 || !val[0])
        return;
    int i = sup_proc_find(ctx, key + pl);
    if (i < 0)
        return; /* 未登记的 bin 声明拒绝（fail-closed） */
    snprintf(ctx->procs[i].bin, sizeof(ctx->procs[i].bin), "%s", val);
}

static void apply_ep_line(sup_ctx_t *ctx, const char *key, const char *val)
{
    /* AIRYRT_LAUNCH_EP_<NAME> -> 探活通道声明（tcp:<port> 或 UDS 路径） */
    static const char pfx[] = "AIRYRT_LAUNCH_EP_";
    size_t pl = sizeof(pfx) - 1;
    if (strncmp(key, pfx, pl) != 0 || !val[0])
        return;
    int i = sup_proc_find(ctx, key + pl);
    if (i < 0)
        return; /* 未登记的 ep 声明拒绝（fail-closed） */
    if (strncmp(val, "tcp:", 4) == 0) {
        char *end = NULL;
        long port = strtol(val + 4, &end, 10);
        if (!end || *end != '\0' || port < 1 || port > 65535)
            return; /* tcp 端口非法拒绝（fail-closed） */
    }
    snprintf(ctx->procs[i].sock, sizeof(ctx->procs[i].sock), "%s", val);
}

static void apply_keep_line(sup_ctx_t *ctx, const char *key, const char *val)
{
    /* AIRYRT_LAUNCH_KEEPENV_<NAME> -> 动态链接器变量保留白名单（空格分隔） */
    static const char pfx[] = "AIRYRT_LAUNCH_KEEPENV_";
    size_t pl = sizeof(pfx) - 1;
    if (strncmp(key, pfx, pl) != 0)
        return;
    int i = sup_proc_find(ctx, key + pl);
    if (i < 0)
        return; /* 未登记的 keepenv 声明拒绝（fail-closed） */
    snprintf(ctx->procs[i].keepenv, sizeof(ctx->procs[i].keepenv), "%s", val);
}

/* "12G" / "512M" / "1073741824" -> 字节；非法或越界返回 0（按未声明处理） */
static long long mem_bytes(const char *s)
{
    char *end = NULL;
    long long mult = 1;
    long long v;

    if (!s || !*s)
        return 0;
    v = strtoll(s, &end, 10);
    if (end == s || v <= 0)
        return 0;
    switch (*end) {
    case '\0': break;
    case 'k': case 'K': mult = 1024LL; break;
    case 'm': case 'M': mult = 1024LL * 1024; break;
    case 'g': case 'G': mult = 1024LL * 1024 * 1024; break;
    default: return 0;
    }
    if (v > (1LL << 52) / mult)
        return 0; /* 4 PiB 以上不是声明而是笔误 */
    return v * mult;
}

static void apply_mem_line(sup_ctx_t *ctx, const char *key, const char *val)
{
    /* AIRYRT_LAUNCH_MEM_<NAME> -> 常驻量声明，派生前的内存准入判据 */
    static const char pfx[] = "AIRYRT_LAUNCH_MEM_";
    size_t pl = sizeof(pfx) - 1;
    if (strncmp(key, pfx, pl) != 0)
        return;
    int i = sup_proc_find(ctx, key + pl);
    if (i < 0)
        return; /* 未登记的 mem 声明拒绝（fail-closed） */
    ctx->procs[i].need = mem_bytes(val);
    if (ctx->procs[i].need == 0)
        sup_log("WARN", "%s mem declaration unreadable: '%s'", key + pl, val);
}

static void apply_ready_line(sup_ctx_t *ctx, const char *key, const char *val)
{
    /* AIRYRT_LAUNCH_READY_<NAME> -> 启动宽限（秒），覆盖全局缺省。
     * 只对「启动后需长时间预热才监听端口」的进程有意义（自托管模型）。 */
    static const char pfx[] = "AIRYRT_LAUNCH_READY_";
    size_t pl = sizeof(pfx) - 1;
    if (strncmp(key, pfx, pl) != 0)
        return;
    int i = sup_proc_find(ctx, key + pl);
    if (i < 0)
        return; /* 未登记的 ready 声明拒绝（fail-closed） */
    char *end = NULL;
    long sec = (val && *val) ? strtol(val, &end, 10) : 0;
    if (!val || !*val || end == val || (end && *end != '\0') || sec <= 0) {
        sup_log("WARN", "%s ready declaration invalid: '%s'", key + pl,
                val ? val : "(null)");
        return;
    }
    ctx->procs[i].ready_ms = (long long)sec * 1000;
}

/* 内置缺省表：仅 profile.env 无 launch 段时兜底（升级兼容） */
int sup_decl_defaults(sup_ctx_t *ctx)
{
    ctx->count = 0;
    static const char *core[] = {"gateway_d", "llm_d", "think_d", "agent_d", "tool_d"};
    static const char *aux[] = {"monit_d",  "sched_d", "channel_d", "market_d",
                                "cupolas_d", "mem_d",  "a2a_d",     "notify_d",
                                "maths_d"};
    for (size_t i = 0; i < sizeof(core) / sizeof(core[0]); i++)
        add_proc(ctx, core[i], SUP_ROLE_CORE);
    for (size_t i = 0; i < sizeof(aux) / sizeof(aux[0]); i++)
        add_proc(ctx, aux[i], SUP_ROLE_AUX);
    return ctx->count > 0 ? 0 : -1;
}

int sup_decl_load(sup_ctx_t *ctx)
{
    home_default(ctx->airy_home, sizeof(ctx->airy_home));
    const char *rt = getenv("AIRY_RUNTIME_DIR");
    if (rt && *rt)
        snprintf(ctx->runtime_dir, sizeof(ctx->runtime_dir), "%s", rt);
    else
        path_join(ctx->runtime_dir, sizeof(ctx->runtime_dir), ctx->airy_home, "run");
    /* 日志根优先读 AIRY_LOG_DIR（启动器/agentrt-env.sh 指向
     * data/agentrt/logs，保证 daemon .out、launcher 日志与自写日志同根）；
     * 未导出时保留 $AIRY_HOME/logs，供直接运行 supervisor 与门禁夹具沿用。 */
    const char *ld = getenv("AIRY_LOG_DIR");
    if (ld && *ld)
        snprintf(ctx->log_dir, sizeof(ctx->log_dir), "%s", ld);
    else
        path_join(ctx->log_dir, sizeof(ctx->log_dir), ctx->airy_home, "logs");

    const char *ce = getenv("AIRY_SUPERVISOR_SOCK");
    if (ce && *ce)
        snprintf(ctx->ctrl_ep, sizeof(ctx->ctrl_ep), "%s", ce);
    else {
#ifndef _WIN32
        path_join(ctx->ctrl_ep, sizeof(ctx->ctrl_ep), ctx->runtime_dir, "supervisor.sock");
#else
        snprintf(ctx->ctrl_ep, sizeof(ctx->ctrl_ep), "127.0.0.1:%d", AIRY_PORT_SUPERVISOR_D);
#endif
    }

    ctx->tick_ms = env_long("AIRYRT_SUP_TICK_MS", SUP_DEFAULT_TICK_MS);
    ctx->backoff_base_ms = env_long("AIRYRT_SUP_BACKOFF_BASE_MS", SUP_DEFAULT_BACKOFF_BASE_MS);
    ctx->backoff_max_ms = env_long("AIRYRT_SUP_BACKOFF_MAX_MS", SUP_DEFAULT_BACKOFF_MAX_MS);
    ctx->max_attempts = (int)env_long("AIRYRT_SUP_MAX_ATTEMPTS", SUP_DEFAULT_MAX_ATTEMPTS);
    ctx->liveness_ticks = (int)env_long("AIRYRT_SUP_LIVENESS_TICKS", SUP_DEFAULT_LIVENESS_TICKS);
    ctx->startup_grace_ms = env_long("AIRYRT_SUP_READY_MS", SUP_DEFAULT_READY_MS);
    ctx->admit_retry_ms = env_long("AIRYRT_SUP_ADMIT_RETRY_MS", SUP_DEFAULT_ADMIT_RETRY_MS);
    /* A-9 回退开关：显式置 1 关闭 CORE 自动重建（排障/维护用），
     * 死因仍入 last_death，显式 sup_activate 可手工复活。 */
    const char *nr = getenv("AIRY_SUPERVISOR_NO_RESPAWN");
    ctx->no_respawn = (nr && strcmp(nr, "1") == 0) ? 1 : 0;
    ctx->shutdown = 0;

    char pfile[SUP_PATH_MAX];
    path_join(pfile, sizeof(pfile), ctx->airy_home, "config/profile.env");
    FILE *f = fopen(pfile, "r");
    if (!f)
        return sup_decl_defaults(ctx);

    ctx->count = 0;
    char line[SUP_ARGS_MAX + 64];
    int have_launch = 0;
    /* 第一遍：名单；第二遍：args（须在名单就位后应用） */
    for (int pass = 0; pass < 2; pass++) {
        rewind(f);
        while (fgets(line, sizeof(line), f)) {
            char *eq = strchr(line, '=');
            if (!eq || eq == line)
                continue;
            *eq = '\0';
            char *key = line;
            char *val = trim_val(eq + 1);
            if (pass == 0) {
                if (strcmp(key, "AIRYRT_LAUNCH_CORE") == 0) {
                    have_launch = 1;
                    split_names(ctx, val, SUP_ROLE_CORE);
                } else if (strcmp(key, "AIRYRT_LAUNCH_AUX") == 0) {
                    have_launch = 1;
                    split_names(ctx, val, SUP_ROLE_AUX);
                }
            } else {
                apply_args_line(ctx, key, val);
                apply_bin_line(ctx, key, val);
                apply_ep_line(ctx, key, val);
                apply_keep_line(ctx, key, val);
                apply_mem_line(ctx, key, val);
                apply_ready_line(ctx, key, val);
            }
        }
    }
    fclose(f);
    if (!have_launch || ctx->count == 0)
        return sup_decl_defaults(ctx);
    return 0;
}

int sup_proc_find(const sup_ctx_t *ctx, const char *name)
{
    if (!name || !*name)
        return -1;
    for (int i = 0; i < ctx->count; i++) {
        if (strcmp(ctx->procs[i].name, name) == 0)
            return i;
    }
    return -1;
}
