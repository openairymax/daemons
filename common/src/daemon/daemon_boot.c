/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_boot.c
 * @brief Daemon 启动机制：parse -> init -> serve -> cleanup 全装配序。
 *
 * 0.1.19 §79：十二个生成户 main.c 的横向装配副本（daemon_gen.py v1.8.0
 * 模板克隆源，daemons/dup 主要成分）收敛为本机制的单一实现。各户 main.c
 * 只保留策略面（daemon_boot_t 策略包填充），装配细节全部随本文件私有：
 *   - 参数解析（--manager/--tcp/--help，Windows 强制 TCP 回环）
 *   - 信号注册（POSIX 全集 / Windows SetConsoleCtrlHandler）
 *   - 调试日志开关（AIRY_<D>_DEBUG -> LOG_LEVEL_DEBUG）
 *   - 套接字创建（TCP/Unix/Win 命名管道分派）
 *   - 事件驱动 + SD bootstrap 引导
 *   - 方法表注册与 ops 正序 init / 逆序 cleanup
 *   - 标准清理链与 fail_driver/fail_svc 错误路径
 *
 * 装配序与错误路径逐行对齐 v1.8.0 模板（消解不改行为）。
 *
 * @see daemon_main.h daemon_boot_t（策略包字段契约）
 */

#include "airy_rt.h"
#include "daemon_crash.h"
#include "daemon_heapstore_bootstrap.h"
#include "daemon_main.h"
#include "daemon_platform_ext.h"
#include "compat.h"
#include "platform.h"

#include "alert_manager.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 监听 socket 的路径身份（0.1.21 手册 D）：绑定成功后记录 st_dev/st_ino，
 * 退出清理时只有当前路径仍指向同一个 inode 才 unlink。否则「旧实例延迟
 * 退出 → 新实例已重绑」时，旧实例会把新实例的 sock 删掉，gateway 此后
 * 每 5 秒 unreachable。 */
typedef struct {
    int valid;
    uint64_t dev;
    uint64_t ino;
} daemon_sock_id_t;

static int daemon_parse_args(int argc, char **argv, const char **config_path, int *use_tcp,
                             void (*print_usage_fn)(const char *))
{
#if defined(AIRY_PLATFORM_WINDOWS)
    /* Windows：IPC 统一走 TCP 回环（事件循环仅支持 socket，命名管道
     * 无法接入 WSAEventSelect）；--tcp 参数保留为显式语义一致性。 */
    *use_tcp = 1;
#endif
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--manager") == 0 && i + 1 < argc) {
            *config_path = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0) {
            if (print_usage_fn)
                print_usage_fn(argv[0]);
            return 1; /* exit(0) */
        } else if (strcmp(argv[i], "--tcp") == 0) {
            *use_tcp = 1;
        } else {
            SVC_LOG_ERROR("Unknown option: %s", argv[i]);
            if (print_usage_fn)
                print_usage_fn(argv[0]);
            return 2; /* exit(1) */
        }
    }
    return 0;
}

static airy_sock_t daemon_listen_sock(int use_tcp, int tcp_port, const char *unix_path,
                                      const char *win_pipe)
{
    if (use_tcp) {
        return airy_sock_create_tcp_server("127.0.0.1", tcp_port);
    }
#if defined(AIRY_PLATFORM_WINDOWS)
    /* Windows：事件循环（WSAEventSelect）仅接受 socket，命名管道句柄
     * 无法接入；daemon 统一走 TCP 回环（parse_args 亦强制 use_tcp）。 */
    (void)unix_path;
    (void)win_pipe;
    return airy_sock_create_tcp_server("127.0.0.1", tcp_port);
#else
    (void)win_pipe;
    return airy_sock_create_unix_server(unix_path);
#endif
}

/* svc 钩子缺省策略（null object，0.1.19 §80）：无对应策略需求的户经
 * DAEMON_BOOT_WIRE 引用本组符号，svc.c 不再逐户维护空桩副本。行为与
 * 原空桩逐字等价：立即成功返回，不触碰入参。 */
int svc_activate_noop(daemon_event_driver_t *driver,
                      daemon_bootstrap_sd_t *bsd)
{
    (void)driver;
    (void)bsd;
    return 0;
}

int svc_attach_noop(void *dispatcher)
{
    (void)dispatcher;
    return 0;
}

void svc_teardown_noop(void)
{
}

static int daemon_init_driver(const char *daemon_name, const char *service_type,
                              const char *socket_path, int tcp_port, const char *tags,
                              int use_tcp, const daemon_event_config_t *ev_config,
                              daemon_event_driver_t **p_event_driver,
                              daemon_bootstrap_sd_t **p_bsd)
{
    if (p_bsd) {
        /* O-74：服务发现默认后端按运行时域选择文件后端，前提是运行时根
         * 已解析并把 AIRY_RUNTIME_DIR 回写进环境——必须早于 SD 引导，
         * 否则环境变量尚未导出，会退回进程内注册表，守护之间互相看不见。
         * 失败只降级不拒启：路径体系随后在 svc_activate 仍会再试，而监听
         * 套接字创建本身也会因目录缺失而失败。 */
        if (airy_paths_init() != AIRY_SUCCESS)
            SVC_LOG_WARN("paths init failed before SD bootstrap; "
                         "discovery degrades to in-process registry");
        const char *sd_addr = use_tcp ? "127.0.0.1" : socket_path;
        *p_bsd = daemon_bootstrap_sd_start(daemon_name, service_type, sd_addr, tcp_port, tags, 0);
    }

    if (!ev_config || !p_event_driver)
        return AIRY_ERR_INVALID_PARAM;
    *p_event_driver = daemon_event_driver_create(ev_config);
    if (!*p_event_driver)
        return AIRY_ERR_OUT_OF_MEMORY;

    return AIRY_SUCCESS;
}

/* 绑定成功后记录监听点的路径身份；此后被其它实例 unlink/rebind 时，退出
 * 清理能凭 inode 不一致判断出「路径已不属于我」（手册 D）。 */
static void daemon_capture_sock(const daemon_endpoint_t *ep, daemon_sock_id_t *sock_id)
{
#if AIRY_PLATFORM_POSIX
    if (!ep->use_tcp && ep->sock_unix && ep->sock_unix[0])
        sock_id->valid = airy_sock_path_ident(ep->sock_unix, &sock_id->dev, &sock_id->ino) == 0;
#else
    (void)ep;
    (void)sock_id;
#endif
}

/* 只删自己 bind 的那个 inode：旧实例退出晚于新实例 rebind 时，路径已指向
 * 新 sock，此时 unlink 会把新实例的监听点删掉（手册 D）。 */
static void daemon_unlink_mine(const char *path, const daemon_sock_id_t *sock_id)
{
#if AIRY_PLATFORM_POSIX
    if (!path || !path[0] || !sock_id || !sock_id->valid)
        return;
    if (airy_sock_path_owned(path, sock_id->dev, sock_id->ino))
        (void)unlink(path);
    else
        SVC_LOG_WARN("Skip unlinking %s: path no longer owns our socket inode", path);
#else
    (void)path;
    (void)sock_id;
#endif
}

static void daemon_cleanup(daemon_bootstrap_sd_t *bsd,
                           daemon_event_driver_t *event_driver, airy_sock_t server_fd,
                           const char *unix_socket_path, const daemon_sock_id_t *sock_id,
                           void (*destroy_service)(void), airy_mtx_t *running_lock)
{
    SVC_LOG_WARN("Service stopping...");

    if (bsd)
        daemon_bootstrap_sd_stop(bsd);
    if (event_driver)
        daemon_event_driver_destroy(event_driver);
    if (server_fd >= 0)
        airy_sock_close(server_fd);
    daemon_unlink_mine(unix_socket_path, sock_id);
    if (destroy_service)
        destroy_service();
    if (running_lock)
        airy_mtx_destroy(running_lock);
    airy_sock_cleanup();

    SVC_LOG_WARN("Service stopped");
}

/* 主日志落盘路径：目录由 AIRY_LOG_DIR 决定（未设置时平台层回落到安装根
 * 派生），与启动器/监督者读取根同源。缓冲必须静态——log_init 只保存指针，
 * 栈缓冲会在返回后悬空。 */
static char g_daemon_log_path[AIRY_PATH_MAX];

static const char *daemon_log_file_path(const char *daemon)
{
    const char *dir = airy_log_dir();
    if (!dir || dir[0] == '\0' || !daemon || daemon[0] == '\0')
        return NULL;
    if (airy_mkdir_p(dir) != 0)
        return NULL;
    snprintf(g_daemon_log_path, sizeof(g_daemon_log_path), "%s/%s.log", dir, daemon);
    return g_daemon_log_path;
}

static void daemon_sig_install(const daemon_boot_t *boot)
{
#ifdef _WIN32
    SetConsoleCtrlHandler((PHANDLER_ROUTINE)boot->signal_handler, TRUE);
#else
    signal(SIGINT, boot->signal_handler);
    signal(SIGTERM, boot->signal_handler);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, boot->log_toggle);
#endif
}

static void daemon_setup_logging(const daemon_boot_t *boot)
{
    log_config_t log_cfg = {0};
    const char *dbg = getenv(boot->env_debug);
    /* P-E：缺省级别为 INFO 而非 WARN。受管守护的 stdout/stderr 由 supervisor
     * 重定向到 logs/<daemon>.out，WARN 缺省会吞掉启动期全部 INFO（core 就绪、
     * 监听地址、方法数、running），使 7 路 <daemon>_d.out 恒为 0 字节——文件
     * 在而内容空，排障时比没有文件更误导。收紧仍可由 AIRY_LOG_LEVEL 覆盖。 */
    log_cfg.level =
        (dbg && dbg[0] == '1') ? LOG_LEVEL_DEBUG : LOG_LEVEL_INFO;
    /* 主日志同时落盘到 AIRY_LOG_DIR/<daemon>.log：stdout/stderr 由监督者
     * 重定向到 *.out，只依赖重定向会让“用户显式设置 AIRY_LOG_DIR”与 C 日志
     * 写入位置脱节。目录不可写时退回仅控制台，不阻断启动。 */
    log_cfg.outputs = (1u << LOG_OUTPUT_CONSOLE) | (1u << LOG_OUTPUT_FILE);
    log_cfg.max_file_size = 10 * 1024 * 1024;
    log_cfg.max_backup_count = 5;
    log_cfg.file_path = daemon_log_file_path(boot->daemon);
    if (!log_cfg.file_path)
        log_cfg.outputs &= ~(1u << LOG_OUTPUT_FILE);
    log_init(&log_cfg);
    atexit(log_cleanup);
    /* 致命信号现场落盘（stderr 已被启动方重定向到服务日志）：进程静默
     * 消失时，日志里的 fatal/frames 是唯一可离线符号化的证据。 */
    daemon_crash();
}

static void daemon_init_core(const daemon_boot_t *boot)
{
    /* O-28: 在 airy_init 之前注入真实 persist_ops，core_init 才能调用
     * heapstore 初始化/关闭实现，而非保持空表。 */
    daemon_persist_ops_install();

    int core_ret = airy_init();
    if (core_ret == AIRY_SUCCESS)
        SVC_LOG_INFO("corekern core initialized (%s, version %s, build %s, runs on corekern)",
                     boot->daemon, DAEMON_VERSION, airy_build_id());
    else
        SVC_LOG_WARN("corekern init failed (%d), degraded (badge=0)", core_ret);

    /* O-29: 内核就绪后接入 observability（指标/追踪/健康检查），使全部
     * 共享引导的守护进程可观测；幂等，失败降级不阻断。 */
    daemon_observability_init();
}

static int daemon_sec_guard(const daemon_boot_t *boot)
{
    if (!boot->sec_init || boot->sec_init(boot->daemon) == AIRY_OK)
        return 0;
    SVC_LOG_ERROR("%s: security dome init failed — refusing to start (fail-closed)",
                  boot->daemon);
    return -1;
}

static void daemon_init_ops(const daemon_boot_t *boot)
{
    for (size_t i = 0; i < boot->ops_count; i++)
        boot->ops[i].init(boot->daemon);
}

static void daemon_cleanup_ops(const daemon_boot_t *boot)
{
    for (size_t i = boot->ops_count; i > 0; i--)
        boot->ops[i - 1].cleanup();
}

static void daemon_log_addr(const daemon_endpoint_t *ep)
{
    if (ep->use_tcp)
        SVC_LOG_INFO("Listening on TCP %s:%u", ep->tcp_host, (unsigned)ep->tcp_port);
    else
        SVC_LOG_INFO("Listening on %s", ep->sock_unix ? ep->sock_unix : "(unset)");
}

static int daemon_reg_methods(const daemon_boot_t *boot)
{
    for (size_t i = 0; i < boot->method_count; i++) {
        if (method_dispatcher_register(*boot->dispatcher, boot->methods[i].name,
                                       boot->methods[i].handler, NULL) != 0) {
            SVC_LOG_ERROR("Failed to register RPC method '%s'", boot->methods[i].name);
            return -1;
        }
    }
    SVC_LOG_INFO("Registered %d RPC methods (%s.* namespace)", boot->method_total, boot->cname);
    return 0;
}

/* 告警链路此前有三处断点：规则零注册（am_add_rule 全仓零生产调用）、
 * 指标零喂入（am_record_metric 全仓零生产调用）、通道零装配——引擎
 * 装配后永远空转，规则永不触发。此处装配默认规则与 LOG 通道；指标
 * 喂入在 monit_d 巡检 tick（全系统唯一周期评估点）。 */
static void daemon_boot_alert_defaults(void)
{
    am_channel_t log_ch;
    AIRY_MEMSET(&log_ch, 0, sizeof(log_ch));
    log_ch.type = AM_CHANNEL_LOG;
    AIRY_STRNCPY_TERM(log_ch.name, "default-log", sizeof(log_ch.name));
    log_ch.min_level = AM_LEVEL_WARNING;
    log_ch.enabled = true;
    if (am_register_channel(&log_ch) != 0)
        SVC_LOG_WARN("Alert default log channel register failed");

    static const struct {
        const char *name;
        const char *metric;
        am_comparison_t op;
        double threshold;
        am_level_t level;
    } DEFAULT_RULES[] = {
        {"mem.heap_ratio_warn", "mem.heap_ratio", AM_OP_GT, 0.80, AM_LEVEL_WARNING},
        {"mem.heap_ratio_crit", "mem.heap_ratio", AM_OP_GT, 0.90, AM_LEVEL_CRITICAL},
        {"oom.pressure_crit", "oom.pressure_level", AM_OP_GTE, 3.0, AM_LEVEL_CRITICAL},
        {"oom.pressure_fatal", "oom.pressure_level", AM_OP_GTE, 4.0, AM_LEVEL_EMERGENCY},
    };
    for (size_t i = 0; i < sizeof(DEFAULT_RULES) / sizeof(DEFAULT_RULES[0]); i++) {
        am_rule_t rule;
        AIRY_MEMSET(&rule, 0, sizeof(rule));
        AIRY_STRNCPY_TERM(rule.name, DEFAULT_RULES[i].name, sizeof(rule.name));
        AIRY_STRNCPY_TERM(rule.metric_name, DEFAULT_RULES[i].metric, sizeof(rule.metric_name));
        rule.type = AM_RULE_THRESHOLD;
        rule.level = DEFAULT_RULES[i].level;
        rule.comparison = DEFAULT_RULES[i].op;
        rule.threshold = DEFAULT_RULES[i].threshold;
        rule.cooldown_seconds = 300;
        rule.enabled = true;
        if (am_add_rule(&rule) != 0)
            SVC_LOG_WARN("Alert default rule '%s' register failed", DEFAULT_RULES[i].name);
    }
}

int daemon_boot(int argc, char **argv, const daemon_boot_t *boot)
{
    const char *config_path = NULL;
    int use_tcp = 0;

    int parse_rc =
        daemon_parse_args(argc, argv, &config_path, &use_tcp, boot->print_usage);
    if (parse_rc > 0)
        return parse_rc == 1 ? 0 : 1;

    airy_sock_init();
    airy_mtx_init(boot->running_lock);

    daemon_sig_install(boot);
    daemon_setup_logging(boot);
    daemon_init_core(boot);

    /* 告警引擎是所有 daemon 共用的可观测组件，必须在对外服务前就绪；
     * am_init 幂等，失败不阻塞启动但必须记录。 */
    if (am_init(NULL) != 0) {
        SVC_LOG_WARN("Alert manager init failed");
    } else {
        daemon_boot_alert_defaults();
    }

    /* 安全引导失败必须拒启：带着半初始化的安全层继续监听，会把
     * 「无凭据/无策略」的故障推迟到首个特权请求才暴露。 */
    if (daemon_sec_guard(boot) != 0) {
        am_shutdown();
        airy_sock_cleanup();
        return EXIT_FAILURE;
    }
    daemon_init_ops(boot);

    if (boot->svc_prepare(config_path) != 0) {
        SVC_LOG_ERROR("Service prepare failed");
        goto fail_svc;
    }

    daemon_endpoint_t ep;
    boot->svc_endpoint(&ep, use_tcp);

    airy_sock_t server_fd =
        daemon_listen_sock(ep.use_tcp, ep.tcp_port, ep.sock_unix, ep.sock_win);
    if (server_fd < 0) {
        SVC_LOG_ERROR("Failed to create server socket");
        goto fail_svc;
    }
    daemon_sock_id_t sock_id = {0, 0, 0};
    daemon_capture_sock(&ep, &sock_id);
    /* 监听地址日志统一机制位（0.1.19 §222 u78-1：原 llm_d/mem_d
     * svc_endpoint 内逐户副本消解，全部生成户一处发射） */
    daemon_log_addr(&ep);

    daemon_event_config_t ev_config = {
        .max_events = boot->pool_max_events,
        .thread_pool_min = boot->pool_min,
        .thread_pool_max = boot->pool_max,
        .thread_pool_queue_size = boot->pool_queue,
        .concurrent_clients = boot->concurrent_clients,
        .use_jsonrpc = true,
        .on_client = boot->on_client,
    };

    const char *sock_addr = ep.use_tcp ? ep.tcp_host : ep.sock_unix;
    int ret = daemon_init_driver(boot->daemon, boot->sd_type, sock_addr,
                                       ep.use_tcp ? ep.tcp_port : 0, boot->tags, ep.use_tcp,
                                       &ev_config, boot->event_driver, boot->bsd);
    if (ret != AIRY_SUCCESS || !*boot->event_driver) {
        SVC_LOG_ERROR("Failed to create event driver");
        airy_sock_close(server_fd);
        goto fail_svc;
    }

    *boot->dispatcher = daemon_event_driver_get_dispatcher(*boot->event_driver);
    /* 注册失败必须致命：缺失的方法面在服务对外后不可恢复，此处回滚
     * 驱动与监听套接字，让启动器看到确定的失败而非残缺服务。 */
    if (daemon_reg_methods(boot) != 0)
        goto fail_driver;
    if (boot->svc_attach(*boot->dispatcher) != 0) {
        SVC_LOG_ERROR("Failed to attach service methods (%s.* namespace)", boot->cname);
        goto fail_driver;
    }

    if (daemon_event_driver_add_server_fd(*boot->event_driver, (int)server_fd) != 0) {
        SVC_LOG_ERROR("Failed to add server fd to event driver");
        goto fail_driver;
    }

    if (boot->svc_activate(*boot->event_driver, *boot->bsd) != 0) {
        SVC_LOG_ERROR("Service activate failed");
        goto fail_driver;
    }

    /* 信号可能在事件驱动创建之前到达：此时 signal_handler 只置了停止标
     * 志、没有可唤醒的驱动，若照常进入 run 会永久阻塞。启动完成前再查
     * 一次停止标志，已请求停止则跳过事件循环直接走清理链。 */
    if (boot->running && !atomic_load_explicit(boot->running, memory_order_seq_cst)) {
        SVC_LOG_WARN("Stop requested during startup; skipping the event loop");
    } else {
        SVC_LOG_INFO("%s service running (event-driven mode)", boot->cname);
        daemon_event_driver_run(*boot->event_driver);
    }

    boot->svc_teardown();
    daemon_cleanup(*boot->bsd, *boot->event_driver, server_fd, ep.sock_unix, &sock_id,
                   boot->svc_destroy, boot->running_lock);
    daemon_cleanup_ops(boot);
    if (boot->sec_cleanup)
        boot->sec_cleanup();
    am_shutdown();
    log_cleanup();
    return 0;

fail_driver:
    daemon_event_driver_destroy(*boot->event_driver);
    airy_sock_close(server_fd);
fail_svc:
    boot->svc_destroy();
    airy_mtx_destroy(boot->running_lock);
    airy_sock_cleanup();
    am_shutdown();
    return EXIT_FAILURE;
}
